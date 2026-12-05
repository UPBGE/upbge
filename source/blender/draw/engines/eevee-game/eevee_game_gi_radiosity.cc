/* SPDX-FileCopyrightText: 2026 UPBGE Developers
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee_game
 *
 * Radiosity runtime: blob loading, light visibility cache, incremental solve (Jacobi while an
 * occluder group is open) and probe gather, in parallel through the ParallelFor hook. Steady
 * state (nothing moving) costs nothing: every stage is skipped until one of its inputs changes.
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <unordered_map>

#include "eevee_game_gi_radiosity_private.hh"
#include "eevee_game_tinybvh.hh"

#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
#  include <emmintrin.h>
#  define EGI_SSE
#elif defined(__ARM_NEON) || defined(__aarch64__) || defined(_M_ARM64)
#  include <arm_neon.h>
#  define EGI_NEON
#endif

namespace blender::eevee_game::gi {

/* -------------------------------------------------------------------- */
/** \name 4-wide float helpers (SSE2 / NEON / scalar)
 * \{ */

#if defined(EGI_SSE)
using vf4 = __m128;
static inline vf4 vload(const float *p)
{
  return _mm_load_ps(p);
}
static inline vf4 vsplat(float f)
{
  return _mm_set1_ps(f);
}
static inline vf4 vzero()
{
  return _mm_setzero_ps();
}
static inline vf4 vmadd(vf4 a, vf4 b, vf4 c)
{
  return _mm_add_ps(_mm_mul_ps(a, b), c);
}
static inline vf4 vadd(vf4 a, vf4 b)
{
  return _mm_add_ps(a, b);
}
static inline void vstore(float *p, vf4 v)
{
  _mm_store_ps(p, v);
}
#elif defined(EGI_NEON)
using vf4 = float32x4_t;
static inline vf4 vload(const float *p)
{
  return vld1q_f32(p);
}
static inline vf4 vsplat(float f)
{
  return vdupq_n_f32(f);
}
static inline vf4 vzero()
{
  return vdupq_n_f32(0.0f);
}
static inline vf4 vmadd(vf4 a, vf4 b, vf4 c)
{
  return vmlaq_f32(c, a, b);
}
static inline vf4 vadd(vf4 a, vf4 b)
{
  return vaddq_f32(a, b);
}
static inline void vstore(float *p, vf4 v)
{
  vst1q_f32(p, v);
}
#else
struct vf4 {
  float v[4];
};
static inline vf4 vload(const float *p)
{
  return {{p[0], p[1], p[2], p[3]}};
}
static inline vf4 vsplat(float f)
{
  return {{f, f, f, f}};
}
static inline vf4 vzero()
{
  return vsplat(0.0f);
}
static inline vf4 vmadd(vf4 a, vf4 b, vf4 c)
{
  return {{a.v[0] * b.v[0] + c.v[0], a.v[1] * b.v[1] + c.v[1], a.v[2] * b.v[2] + c.v[2], a.v[3] * b.v[3] + c.v[3]}};
}
static inline vf4 vadd(vf4 a, vf4 b)
{
  return {{a.v[0] + b.v[0], a.v[1] + b.v[1], a.v[2] + b.v[2], a.v[3] + b.v[3]}};
}
static inline void vstore(float *p, vf4 v)
{
  p[0] = v.v[0], p[1] = v.v[1], p[2] = v.v[2], p[3] = v.v[3];
}
#endif

/** \} */

/* Float to IEEE half, round to nearest even (F. Giesen, public domain). F16C is above the
 * x86-64 baseline, so this is the portable path; it runs once per probe value, not per
 * texel copy. */
static inline uint16_t float_to_half(float f)
{
  uint32_t x;
  std::memcpy(&x, &f, 4);
  const uint32_t sign = x & 0x80000000u;
  x ^= sign;
  uint16_t o;
  if (x >= 0x47800000u) {
    o = (x > 0x7f800000u) ? 0x7e00 : 0x7c00; /* NaN stays NaN, overflow -> inf. */
  }
  else if (x < 0x38800000u) {
    /* Subnormal or zero: let the FPU align the mantissa. */
    const uint32_t magic_u = ((127 - 15) + (23 - 10) + 1) << 23;
    float magic, t;
    std::memcpy(&magic, &magic_u, 4);
    std::memcpy(&t, &x, 4);
    t += magic;
    uint32_t u;
    std::memcpy(&u, &t, 4);
    o = uint16_t(u - magic_u);
  }
  else {
    const uint32_t mant_odd = (x >> 13) & 1u;
    x += (uint32_t(15 - 127) << 23) + 0xfffu;
    x += mant_odd;
    o = uint16_t(x >> 13);
  }
  return uint16_t(o | (sign >> 16));
}

/* -------------------------------------------------------------------- */
/** \name Blob format
 * \{ */

constexpr uint32_t BLOB_MAGIC = 0x49474745u; /* "EGGI" */
constexpr uint32_t BLOB_VERSION = 5;

static uint64_t fnv1a(const uint8_t *p, size_t n)
{
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < n; i++) {
    h = (h ^ p[i]) * 0x100000001b3ull;
  }
  return h;
}

template<typename F> static void visit_arrays(RadiosityData &d, F &&f)
{
  f(d.vertices);
  f(d.indices);
  f(d.patch_pos_area);
  f(d.patch_key);
  f(d.patch_group);
  f(d.tri_group);
  f(d.patch_normal);
  f(d.patch_albedo);
  f(d.patch_emission);
  f(d.patch_sky);
  f(d.patch_samples);
  f(d.link_offset);
  f(d.link);
  f(d.patch_link_scale);
  f(d.brick_indirection);
  f(d.probe_link_offset);
  f(d.probe_link);
  f(d.buried_nb_offset);
  f(d.buried_nb);
  f(d.probe_sky);
  f(d.probe_texel_offset);
  f(d.probe_texel);
  f(d.alt_patch_recv);
  f(d.alt_patch_group);
  f(d.alt_patch_link_offset);
  f(d.alt_link);
  f(d.alt_patch_scale);
  f(d.alt_patch_sky);
  f(d.alt_probe_recv);
  f(d.alt_probe_group);
  f(d.alt_probe_link_offset);
  f(d.alt_probe_link);
  f(d.alt_probe_sky);
}

bool radiosity_serialize(const RadiosityData &data, std::vector<uint8_t> &r_blob)
{
  r_blob.clear();
  auto put = [&](const void *p, size_t n) {
    const uint8_t *b = static_cast<const uint8_t *>(p);
    r_blob.insert(r_blob.end(), b, b + n);
  };
  put(&BLOB_MAGIC, 4);
  put(&BLOB_VERSION, 4);
  put(&data.grid, sizeof(ProbeGridInfo));
  put(&data.scalars, sizeof(BlobScalars));
  visit_arrays(const_cast<RadiosityData &>(data), [&](auto &v) {
    const uint64_t count = v.size();
    put(&count, 8);
    put(v.data(), count * sizeof(v[0]));
  });
  const uint64_t h = fnv1a(r_blob.data(), r_blob.size());
  put(&h, 8);
  return true;
}

/* The blob lives in user files: validate every index before the runtime trusts it. */
static bool validate(const RadiosityData &d)
{
  const uint32_t np = d.patch_count();
  const uint32_t nq = d.probe_count();
  const uint64_t atlas_texels = uint64_t(d.grid.atlas_bricks[0]) * d.grid.atlas_bricks[1] *
                                d.grid.atlas_bricks[2] * BRICK_PROBES * BRICK_PROBES * BRICK_PROBES;
  const uint64_t coarse_texels = uint64_t(d.grid.brick_grid[0] + 1) * (d.grid.brick_grid[1] + 1) *
                                 (d.grid.brick_grid[2] + 1);
  const uint64_t bricks = uint64_t(d.grid.brick_grid[0]) * d.grid.brick_grid[1] * d.grid.brick_grid[2];
  auto csr_ok = [](const std::vector<uint32_t> &off, size_t rows, size_t items) {
    if (off.size() != rows + 1 || off[0] != 0 || off.back() != items) {
      return false;
    }
    for (size_t i = 0; i < rows; i++) {
      if (off[i] > off[i + 1]) {
        return false;
      }
    }
    return true;
  };
  if (np == 0 || d.indices.size() % 3 || d.patch_normal.size() != np || d.patch_key.size() != np ||
      !(d.scalars.patch_inv_cell > 0.0f) || !(d.scalars.patch_inv_plane > 0.0f) || d.patch_albedo.size() != np ||
      d.patch_emission.size() != np || d.patch_sky.size() != np ||
      d.patch_samples.size() != size_t(np) * PATCH_SAMPLES || d.patch_link_scale.size() != np ||
      d.scalars.valid_probe_count > nq || d.probe_sky.size() != size_t(nq) * 10 ||
      d.brick_indirection.size() != bricks || !(d.grid.spacing > 0.0f) ||
      !csr_ok(d.link_offset, np, d.link.size()) ||
      !csr_ok(d.probe_link_offset, nq, d.probe_link.size()) ||
      !csr_ok(d.buried_nb_offset, nq - d.scalars.valid_probe_count, d.buried_nb.size()) ||
      !csr_ok(d.probe_texel_offset, nq, d.probe_texel.size()))
  {
    return false;
  }
  for (uint64_t k : d.patch_key) {
    if (k >> 63) {
      return false;
    }
  }
  for (uint32_t i : d.indices) {
    if (i >= d.vertices.size()) {
      return false;
    }
  }
  for (uint32_t l : d.link) {
    if ((l >> LINK_COUNT_BITS) >= np) {
      return false;
    }
  }
  for (const ProbeLink &l : d.probe_link) {
    if (l.src >= np) {
      return false;
    }
  }
  for (uint32_t q : d.buried_nb) {
    if (q >= d.scalars.valid_probe_count) {
      return false;
    }
  }
  /* Occluder groups. Receivers of alternate rows must be ascending: the runtime builds
   * per-receiver row ranges from them. */
  const uint32_t ng = d.scalars.group_count;
  const size_t arows = d.alt_patch_recv.size(), prows = d.alt_probe_recv.size();
  if (ng > MAX_OCCLUDER_GROUPS || d.patch_group.size() != np || d.tri_group.size() != d.indices.size() / 3 ||
      d.alt_patch_group.size() != arows || d.alt_patch_scale.size() != arows || d.alt_patch_sky.size() != arows ||
      d.alt_probe_group.size() != prows || d.alt_probe_sky.size() != prows * 10 ||
      !csr_ok(d.alt_patch_link_offset, arows, d.alt_link.size()) ||
      !csr_ok(d.alt_probe_link_offset, prows * 2, d.alt_probe_link.size()))
  {
    return false;
  }
  for (uint16_t g : d.patch_group) {
    if (g > ng) {
      return false;
    }
  }
  for (uint16_t g : d.tri_group) {
    if (g > ng) {
      return false;
    }
  }
  for (size_t r = 0; r < arows; r++) {
    if (d.alt_patch_recv[r] >= np || (r && d.alt_patch_recv[r] < d.alt_patch_recv[r - 1]) ||
        d.alt_patch_group[r] == 0 || d.alt_patch_group[r] > ng)
    {
      return false;
    }
  }
  for (size_t r = 0; r < prows; r++) {
    if (d.alt_probe_recv[r] >= d.scalars.valid_probe_count ||
        (r && d.alt_probe_recv[r] < d.alt_probe_recv[r - 1]) || d.alt_probe_group[r] == 0 ||
        d.alt_probe_group[r] > ng)
    {
      return false;
    }
  }
  for (uint32_t l : d.alt_link) {
    if ((l >> LINK_COUNT_BITS) >= np) {
      return false;
    }
  }
  for (const ProbeLink &l : d.alt_probe_link) {
    if (l.src >= np) {
      return false;
    }
  }
  for (uint32_t t : d.probe_texel) {
    if ((t & TEXEL_COARSE_BIT) ? (t & ~TEXEL_COARSE_BIT) >= coarse_texels : t >= atlas_texels) {
      return false;
    }
  }
  for (uint32_t b : d.brick_indirection) {
    if (b != EMPTY_BRICK && (b & BRICK_SLOT_MASK) >= atlas_texels / 64) {
      return false;
    }
  }
  return true;
}

bool radiosity_deserialize(const uint8_t *blob, size_t size, RadiosityData &r_data)
{
  if (!blob || size < 16 + sizeof(ProbeGridInfo)) {
    return false;
  }
  uint64_t stored_hash;
  std::memcpy(&stored_hash, blob + size - 8, 8);
  if (fnv1a(blob, size - 8) != stored_hash) {
    return false;
  }
  size_t pos = 0;
  const size_t end = size - 8;
  auto get = [&](void *p, size_t n) {
    if (n > end - pos) {
      return false;
    }
    if (n == 0) {
      return true; /* Empty vectors have a null data(). */
    }
    std::memcpy(p, blob + pos, n);
    pos += n;
    return true;
  };
  uint32_t magic = 0, version = 0;
  if (!get(&magic, 4) || !get(&version, 4) || magic != BLOB_MAGIC || version != BLOB_VERSION ||
      !get(&r_data.grid, sizeof(ProbeGridInfo)) || !get(&r_data.scalars, sizeof(BlobScalars)))
  {
    return false;
  }
  bool ok = true;
  visit_arrays(r_data, [&](auto &v) {
    uint64_t count = 0;
    if (!ok || !get(&count, 8) || count > (end - pos) / sizeof(v[0])) {
      ok = false;
      return;
    }
    v.resize(size_t(count));
    ok = get(v.data(), size_t(count) * sizeof(v[0]));
  });
  return ok && pos == end && validate(r_data);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Runtime state
 * \{ */

struct LightSlot {
  Light light;
  bool seen = false;
  /* Unoccluded shadow samples per patch, 0..PATCH_SAMPLES. */
  std::vector<uint8_t> vis;
  uint32_t cursor = 0;
  /* Patches still to refresh since the last move; the cursor keeps cycling so a light
   * that moves every frame still refreshes every patch within N / budget frames. */
  uint32_t pending = 0;
  /* Never traced yet: refresh outside the budget so the light never pops in unshadowed. */
  bool fresh = true;
  /* The pending refresh comes only from a group opening: a patch that already sees the
   * light through all its samples cannot lose visibility, so it is skipped for free. */
  bool skip_full = false;
};

struct RadiositySystem::State {
  RadiosityData d;
  std::vector<tinybvh::bvhvec4> bvh_verts;
  tinybvh::BVH4_CPU bvh;
  bool has_static = false;

  /* Occluder groups: one small BVH per group, null when the group has no triangles. They
   * block shadow rays while openness < 0.5. */
  std::vector<std::unique_ptr<tinybvh::BVH4_CPU>> group_bvh;
  std::vector<const tinybvh::BVH4_CPU *> blockers; /* Closed groups with geometry. */
  std::vector<float> openness;                     /* Index = group id, [0] unused. */
  /* Alternate-row ranges per receiver (CSR over the baked alt_* rows). */
  std::vector<uint32_t> alt_patch_begin;
  std::vector<uint32_t> alt_probe_begin;

  std::vector<float4> B;      /* Exitance (rgb). */
  std::vector<float4> B_next; /* Jacobi target of the sweep, swapped with B after it. */
  /* Incremental solve (stage 3), while no occluder group is open:
   *   G_i = scale_i * sum_j count_ij * (B_j - U_j)   bounce irradiance gathered so far,
   *   B_i = E_i + rho_i * (D_i + G_i),               U = exitance not passed on yet.
   * A change of the inputs changes B and goes to U; only the patches whose U is above a
   * threshold pass it on, through the transposed links: a light that moves in a corner of the
   * level costs in proportion to what it changes, not to the level. */
  std::vector<float4> G;
  std::vector<float4> U;
  std::vector<float4> U_shot;  /* The part of U passed on this step, w = 1 when any. */
  std::vector<uint32_t> tr_offset; /* Receivers of each source patch, CSR. */
  std::vector<uint32_t> tr_recv;
  std::vector<uint8_t> recv_mark;
  std::vector<uint32_t> recv_list;
  std::vector<uint32_t> active_list;
  std::vector<float4> G_resync;
  bool inc_valid = true;    /* G matches B - U (false after a Jacobi sweep). */
  bool inputs_dirty = true; /* E or rho changed: every patch needs its new target. */
  bool direct_changed = false; /* D or S changed for the patches marked in d_changed. */
  std::vector<uint8_t> d_changed;
  /* Patches whose U changed since the last selection of the active ones. */
  std::vector<uint8_t> touched;
  std::vector<uint32_t> touched_list;
  bool select_all = true; /* The threshold dropped: every patch is a candidate. */
  float shoot_rel = 0.0f;   /* Threshold of U, relative to the brightest exitance. */
  float max_b = 0.0f;
  uint32_t resync_cursor = 0;
  /* Probes that see each patch (CSR over the valid probes' links), the buried probes that
   * average each valid probe, and the exitance change of each patch not yet passed on to its
   * probes: the probes are gathered when what they see changed. */
  std::vector<uint32_t> pt_offset;
  std::vector<uint32_t> pt_probe;
  std::vector<uint32_t> bd_offset;
  std::vector<uint32_t> bd_probe;
  std::vector<float> probe_acc;
  std::vector<uint8_t> probe_mark; /* 1 = dirty, 2 = in this step's buried list. */
  std::vector<uint32_t> probe_list;
  std::vector<uint32_t> buried_list;
  uint32_t dirty_cursor = 0;
  std::vector<float4> D; /* Direct + sky irradiance (rgb). */
  std::vector<float4> S; /* Sky irradiance alone (rgb). */
  std::vector<uint16_t> patch_gi; /* Indirect irradiance, 4 halfs per patch. */
  std::vector<uint32_t> patch_hash;
  PatchLookupInfo lookup;
  float sky[3][4] = {};
  std::vector<LightSlot> lights;

  bool direct_dirty = true;
  bool solver_awake = true;
  uint32_t probe_cursor = 0;
  uint32_t probes_pending = 0;
  /* Pre-convolved irradiance per probe, 3 channels x 4: the source of every texel copy and
   * of the buried-probe averages. */
  std::vector<float> probe_A;
  std::vector<uint16_t> atlas[3];
  std::vector<uint16_t> coarse[3];
  AtlasDirty dirty;
};

static inline bool light_moved(const Light &a, const Light &b)
{
  auto ne = [](float x, float y) { return std::fabs(x - y) > 1e-5f * std::max(1.0f, std::fabs(x)); };
  return a.type != b.type || ne(a.radius, b.radius) || ne(a.range, b.range) ||
         ne(a.spot_cos_outer, b.spot_cos_outer) || ne(a.position[0], b.position[0]) ||
         ne(a.position[1], b.position[1]) || ne(a.position[2], b.position[2]) ||
         ne(a.direction[0], b.direction[0]) || ne(a.direction[1], b.direction[1]) ||
         ne(a.direction[2], b.direction[2]);
}

static inline bool light_recolored(const Light &a, const Light &b)
{
  return a.color[0] != b.color[0] || a.color[1] != b.color[1] || a.color[2] != b.color[2] ||
         a.spot_cos_inner != b.spot_cos_inner;
}

/* Fixed disk pattern for soft shadow samples, one per patch sample. */
static constexpr float SHADOW_DISK[PATCH_SAMPLES][2] = {{0.5f, 0.5f}, {-0.5f, 0.5f}, {-0.5f, -0.5f}, {0.5f, -0.5f}};

static inline void ortho(const float n[3], float t[3], float b[3])
{
  const float s = std::copysign(1.0f, n[2]);
  const float a = -1.0f / (s + n[2]);
  const float c = n[0] * n[1] * a;
  t[0] = 1.0f + s * n[0] * n[0] * a, t[1] = s * c, t[2] = -s * n[0];
  b[0] = c, b[1] = s + n[1] * n[1] * a, b[2] = -n[1];
}

/* Traces the shadow samples of one patch. Returns rays used. */
static uint32_t refresh_patch(const RadiosityData &d,
                              const tinybvh::BVH4_CPU *bvh,
                              const std::vector<const tinybvh::BVH4_CPU *> &blockers,
                              LightSlot &slot,
                              uint32_t i)
{
  const Light &L = slot.light;
  const float4 &c = d.patch_pos_area[i];
  const float4 &n = d.patch_normal[i];

  float to_light[3];
  float dist = BVH_FAR;
  if (L.type == LightType::Sun) {
    to_light[0] = -L.direction[0], to_light[1] = -L.direction[1], to_light[2] = -L.direction[2];
  }
  else {
    to_light[0] = L.position[0] - c.x, to_light[1] = L.position[1] - c.y, to_light[2] = L.position[2] - c.z;
    dist = std::sqrt(to_light[0] * to_light[0] + to_light[1] * to_light[1] + to_light[2] * to_light[2]);
    if (dist > L.range || dist <= 0.0f) {
      slot.vis[i] = 0;
      return 0;
    }
    const float inv = 1.0f / dist;
    to_light[0] *= inv, to_light[1] *= inv, to_light[2] *= inv;
  }
  /* Back-facing patches get no direct light; skip their rays. The patch-center test is
   * conservative for large patches, which is acceptable at this resolution. */
  if (to_light[0] * n.x + to_light[1] * n.y + to_light[2] * n.z <= 0.0f) {
    slot.vis[i] = 0;
    return 0;
  }
  float t[3], b[3];
  ortho(to_light, t, b);
  const float spread = (L.type == LightType::Sun) ? std::tan(L.radius) : L.radius;

  uint8_t visible = 0;
  for (uint32_t k = 0; k < PATCH_SAMPLES; k++) {
    const float4 &o = d.patch_samples[size_t(i) * PATCH_SAMPLES + k];
    const float ox = SHADOW_DISK[k][0] * spread, oy = SHADOW_DISK[k][1] * spread;
    const bool sun = L.type == LightType::Sun;
    const float o3[3] = {o.x, o.y, o.z};
    float dir[3];
    for (int a = 0; a < 3; a++) {
      dir[a] = sun ? to_light[a] + t[a] * ox + b[a] * oy : (L.position[a] + t[a] * ox + b[a] * oy) - o3[a];
    }
    const float len = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
    if (len <= 0.0f) {
      continue;
    }
    const float inv = 1.0f / len;
    /* Point lights: stop just short of the light so its own proxy geometry (if any was
     * baked) does not occlude it. */
    tinybvh::Ray ray(tinybvh::bvhvec3(o.x, o.y, o.z),
                     tinybvh::bvhvec3(dir[0] * inv, dir[1] * inv, dir[2] * inv),
                     sun ? BVH_FAR : std::max(0.0f, len - 1e-3f));
    bool occluded = bvh && bvh->IsOccluded(ray);
    for (size_t g = 0; !occluded && g < blockers.size(); g++) {
      occluded = blockers[g]->IsOccluded(ray);
    }
    visible += occluded ? 0 : 1;
  }
  slot.vis[i] = visible;
  return PATCH_SAMPLES;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name API
 * \{ */

RadiositySystem::RadiositySystem() = default;
RadiositySystem::~RadiositySystem() = default;

bool RadiositySystem::load(const uint8_t *blob, size_t size)
{
  auto st = std::make_unique<State>();
  if (!radiosity_deserialize(blob, size, st->d)) {
    state_.reset();
    return false;
  }
  RadiosityData &d = st->d;
  st->bvh_verts.resize(d.vertices.size());
  for (size_t i = 0; i < d.vertices.size(); i++) {
    st->bvh_verts[i] = tinybvh::bvhvec4(d.vertices[i].x, d.vertices[i].y, d.vertices[i].z, 0);
  }
  /* Static triangles and each occluder group get their own BVH, so a door that moves never
   * forces a rebuild and a closed group costs one extra root test per shadow ray. */
  const uint32_t ng = d.scalars.group_count;
  std::vector<std::vector<uint32_t>> group_idx(ng + 1);
  for (size_t t = 0; t < d.tri_group.size(); t++) {
    group_idx[d.tri_group[t]].insert(group_idx[d.tri_group[t]].end(), d.indices.begin() + t * 3,
                                     d.indices.begin() + t * 3 + 3);
  }
  st->has_static = !group_idx[0].empty();
  if (st->has_static) {
    st->bvh.Build(st->bvh_verts.data(), group_idx[0].data(), uint32_t(group_idx[0].size() / 3));
  }
  st->group_bvh.resize(ng + 1);
  for (uint32_t g = 1; g <= ng; g++) {
    if (!group_idx[g].empty()) {
      st->group_bvh[g] = std::make_unique<tinybvh::BVH4_CPU>();
      st->group_bvh[g]->Build(st->bvh_verts.data(), group_idx[g].data(), uint32_t(group_idx[g].size() / 3));
    }
  }
  st->openness.assign(ng + 1, 0.0f);
  for (uint32_t g = 1; g <= ng; g++) {
    if (st->group_bvh[g]) {
      st->blockers.push_back(st->group_bvh[g].get());
    }
  }
  /* The BVHs copy the triangles into their leaves; the source arrays are not needed. */
  st->bvh_verts = {};
  d.vertices = {};
  d.indices = {};
  d.tri_group = {};

  auto build_begin = [](const std::vector<uint32_t> &recv, uint32_t rows, std::vector<uint32_t> &r_begin) {
    r_begin.assign(size_t(rows) + 1, 0);
    for (uint32_t r : recv) {
      r_begin[r + 1]++;
    }
    for (uint32_t i = 0; i < rows; i++) {
      r_begin[i + 1] += r_begin[i];
    }
  };
  build_begin(d.alt_patch_recv, d.patch_count(), st->alt_patch_begin);
  build_begin(d.alt_probe_recv, d.probe_count(), st->alt_probe_begin);

  const uint32_t np = d.patch_count();
  st->B.assign(np, {0, 0, 0, 0});
  st->B_next.assign(np, {0, 0, 0, 0});
  st->D.assign(np, {0, 0, 0, 0});
  const uint64_t texels = uint64_t(d.grid.atlas_bricks[0]) * d.grid.atlas_bricks[1] * d.grid.atlas_bricks[2] *
                          BRICK_PROBES * BRICK_PROBES * BRICK_PROBES;
  const uint64_t coarse_texels = uint64_t(d.grid.brick_grid[0] + 1) * (d.grid.brick_grid[1] + 1) *
                                 (d.grid.brick_grid[2] + 1);
  for (int ch = 0; ch < 3; ch++) {
    st->atlas[ch].assign(size_t(texels) * 4, 0);
    st->coarse[ch].assign(size_t(coarse_texels) * 4, 0);
  }
  st->probe_A.assign(size_t(d.probe_count()) * 12, 0.0f);
  st->S.assign(np, {0, 0, 0, 0});
  st->patch_gi.assign(size_t(np) * 4, 0);

  /* Neighbors the shader may blend with: its bilinear lookup reads the 4 cells around a point,
   * and a cell across a wall holds another surface, lit by other light (the ceiling strip
   * outside a room sees the sky: a bright, tinted corner inside). Bit s of the fourth half
   * of a patch: its neighbor at +t0, -t0, +t1, -t1, then at (+t0, +t1), (-t0, +t1),
   * (+t0, -t1), (-t0, -t1) (t0, t1 the tangent axes of its key) is reachable along the
   * surface, or there is none. A diagonal one is tested on its own: in a corner of two walls
   * neither side neighbor exists, and the one beyond both walls does. Static patches only: the others keep all
   * of their neighbors. Reachable: no static geometry on the path from one center to the
   * other through a point lifted off the surface by a quarter cell, which clears the chord of
   * a convex surface and none of a wall. */
  {
    std::unordered_map<uint64_t, uint32_t> key_index;
    key_index.reserve(size_t(np) * 2);
    for (uint32_t i = 0; i < np; i++) {
      if (d.patch_group[i] == 0) {
        key_index.emplace(d.patch_key[i], i);
      }
    }
    const float cell = 1.0f / d.scalars.patch_inv_cell;
    const float eps = 0.02f * cell;
    const float lift = 0.25f * cell;
    auto occluded = [&](const float a[3], const float b[3]) {
      if (!st->has_static) {
        return false;
      }
      const float dx = b[0] - a[0], dy = b[1] - a[1], dz = b[2] - a[2];
      const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
      if (len <= 1e-6f) {
        return false;
      }
      tinybvh::Ray ray(tinybvh::bvhvec3(a[0], a[1], a[2]),
                       tinybvh::bvhvec3(dx / len, dy / len, dz / len),
                       len);
      return st->bvh.IsOccluded(ray);
    };
    const uint64_t m20 = 0xFFFFFu;
    for (uint32_t i = 0; i < np; i++) {
      uint32_t bits = 0xFFu;
      if (d.patch_group[i] == 0) {
        const uint64_t key = d.patch_key[i];
        const uint64_t dir = key >> 60;
        const int a = int(dir >> 1);
        const int tan[2] = {(a + 1) % 3, (a + 2) % 3};
        const int64_t c[3] = {int64_t(key & m20), int64_t((key >> 20) & m20), int64_t((key >> 40) & m20)};
        const float4 &pi = d.patch_pos_area[i];
        const float4 &ni = d.patch_normal[i];
        const float from[3] = {pi.x + ni.x * eps, pi.y + ni.y * eps, pi.z + ni.z * eps};
        for (int s = 0; s < 8; s++) {
          int64_t cc[3] = {c[0], c[1], c[2]};
          if (s < 4) {
            cc[tan[s >> 1]] += (s & 1) ? -1 : 1;
          }
          else {
            cc[tan[0]] += (s & 1) ? -1 : 1;
            cc[tan[1]] += (s & 2) ? -1 : 1;
          }
          /* Also on the next plane cells: a sloped surface crosses them. */
          uint32_t j = UINT32_MAX;
          for (int dp : {0, -1, 1}) {
            int64_t q[3] = {cc[0], cc[1], cc[2]};
            q[a] += dp;
            const uint64_t nk = (uint64_t(q[0]) & m20) | ((uint64_t(q[1]) & m20) << 20) |
                                ((uint64_t(q[2]) & m20) << 40) | (dir << 60);
            auto it = key_index.find(nk);
            if (it != key_index.end()) {
              j = it->second;
              break;
            }
          }
          if (j == UINT32_MAX) {
            continue;
          }
          const float4 &pj = d.patch_pos_area[j];
          const float4 &nj = d.patch_normal[j];
          const float to[3] = {pj.x + nj.x * eps, pj.y + nj.y * eps, pj.z + nj.z * eps};
          const float mid[3] = {(pi.x + pj.x) * 0.5f + (ni.x + nj.x) * 0.5f * lift,
                                (pi.y + pj.y) * 0.5f + (ni.y + nj.y) * 0.5f * lift,
                                (pi.z + pj.z) * 0.5f + (ni.z + nj.z) * 0.5f * lift};
          if (occluded(from, mid) || occluded(mid, to)) {
            bits &= ~(1u << s);
          }
        }
      }
      st->patch_gi[size_t(i) * 4 + 3] = float_to_half(float(bits));
    }
  }

  /* Patch hash: load factor <= 0.5, linear probing. The longest run is recorded so the
   * shader loop has a hard bound and never spins on a miss. */
  uint32_t slots = 64;
  while (slots < np * 2) {
    slots <<= 1;
  }
  st->patch_hash.assign(size_t(slots) * 4, 0);
  for (uint32_t i = 0; i < slots; i++) {
    st->patch_hash[i * 4 + 1] = PATCH_HASH_EMPTY;
  }
  uint32_t max_probe = 0;
  for (uint32_t i = 0; i < np; i++) {
    const uint32_t lo = uint32_t(d.patch_key[i]), hi = uint32_t(d.patch_key[i] >> 32);
    uint32_t h = patch_key_hash(lo, hi) & (slots - 1), run = 1;
    while (st->patch_hash[h * 4 + 1] != PATCH_HASH_EMPTY) {
      h = (h + 1) & (slots - 1);
      run++;
    }
    st->patch_hash[h * 4 + 0] = lo;
    st->patch_hash[h * 4 + 1] = hi;
    st->patch_hash[h * 4 + 2] = i;
    max_probe = std::max(max_probe, run);
  }
  st->lookup = {d.scalars.patch_inv_cell, d.scalars.patch_inv_plane, slots - 1, max_probe};
  st->probes_pending = d.probe_count();

  /* Incremental solve: B = G = U = 0 is consistent. Transposed patch links (count sort). */
  st->G.assign(np, {0, 0, 0, 0});
  st->U.assign(np, {0, 0, 0, 0});
  st->U_shot.assign(np, {0, 0, 0, 0});
  st->recv_mark.assign(np, 0);
  st->probe_acc.assign(np, 0.0f);
  st->d_changed.assign(np, 0);
  st->touched.assign(np, 0);
  auto transpose = [](uint32_t rows,
                      uint32_t cols,
                      const auto &row_cols,
                      std::vector<uint32_t> &r_offset,
                      std::vector<uint32_t> &r_items) {
    r_offset.assign(size_t(cols) + 1, 0);
    for (uint32_t r = 0; r < rows; r++) {
      row_cols(r, [&](uint32_t c) { r_offset[c + 1]++; });
    }
    for (uint32_t c = 0; c < cols; c++) {
      r_offset[c + 1] += r_offset[c];
    }
    r_items.resize(r_offset[cols]);
    std::vector<uint32_t> fill(r_offset.begin(), r_offset.end() - 1);
    for (uint32_t r = 0; r < rows; r++) {
      row_cols(r, [&](uint32_t c) { r_items[fill[c]++] = r; });
    }
  };
  transpose(np, np,
            [&](uint32_t i, const auto &emit) {
              for (uint32_t l = d.link_offset[i]; l < d.link_offset[i + 1]; l++) {
                emit(d.link[l] >> LINK_COUNT_BITS);
              }
            },
            st->tr_offset, st->tr_recv);
  const uint32_t nq = d.probe_count(), nvalid = d.scalars.valid_probe_count;
  transpose(nvalid, np,
            [&](uint32_t p, const auto &emit) {
              for (uint32_t l = d.probe_link_offset[p]; l < d.probe_link_offset[p + 1]; l++) {
                emit(d.probe_link[l].src);
              }
            },
            st->pt_offset, st->pt_probe);
  transpose(nq - nvalid, nvalid,
            [&](uint32_t b, const auto &emit) {
              for (uint32_t k = d.buried_nb_offset[b]; k < d.buried_nb_offset[b + 1]; k++) {
                emit(d.buried_nb[k]);
              }
            },
            st->bd_offset, st->bd_probe);
  for (uint32_t &b : st->bd_probe) {
    b += nvalid;
  }
  st->probe_mark.assign(nq, 0);

  state_ = std::move(st);
  return true;
}

uint32_t RadiositySystem::group_count() const
{
  return state_ ? state_->d.scalars.group_count : 0;
}

void RadiositySystem::set_group_openness(uint32_t group, float openness)
{
  if (!state_ || group >= state_->openness.size() || group == 0) {
    return;
  }
  State &st = *state_;
  const float o = std::clamp(openness, 0.0f, 1.0f);
  const float old = st.openness[group];
  if (std::fabs(o - old) < 1e-4f) {
    return;
  }
  st.openness[group] = o;
  /* Sky rows and bounce rows blend linearly: refresh D/S, the solve and the probes. */
  st.direct_dirty = true;
  st.solver_awake = true;
  st.inputs_dirty = true;
  st.probes_pending = st.d.probe_count();

  /* Shadows flip at 0.5. Visibility only needs refreshing when the blocking set changes. */
  const bool was_closed = old < 0.5f, is_closed = o < 0.5f;
  if (was_closed != is_closed && st.group_bvh[group]) {
    st.blockers.clear();
    for (uint32_t g = 1; g < st.openness.size(); g++) {
      if (st.group_bvh[g] && st.openness[g] < 0.5f) {
        st.blockers.push_back(st.group_bvh[g].get());
      }
    }
    const uint32_t np = st.d.patch_count();
    for (LightSlot &slot : st.lights) {
      /* Opening can only add light: patches already fully lit are skipped. Closing (or any
       * refresh already in flight) must look at every patch. */
      slot.skip_full = (slot.pending == 0) && !is_closed;
      slot.pending = np;
    }
  }
}

void RadiositySystem::set_parallel_for(ParallelFor parallel_for)
{
  parallel_for_ = parallel_for;
}

bool RadiositySystem::is_loaded() const
{
  return state_ != nullptr;
}

void RadiositySystem::set_sky(const float sky_sh[3][4])
{
  if (!state_) {
    return;
  }
  if (std::memcmp(state_->sky, sky_sh, sizeof(state_->sky)) != 0) {
    std::memcpy(state_->sky, sky_sh, sizeof(state_->sky));
    state_->direct_dirty = true;
    /* The probes see the sky directly, not only through the patches. */
    state_->probes_pending = state_->d.probe_count();
  }
}

void RadiositySystem::set_lights(const Light *lights, uint32_t count)
{
  if (!state_) {
    return;
  }
  State &st = *state_;
  const uint32_t np = st.d.patch_count();
  for (LightSlot &s : st.lights) {
    s.seen = false;
  }
  for (uint32_t li = 0; li < count; li++) {
    const Light &L = lights[li];
    LightSlot *slot = nullptr;
    for (LightSlot &s : st.lights) {
      if (s.light.id == L.id) {
        slot = &s;
        break;
      }
    }
    if (!slot) {
      st.lights.emplace_back();
      slot = &st.lights.back();
      slot->light = L;
      slot->vis.assign(np, 0);
      /* Traced fully on the next update (see LightSlot::fresh). One-off cost on spawn. */
      slot->pending = np;
      slot->cursor = 0;
      st.direct_dirty = true;
    }
    else {
      if (light_moved(slot->light, L)) {
        slot->pending = np;
        slot->skip_full = false;
        st.direct_dirty = true;
      }
      else if (light_recolored(slot->light, L)) {
        st.direct_dirty = true;
      }
      slot->light = L;
    }
    slot->seen = true;
  }
  const size_t before = st.lights.size();
  st.lights.erase(std::remove_if(st.lights.begin(), st.lights.end(), [](const LightSlot &s) { return !s.seen; }),
                  st.lights.end());
  if (st.lights.size() != before) {
    st.direct_dirty = true;
  }
}

void RadiositySystem::mark_materials_dirty()
{
  if (state_) {
    state_->solver_awake = true;
    state_->inputs_dirty = true;
  }
}

/**
 * sum_l count_l * X[src_l] over the links [l, e) of one receiver row, X = 4 floats per patch.
 * Per link: one 4-byte link load, one 16-byte X load, int->float, one multiply-add. Bandwidth
 * bound, so the decode ALU is hidden. Two accumulators hide the add latency.
 */
static inline vf4 row_gather(const uint32_t *link, uint32_t l, const uint32_t e, const float *X)
{
  vf4 a0 = vzero(), a1 = vzero();
#if defined(EGI_SSE)
  /* Decode 4 links per step with SIMD: one AND + one cvtepi32 for the counts, one shift + AND
   * for the byte offsets (src * 16 bytes = src << 2 floats). */
  const __m128i count_mask = _mm_set1_epi32(int(LINK_COUNT_MASK));
  const __m128i offs_mask = _mm_set1_epi32(~3);
  for (; l + 4 <= e; l += 4) {
    const __m128i k = _mm_loadu_si128(reinterpret_cast<const __m128i *>(link + l));
    const __m128 cnt = _mm_cvtepi32_ps(_mm_and_si128(k, count_mask));
    alignas(16) uint32_t o[4];
    _mm_store_si128(reinterpret_cast<__m128i *>(o),
                    _mm_and_si128(_mm_srli_epi32(k, LINK_COUNT_BITS - 2), offs_mask));
    a0 = vmadd(_mm_shuffle_ps(cnt, cnt, 0x00), vload(X + o[0]), a0);
    a1 = vmadd(_mm_shuffle_ps(cnt, cnt, 0x55), vload(X + o[1]), a1);
    a0 = vmadd(_mm_shuffle_ps(cnt, cnt, 0xAA), vload(X + o[2]), a0);
    a1 = vmadd(_mm_shuffle_ps(cnt, cnt, 0xFF), vload(X + o[3]), a1);
  }
#endif
  for (; l + 1 < e; l += 2) {
    const uint32_t k0 = link[l], k1 = link[l + 1];
    a0 = vmadd(vsplat(float(k0 & LINK_COUNT_MASK)), vload(X + size_t(k0 >> LINK_COUNT_BITS) * 4), a0);
    a1 = vmadd(vsplat(float(k1 & LINK_COUNT_MASK)), vload(X + size_t(k1 >> LINK_COUNT_BITS) * 4), a1);
  }
  if (l < e) {
    const uint32_t k0 = link[l];
    a0 = vmadd(vsplat(float(k0 & LINK_COUNT_MASK)), vload(X + size_t(k0 >> LINK_COUNT_BITS) * 4), a0);
  }
  return vadd(a0, a1);
}

bool RadiositySystem::update(const FrameSettings &fs, FrameStats *r_stats)
{
  FrameStats stats;
  if (!state_) {
    return false;
  }
  State &st = *state_;
  const RadiosityData &d = st.d;
  const uint32_t np = d.patch_count();

  using clock = std::chrono::steady_clock;
  auto ms_since = [](clock::time_point t) {
    return std::chrono::duration<float, std::milli>(clock::now() - t).count();
  };
  auto t = clock::now();

  /* Every stage writes per patch or per probe only, so their items run in parallel. */
  const ParallelFor parallel_for = parallel_for_;
  auto par = [parallel_for](uint32_t n, uint32_t grain, const std::function<void(uint32_t, uint32_t)> &fn) {
    if (n == 0) {
      return;
    }
    if (parallel_for) {
      parallel_for(n, grain, fn);
    }
    else {
      fn(0, n);
    }
  };
  std::mutex reduce_mutex;

  /* ---- 1. Shadow visibility refresh. ----
   * In rounds of consecutive patches from the cursor, sized by the remaining ray budget and by
   * the rays per patch of the previous round: most patches of a local light are out of its
   * range or face away and trace nothing, so the rounds grow instead of shrinking to a few
   * patches each. At least 256 patches per round: smaller ones cost more in scheduling than in
   * rays (the budget may be exceeded by that much). */
  uint32_t budget = fs.shadow_ray_budget;
  bool vis_changed = false;
  const tinybvh::BVH4_CPU *static_bvh = st.has_static ? &st.bvh : nullptr;
  for (LightSlot &slot : st.lights) {
    if (slot.pending == 0) {
      continue;
    }
    const bool full = slot.fresh;
    slot.fresh = false;
    float rays_per_patch = float(PATCH_SAMPLES);
    while (slot.pending > 0 && (full || budget > 0)) {
      const float wanted = std::min(float(budget) / std::max(rays_per_patch, 1e-3f), float(np));
      const uint32_t count = full ? slot.pending :
                                    std::min(slot.pending, std::max(256u, uint32_t(wanted)));
      const uint32_t cursor = slot.cursor;
      uint32_t rays = 0;
      par(count, 64, [&](uint32_t begin, uint32_t end) {
        uint32_t local_rays = 0;
        for (uint32_t k = begin; k < end; k++) {
          uint32_t i = cursor + k;
          i = (i >= np) ? i - np : i;
          if (slot.skip_full && slot.vis[i] == PATCH_SAMPLES) {
            continue;
          }
          local_rays += refresh_patch(d, static_bvh, st.blockers, slot, i);
        }
        std::lock_guard<std::mutex> lock(reduce_mutex);
        rays += local_rays;
      });
      slot.cursor = uint32_t((uint64_t(cursor) + count) % np);
      slot.pending -= count;
      stats.shadow_rays += rays;
      budget = full ? budget : (rays > budget ? 0 : budget - rays);
      rays_per_patch = float(rays) / float(count);
    }
    vis_changed = true;
  }

  stats.ms_shadow = ms_since(t);
  t = clock::now();

  /* ---- 2. Direct + sky irradiance, only when an input changed. ---- */
  bool any_open = false;
  for (size_t g = 1; g < st.openness.size(); g++) {
    any_open = any_open || st.openness[g] > 0.0f;
  }
  if (st.direct_dirty || vis_changed) {
    constexpr float vis_scale = 1.0f / float(PATCH_SAMPLES);
    const float d_tolerance = (st.inputs_dirty || !st.inc_valid) ? 0.0f :
                                                                   0.25f * fs.shoot_threshold * st.max_b;
    par(np, 256, [&](uint32_t i_begin, uint32_t i_end) {
    for (uint32_t i = i_begin; i < i_end; i++) {
      const float4 &c = d.patch_pos_area[i];
      const float4 &n = d.patch_normal[i];
      const float4 &sk = d.patch_sky[i];
      float acc[3];
      for (int ch = 0; ch < 3; ch++) {
        const float *s = st.sky[ch];
        float v = sk.x * s[0] + sk.y * s[1] + sk.z * s[2] + sk.w * s[3];
        /* Open-state sky rows: linear in openness, so doors add their own delta. */
        for (uint32_t r = st.alt_patch_begin[i]; r < st.alt_patch_begin[i + 1]; r++) {
          const float o = st.openness[d.alt_patch_group[r]];
          if (o > 0.0f) {
            const float4 &a = d.alt_patch_sky[r];
            v += o * ((a.x * s[0] + a.y * s[1] + a.z * s[2] + a.w * s[3]) -
                      (sk.x * s[0] + sk.y * s[1] + sk.z * s[2] + sk.w * s[3]));
          }
        }
        acc[ch] = std::max(0.0f, v);
      }
      const float4 old_s = st.S[i];
      st.S[i] = {acc[0], acc[1], acc[2], 0.0f};
      for (const LightSlot &slot : st.lights) {
        const uint8_t v = slot.vis[i];
        if (v == 0) {
          continue;
        }
        const Light &L = slot.light;
        float e;
        if (L.type == LightType::Sun) {
          e = std::max(0.0f, -(n.x * L.direction[0] + n.y * L.direction[1] + n.z * L.direction[2]));
        }
        else {
          const float lx = L.position[0] - c.x, ly = L.position[1] - c.y, lz = L.position[2] - c.z;
          const float d2 = lx * lx + ly * ly + lz * lz;
          const float inv_d = 1.0f / std::sqrt(d2);
          const float cos_r = std::max(0.0f, (lx * n.x + ly * n.y + lz * n.z) * inv_d);
          /* + r^2 keeps the inverse square finite inside a spherical light. */
          e = cos_r / (d2 + L.radius * L.radius);
          if (L.type == LightType::Spot) {
            const float cs = -(lx * L.direction[0] + ly * L.direction[1] + lz * L.direction[2]) * inv_d;
            const float x = std::clamp((cs - L.spot_cos_outer) /
                                           std::max(1e-6f, L.spot_cos_inner - L.spot_cos_outer),
                                       0.0f, 1.0f);
            e *= x * x * (3.0f - 2.0f * x);
          }
        }
        e *= float(v) * vis_scale;
        acc[0] += L.color[0] * e;
        acc[1] += L.color[1] * e;
        acc[2] += L.color[2] * e;
      }
      /* Incremental solve: a change below the tolerance is not passed on, and D keeps the
       * value last passed on, so the error never adds up beyond it. A light without a range
       * changes every patch it sees a little. */
      const float4 &old_d = st.D[i];
      const float change = std::max({std::fabs(old_d.x - acc[0]),
                                     std::fabs(old_d.y - acc[1]),
                                     std::fabs(old_d.z - acc[2]),
                                     std::fabs(old_s.x - st.S[i].x),
                                     std::fabs(old_s.y - st.S[i].y),
                                     std::fabs(old_s.z - st.S[i].z)});
      if (change > d_tolerance || any_open) {
        st.d_changed[i] = 1;
        st.D[i] = {acc[0], acc[1], acc[2], 0.0f};
      }
      else {
        st.S[i] = old_s;
      }
    }
    });
    st.direct_dirty = false;
    st.solver_awake = true;
    st.direct_changed = true;
  }

  stats.ms_direct = ms_since(t);
  t = clock::now();

  /* ---- 3a. One Jacobi sweep, while an occluder group is open. ----
   * Reads the exitance of the previous sweep, writes the next one to a second buffer: the
   * patches are independent and run in parallel, deterministically. (Gauss-Seidel converges
   * in about half the sweeps but is sequential.) The per-receiver scale is applied once after
   * the sum. */
  if (st.solver_awake && any_open) {
    st.inc_valid = false;
    stats.solver_ran = true;
    float max_delta = 0.0f, max_b = 0.0f;
    const uint32_t *off = d.link_offset.data();
    const uint32_t *link = d.link.data();
    const float *scale = d.patch_link_scale.data();
    const float *B = &st.B[0].x;
    par(np, 256, [&](uint32_t i_begin, uint32_t i_end) {
    float local_delta = 0.0f, local_b = 0.0f;
    for (uint32_t i = i_begin; i < i_end; i++) {
      alignas(16) float h[4];
      vstore(h, row_gather(link, off[i], off[i + 1], B));
      const float sc = scale[i];
      const float4 &D = st.D[i], &E = d.patch_emission[i], &rho = d.patch_albedo[i], &S = st.S[i];
      const float4 &b = st.B[i];
      float gr = sc * h[0], gg = sc * h[1], gb = sc * h[2];
      /* Open-state rows of the groups this patch sees: gather = base + o * (alt - base). */
      for (uint32_t r = st.alt_patch_begin[i]; r < st.alt_patch_begin[i + 1]; r++) {
        const float o = st.openness[d.alt_patch_group[r]];
        if (o <= 0.0f) {
          continue;
        }
        vf4 aa = vzero();
        for (uint32_t k = d.alt_patch_link_offset[r], ke = d.alt_patch_link_offset[r + 1]; k < ke; k++) {
          const uint32_t k0 = d.alt_link[k];
          aa = vmadd(vsplat(float(k0 & LINK_COUNT_MASK)), vload(B + size_t(k0 >> LINK_COUNT_BITS) * 4), aa);
        }
        alignas(16) float ha[4];
        vstore(ha, aa);
        const float sa = d.alt_patch_scale[r];
        gr += o * (sa * ha[0] - sc * h[0]);
        gg += o * (sa * ha[1] - sc * h[1]);
        gb += o * (sa * ha[2] - sc * h[2]);
      }
      const float nr = E.x + rho.x * (D.x + gr);
      const float ng = E.y + rho.y * (D.y + gg);
      const float nb = E.z + rho.z * (D.z + gb);
      uint16_t *g = &st.patch_gi[size_t(i) * 4];
      g[0] = float_to_half(S.x + gr);
      g[1] = float_to_half(S.y + gg);
      g[2] = float_to_half(S.z + gb);
      local_delta = std::max({local_delta, std::fabs(nr - b.x), std::fabs(ng - b.y), std::fabs(nb - b.z)});
      local_b = std::max({local_b, nr, ng, nb});
      st.B_next[i] = {nr, ng, nb, 0.0f};
    }
    std::lock_guard<std::mutex> lock(reduce_mutex);
    max_delta = std::max(max_delta, local_delta);
    max_b = std::max(max_b, local_b);
    });
    st.B.swap(st.B_next);
    stats.max_relative_delta = max_b > 0.0f ? max_delta / max_b : 0.0f;
    if (stats.max_relative_delta < fs.sleep_threshold) {
      st.solver_awake = false;
    }
    if (max_delta > 0.0f) {
      st.probes_pending = d.probe_count();
    }
  }
  /* ---- 3b. Incremental solve (see State::G). ---- */
  else if (st.solver_awake) {
    stats.solver_ran = true;
    const uint32_t *off = d.link_offset.data();
    const uint32_t *link = d.link.data();
    const float *scale = d.patch_link_scale.data();
    /* Patch i takes the gather g: its new exitance, the change of which is not passed on. */
    /* Per task: the brightest exitance it wrote and the patches it touched first. */
    struct Local {
      float max_b = 0.0f;
      std::vector<uint32_t> touched;
    };
    auto apply = [&](uint32_t i, const vf4 g_v, Local &r_local) {
      alignas(16) float g[4];
      vstore(g, g_v);
      const float4 &E = d.patch_emission[i], &rho = d.patch_albedo[i], &D = st.D[i], &S = st.S[i];
      float4 &b = st.B[i], &u = st.U[i];
      const float nr = E.x + rho.x * (D.x + g[0]);
      const float ng = E.y + rho.y * (D.y + g[1]);
      const float nb = E.z + rho.z * (D.z + g[2]);
      const float dr = nr - b.x, dg = ng - b.y, db = nb - b.z;
      b = {nr, ng, nb, 0.0f};
      u.x += dr;
      u.y += dg;
      u.z += db;
      st.G[i] = {g[0], g[1], g[2], 0.0f};
      uint16_t *h = &st.patch_gi[size_t(i) * 4];
      h[0] = float_to_half(S.x + g[0]);
      h[1] = float_to_half(S.y + g[1]);
      h[2] = float_to_half(S.z + g[2]);
      st.probe_acc[i] += std::max({std::fabs(dr), std::fabs(dg), std::fabs(db)});
      if (!st.touched[i]) {
        st.touched[i] = 1;
        r_local.touched.push_back(i);
      }
      r_local.max_b = std::max({r_local.max_b, nr, ng, nb});
    };
    auto reduce = [&](const Local &local) {
      std::lock_guard<std::mutex> lock(reduce_mutex);
      st.max_b = std::max(st.max_b, local.max_b);
      st.touched_list.insert(st.touched_list.end(), local.touched.begin(), local.touched.end());
    };

    if (!st.inc_valid) {
      /* After Jacobi sweeps: the exact gather of B, nothing left to pass on. */
      par(np, 1024, [&](uint32_t i_begin, uint32_t i_end) {
        std::fill(st.U.begin() + i_begin, st.U.begin() + i_end, float4{0, 0, 0, 0});
      });
      const float *B = &st.B[0].x;
      par(np, 256, [&](uint32_t i_begin, uint32_t i_end) {
        for (uint32_t i = i_begin; i < i_end; i++) {
          const vf4 g = vmadd(vsplat(scale[i]), row_gather(link, off[i], off[i + 1], B), vzero());
          vstore(&st.G[i].x, g);
        }
      });
      st.inc_valid = true;
      st.inputs_dirty = true;
    }
    if (st.inputs_dirty) {
      /* New E or rho: every patch takes its new target. */
      st.max_b = 0.0f;
      par(np, 1024, [&](uint32_t i_begin, uint32_t i_end) {
        Local local;
        for (uint32_t i = i_begin; i < i_end; i++) {
          st.d_changed[i] = 0;
          apply(i, vload(&st.G[i].x), local);
        }
        reduce(local);
      });
      st.inputs_dirty = false;
      st.direct_changed = false;
      st.shoot_rel = fs.shoot_threshold;
      st.select_all = true;
    }
    else if (st.direct_changed) {
      /* New light: the patches it reaches take their new target. */
      par(np, 1024, [&](uint32_t i_begin, uint32_t i_end) {
        Local local;
        for (uint32_t i = i_begin; i < i_end; i++) {
          if (st.d_changed[i]) {
            st.d_changed[i] = 0;
            apply(i, vload(&st.G[i].x), local);
          }
        }
        reduce(local);
      });
      st.direct_changed = false;
      st.shoot_rel = fs.shoot_threshold;
    }

    /* The patches whose unshot exitance is above the threshold pass it on. The candidates are
     * those whose U changed since the last selection; the others were below it then. */
    const bool select_all = st.select_all;
    st.select_all = false;
    for (const uint32_t i : st.touched_list) {
      st.touched[i] = 0;
    }
    const uint32_t n_cand = select_all ? np : uint32_t(st.touched_list.size());
    const float thr = st.shoot_rel * st.max_b;
    uint32_t n_active = 0;
    /* U_shot is all zero outside the last active set: clear that set only. */
    for (const uint32_t j : st.active_list) {
      st.U_shot[j] = {0, 0, 0, 0};
    }
    st.active_list.clear();
    par(n_cand, 1024, [&](uint32_t k_begin, uint32_t k_end) {
      uint32_t local = 0;
      std::vector<uint32_t> local_active;
      for (uint32_t k = k_begin; k < k_end; k++) {
        const uint32_t i = select_all ? k : st.touched_list[k];
        float4 &u = st.U[i];
        const float m = std::max({std::fabs(u.x), std::fabs(u.y), std::fabs(u.z)});
        if (m > thr && m > 0.0f) {
          st.U_shot[i] = {u.x, u.y, u.z, 1.0f};
          u = {0, 0, 0, 0};
          local_active.push_back(i);
        }
      }
      std::lock_guard<std::mutex> lock(reduce_mutex);
      st.active_list.insert(st.active_list.end(), local_active.begin(), local_active.end());
    });
    n_active = uint32_t(st.active_list.size());
    st.touched_list.clear();

    if (n_active == 0) {
      /* Settled at this threshold: refine, or sleep at the finest one. */
      if (st.shoot_rel <= fs.sleep_threshold) {
        st.solver_awake = false;
      }
      st.shoot_rel *= 0.25f;
      st.select_all = true;
    }
    else {
      /* The receivers of the active patches, unless they are so many that marking them costs
       * about as much as gathering every row. */
      const bool dense = uint64_t(n_active) * 8 > np;
      if (!dense) {
        st.recv_list.clear();
        par(n_active, 64, [&](uint32_t a_begin, uint32_t a_end) {
          std::vector<uint32_t> local;
          for (uint32_t a = a_begin; a < a_end; a++) {
            const uint32_t j = st.active_list[a];
            for (uint32_t k = st.tr_offset[j]; k < st.tr_offset[j + 1]; k++) {
              const uint32_t r = st.tr_recv[k];
              if (std::atomic_ref<uint8_t>(st.recv_mark[r]).exchange(1, std::memory_order_relaxed) == 0) {
                local.push_back(r);
              }
            }
          }
          std::lock_guard<std::mutex> lock(reduce_mutex);
          st.recv_list.insert(st.recv_list.end(), local.begin(), local.end());
        });
        for (const uint32_t r : st.recv_list) {
          st.recv_mark[r] = 0;
        }
      }
      const uint32_t n_recv = dense ? np : uint32_t(st.recv_list.size());
      const float *Us = &st.U_shot[0].x;
      par(n_recv, 256, [&](uint32_t k_begin, uint32_t k_end) {
        Local local;
        for (uint32_t k = k_begin; k < k_end; k++) {
          const uint32_t i = dense ? k : st.recv_list[k];
          alignas(16) float s[4];
          vstore(s, row_gather(link, off[i], off[i + 1], Us));
          if (s[3] == 0.0f) {
            continue; /* No active source in the row. */
          }
          const vf4 g = vmadd(vsplat(scale[i]), vload(s), vload(&st.G[i].x));
          apply(i, g, local);
        }
        reduce(local);
      });
      stats.patches_shot = n_active;
      stats.patches_received = n_recv;
    }

    /* Rolling exact re-gather of a slice of the patches: the float sums of the passes drift. */
    const uint32_t n_rs = std::min(np, std::max(64u, np / 256));
    const uint32_t rs0 = st.resync_cursor;
    st.resync_cursor = uint32_t((uint64_t(rs0) + n_rs) % np);
    st.G_resync.resize(n_rs);
    const float *B = &st.B[0].x;
    const float *Uf = &st.U[0].x;
    par(n_rs, 256, [&](uint32_t k_begin, uint32_t k_end) {
      for (uint32_t k = k_begin; k < k_end; k++) {
        uint32_t i = rs0 + k;
        i = (i >= np) ? i - np : i;
        const vf4 sb = row_gather(link, off[i], off[i + 1], B);
        const vf4 su = row_gather(link, off[i], off[i + 1], Uf);
        alignas(16) float s[4];
        vstore(s, sb);
        alignas(16) float su_f[4];
        vstore(su_f, su);
        for (int c = 0; c < 4; c++) {
          s[c] = scale[i] * (s[c] - su_f[c]);
        }
        std::memcpy(&st.G_resync[k], s, sizeof(s));
      }
    });
    par(n_rs, 256, [&](uint32_t k_begin, uint32_t k_end) {
      Local local;
      for (uint32_t k = k_begin; k < k_end; k++) {
        uint32_t i = rs0 + k;
        i = (i >= np) ? i - np : i;
        apply(i, vload(&st.G_resync[k].x), local);
      }
      reduce(local);
    });
    stats.max_relative_delta = st.shoot_rel;

    /* The probes that see a patch whose exitance changed enough since they last did. */
    const float probe_thr = fs.probe_threshold * st.max_b;
    par(np, 1024, [&](uint32_t i_begin, uint32_t i_end) {
      for (uint32_t i = i_begin; i < i_end; i++) {
        if (st.probe_acc[i] <= probe_thr) {
          continue;
        }
        st.probe_acc[i] = 0.0f;
        for (uint32_t k = st.pt_offset[i]; k < st.pt_offset[i + 1]; k++) {
          std::atomic_ref<uint8_t>(st.probe_mark[st.pt_probe[k]]).store(1, std::memory_order_relaxed);
        }
      }
    });
  }

  stats.ms_solve = ms_since(t);
  t = clock::now();

  /* ---- 4. Probe gather, one slice per frame. ----
   * Radiance SH per channel: c = sum_j w_j * B_j + T * sky. Written as pre-convolved
   * irradiance A0 = pi*Y0*c0, A1 = (2pi/3)*Y1*c1 so the shader does E = A0 + dot(A1, n). */
  bool atlas_changed = stats.solver_ran;
  const uint32_t nq = d.probe_count();
  st.dirty = AtlasDirty{};
  st.dirty.patches = stats.solver_ran;
  const uint32_t slab_texels = uint32_t(d.grid.atlas_bricks[0]) * d.grid.atlas_bricks[1] * BRICK_PROBES * BRICK_PROBES;
  uint32_t z_min = UINT32_MAX, z_max = 0;
  /* This step's probes: a slice of the cycle over all of them (load, sky, open groups, and a
   * slow background pass while the solver runs, for changes below the threshold), then the
   * dirty ones, at most a slice of them; the buried probes of the valid ones gathered. */
  st.probe_list.clear();
  st.buried_list.clear();
  if (nq > 0) {
    const uint32_t div = std::max(1u, fs.probe_update_divisor);
    const uint32_t cap = (nq + div - 1) / div;
    uint32_t slice = 0;
    if (st.probes_pending > 0) {
      slice = std::min(st.probes_pending, cap);
      st.probes_pending -= slice;
    }
    else if (stats.solver_ran) {
      slice = std::max(1u, cap / 8);
    }
    const uint32_t cursor = st.probe_cursor;
    st.probe_cursor = uint32_t((uint64_t(cursor) + slice) % nq);
    for (uint32_t k = 0; k < slice; k++) {
      uint32_t p = cursor + k;
      p = (p >= nq) ? p - nq : p;
      st.probe_mark[p] = 0;
      st.probe_list.push_back(p);
    }
    for (uint32_t k = 0, taken = 0; k < nq && taken < cap; k++) {
      uint32_t p = st.dirty_cursor + k;
      p = (p >= nq) ? p - nq : p;
      if (st.probe_mark[p] == 1) {
        st.probe_mark[p] = 0;
        st.probe_list.push_back(p);
        taken++;
        if (taken == cap) {
          st.dirty_cursor = p + 1 >= nq ? 0 : p + 1;
        }
      }
    }
    const uint32_t nvalid_q = d.scalars.valid_probe_count;
    for (const uint32_t p : st.probe_list) {
      if (p >= nvalid_q) {
        if (st.probe_mark[p] != 2) {
          st.probe_mark[p] = 2;
          st.buried_list.push_back(p);
        }
        continue;
      }
      for (uint32_t k = st.bd_offset[p]; k < st.bd_offset[p + 1]; k++) {
        const uint32_t b = st.bd_probe[k];
        if (st.probe_mark[b] != 2) {
          st.probe_mark[b] = 2;
          st.buried_list.push_back(b);
        }
      }
    }
    for (const uint32_t b : st.buried_list) {
      st.probe_mark[b] = 0;
    }
  }
  if (!st.probe_list.empty() || !st.buried_list.empty()) {
    stats.probes_gathered = uint32_t(st.probe_list.size() + st.buried_list.size());
    atlas_changed = true;
    const float k0 = PI * SH_Y0, k1 = (2.0f * PI / 3.0f) * SH_Y1;
    const float wy0 = d.scalars.probe_ray_weight * SH_Y0;
    const float wy1 = d.scalars.probe_ray_weight * SH_Y1 * (1.0f / 127.0f);
    const uint32_t nvalid = d.scalars.valid_probe_count;
    const float *B = &st.B[0].x;
    /* One probe: its irradiance, copied to every texel it owns (each texel has one owner). */
    auto gather = [&](uint32_t p, uint32_t &r_z_min, uint32_t &r_z_max, bool &r_coarse) {
      alignas(16) float c[3][4];
      if (p >= nvalid) {
        /* Buried probe: average of the valid neighbors' current values. Buried probes sit
         * after all valid ones in the cycle, so the inputs are fresh. */
        const uint32_t b = p - nvalid;
        const uint32_t nb0 = d.buried_nb_offset[b], nb1 = d.buried_nb_offset[b + 1];
        std::memset(c, 0, sizeof(c));
        const float inv = nb1 > nb0 ? 1.0f / float(nb1 - nb0) : 0.0f;
        for (uint32_t k = nb0; k < nb1; k++) {
          const float *a = &st.probe_A[size_t(d.buried_nb[k]) * 12];
          for (int j = 0; j < 12; j++) {
            (&c[0][0])[j] += a[j] * inv;
          }
        }
      }
      else {
        /* c += sign * sum_j w_j B_j over a link list. */
        auto accum_links = [&](const ProbeLink *links, uint32_t n_links, float sign, float out[3][4]) {
          vf4 cr = vload(out[0]), cg = vload(out[1]), cb = vload(out[2]);
          for (uint32_t l = 0; l < n_links; l++) {
            const ProbeLink &pl = links[l];
            const float n = sign * float(pl.count);
            alignas(16) const float wv[4] = {n * wy0, n * wy1 * pl.dir[0], n * wy1 * pl.dir[1], n * wy1 * pl.dir[2]};
            const vf4 w = vload(wv);
            const float *bj = B + size_t(pl.src) * 4;
            cr = vmadd(w, vsplat(bj[0]), cr);
            cg = vmadd(w, vsplat(bj[1]), cg);
            cb = vmadd(w, vsplat(bj[2]), cb);
          }
          vstore(out[0], cr);
          vstore(out[1], cg);
          vstore(out[2], cb);
        };
        /* c += T * sky. */
        auto accum_sky = [&](const float *T, float out[3][4]) {
          const float Tm[4][4] = {{T[0], T[1], T[2], T[3]},
                                  {T[1], T[4], T[5], T[6]},
                                  {T[2], T[5], T[7], T[8]},
                                  {T[3], T[6], T[8], T[9]}};
          for (int ch = 0; ch < 3; ch++) {
            for (int k = 0; k < 4; k++) {
              out[ch][k] += Tm[k][0] * st.sky[ch][0] + Tm[k][1] * st.sky[ch][1] + Tm[k][2] * st.sky[ch][2] +
                            Tm[k][3] * st.sky[ch][3];
            }
          }
        };
        std::memset(c, 0, sizeof(c));
        const uint32_t l0 = d.probe_link_offset[p];
        accum_links(d.probe_link.data() + l0, d.probe_link_offset[p + 1] - l0, 1.0f, c);
        accum_sky(&d.probe_sky[size_t(p) * 10], c);
        for (uint32_t r = st.alt_probe_begin[p]; r < st.alt_probe_begin[p + 1]; r++) {
          const float o = st.openness[d.alt_probe_group[r]];
          if (o <= 0.0f) {
            continue;
          }
          /* c += o * (added - removed + sky delta). */
          const ProbeLink *al = d.alt_probe_link.data();
          const uint32_t r0 = d.alt_probe_link_offset[2 * r], r1 = d.alt_probe_link_offset[2 * r + 1],
                         r2 = d.alt_probe_link_offset[2 * r + 2];
          alignas(16) float ca[3][4] = {};
          accum_links(al + r0, r1 - r0, -1.0f, ca);
          accum_links(al + r1, r2 - r1, 1.0f, ca);
          accum_sky(&d.alt_probe_sky[size_t(r) * 10], ca);
          for (int j = 0; j < 12; j++) {
            (&c[0][0])[j] += o * (&ca[0][0])[j];
          }
        }
        for (int ch = 0; ch < 3; ch++) {
          c[ch][0] *= k0;
          c[ch][1] *= k1;
          c[ch][2] *= k1;
          c[ch][3] *= k1;
        }
      }
      std::memcpy(&st.probe_A[size_t(p) * 12], c, sizeof(c));
      uint16_t h[3][4];
      for (int ch = 0; ch < 3; ch++) {
        for (int j = 0; j < 4; j++) {
          h[ch][j] = float_to_half(c[ch][j]);
        }
      }
      for (uint32_t t = d.probe_texel_offset[p], e = d.probe_texel_offset[p + 1]; t < e; t++) {
        const uint32_t tx = d.probe_texel[t];
        if (tx & TEXEL_COARSE_BIT) {
          const size_t o = size_t(tx & ~TEXEL_COARSE_BIT) * 4;
          for (int ch = 0; ch < 3; ch++) {
            std::memcpy(&st.coarse[ch][o], h[ch], sizeof(h[ch]));
          }
          r_coarse = true;
        }
        else {
          const size_t o = size_t(tx) * 4;
          for (int ch = 0; ch < 3; ch++) {
            std::memcpy(&st.atlas[ch][o], h[ch], sizeof(h[ch]));
          }
          const uint32_t z = tx / slab_texels;
          r_z_min = std::min(r_z_min, z);
          r_z_max = std::max(r_z_max, z);
        }
      }
    };
    /* The valid probes, then the buried ones: these average valid neighbors, which must not
     * be written at the same time. */
    for (int phase = 0; phase < 2; phase++) {
      const std::vector<uint32_t> &list = phase == 0 ? st.probe_list : st.buried_list;
      par(uint32_t(list.size()), 128, [&](uint32_t k_begin, uint32_t k_end) {
        uint32_t local_min = UINT32_MAX, local_max = 0;
        bool local_coarse = false;
        for (uint32_t k = k_begin; k < k_end; k++) {
          const uint32_t p = list[k];
          if (p < nvalid) {
            gather(p, local_min, local_max, local_coarse);
          }
          else if (phase == 1) {
            gather(p, local_min, local_max, local_coarse);
          }
        }
        std::lock_guard<std::mutex> lock(reduce_mutex);
        z_min = std::min(z_min, local_min);
        z_max = std::max(z_max, local_max);
        st.dirty.coarse = st.dirty.coarse || local_coarse;
      });
    }
  }
  if (z_min <= z_max) {
    st.dirty.z_begin = int32_t(z_min);
    st.dirty.z_end = int32_t(z_max + 1);
  }

  stats.ms_probes = ms_since(t);
  if (r_stats) {
    *r_stats = stats;
  }
  return atlas_changed;
}

const ProbeGridInfo &RadiositySystem::grid() const
{
  return state_->d.grid;
}

const uint32_t *RadiositySystem::brick_indirection() const
{
  return state_->d.brick_indirection.data();
}

const uint16_t *RadiositySystem::atlas(int channel) const
{
  return state_->atlas[channel].data();
}

const uint16_t *RadiositySystem::coarse(int channel) const
{
  return state_->coarse[channel].data();
}

const PatchLookupInfo &RadiositySystem::patch_lookup() const
{
  return state_->lookup;
}

const uint32_t *RadiositySystem::patch_hash() const
{
  return state_->patch_hash.data();
}

const uint16_t *RadiositySystem::patch_gi() const
{
  return state_->patch_gi.data();
}

const AtlasDirty &RadiositySystem::dirty() const
{
  return state_->dirty;
}

uint32_t RadiositySystem::patch_count() const
{
  return state_ ? state_->d.patch_count() : 0;
}

float *RadiositySystem::patch_albedo()
{
  return &state_->d.patch_albedo[0].x;
}

float *RadiositySystem::patch_emission()
{
  return &state_->d.patch_emission[0].x;
}

const float *RadiositySystem::patch_radiosity() const
{
  return &state_->B[0].x;
}

/** \} */

}  // namespace blender::eevee_game::gi
