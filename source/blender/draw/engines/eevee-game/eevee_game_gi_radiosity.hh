/* SPDX-FileCopyrightText: 2026 UPBGE Developers
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee_game
 *
 * Patch radiosity GI (Enlighten-style, no runtime Monte Carlo).
 *
 * Offline (editor):
 *   Static triangles are clustered into planar patches. Patch-to-patch form factors
 *   and probe-to-patch transfer weights are integrated with deterministic ray
 *   quadrature against a tinybvh BVH and stored in a flat blob.
 *
 * Runtime (per frame, single thread, SIMD):
 *   1. Direct irradiance per patch, with shadow visibility cached per (light, patch)
 *      and refreshed with a ray budget only when a light moves.
 *   2. One Gauss-Seidel sweep:  B_i = E_i + rho_i * (D_i + S_i + sum_j F_ij * B_j).
 *      Multiple bounces converge across frames; the sweep sleeps when converged.
 *   3. A slice of the probes gathers L1 radiance from the patches and writes
 *      pre-convolved irradiance into a sparse brick atlas sampled by the deferred pass.
 *
 * Units: B, E, D are radiant exitance / irradiance (W/m^2). Patch radiance is B/pi.
 * This module has no Blender dependencies so it can be tested standalone.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace blender::eevee_game::gi {

/* -------------------------------------------------------------------- */
/** \name Bake
 * \{ */

struct BakeInput {
  const float (*positions)[3] = nullptr; /* World space, static geometry only. */
  uint32_t vert_count = 0;
  const uint32_t (*tris)[3] = nullptr;
  uint32_t tri_count = 0;
  const float (*tri_albedo)[3] = nullptr;   /* Linear diffuse albedo per triangle. */
  const float (*tri_emission)[3] = nullptr; /* Optional radiant exitance, may be null. */
  /**
   * Optional occluder groups (doors, movable walls): 0 = static, 1..group_count = group.
   * Everything is baked with the groups closed; patches and probes that see a group also
   * get an open-state row, blended at runtime with set_group_openness().
   */
  const uint16_t *tri_group = nullptr;
  uint32_t group_count = 0;
};

constexpr uint32_t MAX_OCCLUDER_GROUPS = 64;

/**
 * Runs fn(begin, end) over sub-ranges covering [0, n), of about `grain` items each, possibly
 * on several threads at once. The default runs it on the calling thread in one piece.
 */
using ParallelFor = void (*)(uint32_t n,
                             uint32_t grain,
                             const std::function<void(uint32_t begin, uint32_t end)> &fn);

struct BakeSettings {
  float patch_size = 1.0f;          /* Patch edge length in world units. */
  float probe_spacing = 1.0f;       /* Probe grid spacing in world units. */
  uint32_t patch_rays = 512;        /* Cosine-weighted rays per patch (form factors). */
  uint32_t probe_rays = 128;        /* Sphere rays per probe (L1 transfer). */
  /* Links kept per patch, the strongest; the others fold into the nearest kept one. 64
   * still made a 1.5x too bright room, 128 matches 512 within 1% (radiosity_room). */
  uint32_t max_links_per_patch = 128;
  float min_form_factor = 1e-4f;    /* Links below this are dropped. */
  float probe_invalid_backface = 0.25f; /* Backface hit ratio that marks a probe as buried. */
  /* Threads of the ray tracing; null: the calling thread. The result does not depend on it. */
  ParallelFor parallel_for = nullptr;
  /* Called between slices of the work, from the calling thread, with the done fraction (0 to
   * 1). Returning false cancels the bake. */
  std::function<bool(float)> progress;
};

struct BakeStats {
  uint32_t patches = 0;
  uint32_t links = 0;
  uint32_t probes = 0;
  uint32_t invalid_probes = 0;
  uint32_t bricks = 0;
  uint32_t coarse_only_probes = 0; /* Coarse lattice points with no fine probe under them. */
  uint32_t alt_patch_rows = 0;     /* Open-state rows (occluder groups). */
  uint32_t alt_probe_rows = 0;
  uint64_t rays = 0;
  uint64_t rays_backface = 0;   /* Patch rays that hit a back face (cracks, open meshes). */
  uint64_t rays_unmapped = 0;   /* Hits that could not be mapped to a patch. */
  size_t blob_bytes = 0;
  double seconds = 0.0;
};

struct BakeEstimate {
  uint64_t patches = 0;
  uint64_t probes = 0;
  uint64_t blob_bytes = 0;
  /* Peak of the memory the bake needs on top of what is already in use. */
  uint64_t memory_bytes = 0;
  /* Most patches a bake can hold. */
  uint64_t max_patches = 0;
};

/** Approximate size of radiosity_bake() for the same arguments, without ray tracing: a fraction
 * of its time and memory. */
BakeEstimate radiosity_bake_estimate(const BakeInput &input, const BakeSettings &settings);

/** Returns false on empty or degenerate input. The blob is self-contained and versioned. */
bool radiosity_bake(const BakeInput &input,
                    const BakeSettings &settings,
                    std::vector<uint8_t> &r_blob,
                    BakeStats *r_stats = nullptr);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Runtime
 * \{ */

enum class LightType : uint32_t { Sun = 0, Point = 1, Spot = 2 };

/**
 * Light as seen by the GI. Intensity units must match what EEVEE uses for its own
 * diffuse lighting, converted by the caller:
 *  - Sun: color = irradiance on a surface facing the sun (W/m^2).
 *  - Point/Spot: color = radiant intensity (W/sr); irradiance = I * cos / d^2.
 */
struct Light {
  uint64_t id = 0; /* Stable across frames; used to keep the visibility cache. */
  LightType type = LightType::Point;
  float position[3] = {0, 0, 0};
  float direction[3] = {0, 0, -1}; /* Sun / spot emission direction. */
  float color[3] = {1, 1, 1};
  float radius = 0.0f;   /* Soft shadow radius (sun: angular radius in radians). */
  float range = 1e30f;   /* Influence cutoff distance. */
  float spot_cos_outer = -1.0f;
  float spot_cos_inner = -1.0f;
};

/**
 * Probe volume layout, constant after load. Upload once to a UBO.
 * Fine level: sparse 4^3 bricks around geometry, in an atlas of atlas_bricks * 4 texels.
 * Coarse level: dense grid of brick_grid + 1 texels, one probe per brick corner, covering
 * the whole volume so empty space and far-from-geometry points never go black.
 */
struct ProbeGridInfo {
  float origin[3] = {0, 0, 0}; /* World position of probe (0,0,0). */
  float spacing = 1.0f;
  int32_t brick_grid[3] = {0, 0, 0};  /* Brick k covers probes [3k, 3k+3] on each axis. */
  int32_t atlas_bricks[3] = {0, 0, 0};/* Atlas texture size = atlas_bricks * 4 texels. */
};

/** Texture regions written by the last update(); upload only these. */
struct AtlasDirty {
  int32_t z_begin = 0; /* Atlas texel slab [z_begin, z_end) on Z, full X and Y. */
  int32_t z_end = 0;
  bool coarse = false; /* Coarse grid textures changed (small: upload whole). */
  bool patches = false; /* Patch irradiance buffer changed (small: upload whole). */
};

/**
 * Direct patch lookup for static surfaces: the shader rebuilds the bake key from (P, N)
 * and finds the patch in an open-addressing hash. No leaks through thin walls, because the
 * patch solve itself is visibility correct. Constant after load except for the buffer.
 */
struct PatchLookupInfo {
  float inv_cell = 0.0f;  /* Bit-exact quantization used by the bake. */
  float inv_plane = 0.0f;
  uint32_t hash_mask = 0; /* Slot count - 1 (power of two). */
  uint32_t max_probe = 0; /* Longest linear-probe run in the table: shader loop bound. */
};

struct FrameSettings {
  uint32_t shadow_ray_budget = 8192;   /* Rays per frame to refresh moved lights. */
  uint32_t probe_update_divisor = 4;  /* Fraction of probes gathered per frame = 1/N. */
  float sleep_threshold = 1e-4f;      /* Relative change below which the solver sleeps. */
  /* Incremental solve: a patch passes on its exitance change once it exceeds this fraction of
   * the brightest exitance. Lowered step by step to sleep_threshold once nothing exceeds it. */
  float shoot_threshold = 1e-3f;
  /* A probe is gathered again once a patch it sees changed by this fraction of the brightest
   * exitance (summed over the steps). */
  float probe_threshold = 5e-3f;
};

struct FrameStats {
  uint32_t shadow_rays = 0;
  uint32_t probes_gathered = 0;
  bool solver_ran = false;
  uint32_t patches_shot = 0;     /* Incremental solve: patches that passed their change on. */
  uint32_t patches_received = 0; /* and the receivers gathered from them. */
  float max_relative_delta = 0.0f;
  /* Stage CPU times in milliseconds, for the UPBGE profiler. */
  float ms_shadow = 0.0f;
  float ms_direct = 0.0f;
  float ms_solve = 0.0f;
  float ms_probes = 0.0f;
};

struct RadiosityData;
struct RuntimeBVH;

class RadiositySystem {
 public:
  RadiositySystem();
  ~RadiositySystem();
  RadiositySystem(const RadiositySystem &) = delete;
  RadiositySystem &operator=(const RadiositySystem &) = delete;

  /** Copies what it needs; the blob can be freed afterwards. Builds the shadow BVH. */
  bool load(const uint8_t *blob, size_t size);
  /** Threads for update(): shadow rays, direct light, solver sweep and probe gather. */
  void set_parallel_for(ParallelFor parallel_for);
  bool is_loaded() const;

  /** Radiance SH L1 of the world per channel: (c0, c1x, c1y, c1z). */
  void set_sky(const float sky_sh[3][4]);
  /** Full light list every frame. Lights are matched by id. */
  void set_lights(const Light *lights, uint32_t count);
  /** Call after editing patch_albedo() / patch_emission(). */
  void mark_materials_dirty();
  /**
   * Occluder group state, group in [0, group_count): 0 = closed (as baked), 1 = open.
   * Bounces blend linearly between the two baked rows. Shadows of the group count while
   * openness < 0.5; crossing it refreshes the light visibility within the ray budget.
   * Groups add up linearly, exact when they block different rays (separate doors).
   */
  void set_group_openness(uint32_t group, float openness);
  uint32_t group_count() const;

  /** Returns true when a texture changed; dirty() says which part to upload. */
  bool update(const FrameSettings &settings, FrameStats *r_stats = nullptr);
  const AtlasDirty &dirty() const;

  const ProbeGridInfo &grid() const;
  /** brick_grid[0]*[1]*[2] entries for an R32UI texture: [faces:6 | slot:26] or UINT32_MAX. */
  const uint32_t *brick_indirection() const;
  /**
   * RGBA16F texels (raw half bits) for one color channel: (A0, A1x, A1y, A1z) with
   * E(n) = A0 + dot(A1, n). X fastest, ready for a 3D texture upload.
   * atlas: atlas_bricks * 4 texels. coarse: brick_grid + 1 texels.
   */
  const uint16_t *atlas(int channel) const;
  const uint16_t *coarse(int channel) const;

  const PatchLookupInfo &patch_lookup() const;
  /** hash_mask + 1 slots of uvec4: (key lo, key hi, patch index, 0). Static: upload once. */
  const uint32_t *patch_hash() const;
  /**
   * 4 halfs per patch (r, g, b, 0) = indirect irradiance arriving at the patch: bounce
   * gather + sky, no direct light (EEVEE shades that per pixel). Reads as uvec2 with
   * unpackHalf2x16.
   */
  const uint16_t *patch_gi() const;

  uint32_t patch_count() const;
  float *patch_albedo();   /* float4 per patch (rgb + pad). */
  float *patch_emission(); /* float4 per patch (rgb + pad). */
  /** Exitance per patch, float4 (rgb + pad). For debug views. */
  const float *patch_radiosity() const;

 private:
  struct State;
  std::unique_ptr<State> state_;
  ParallelFor parallel_for_ = nullptr;
};

/** \} */

}  // namespace blender::eevee_game::gi
