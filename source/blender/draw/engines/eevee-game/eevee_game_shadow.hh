/* SPDX-FileCopyrightText: 2023 Blender Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_game_shadow_bvh.hh"
#include "eevee_game_defines.hh"
#include "GPU_texture.hh"
#include "GPU_framebuffer.hh"
#include "draw_handle.hh"   /* ResourceHandleRange */
#include "DRW_render.hh"    /* Object */
#include "../eevee/eevee_defines.hh" /* Resource slots of the forward interface */

#include "BLI_map.hh"

#include <memory>
#include <vector>

struct SceneEEVEE;

namespace blender::eevee_game {

struct LightEntry;

/* -----------------------------------------------------------------------
 * Atlas layout
 *
 * STATIC atlas — 4096x4096, tiles 1024x1024.
 *   Top row  : 4 CSM cascade tiles (one directional light).
 *   Rows 1-3 : 4 columns × 3 rows = 12 punctual slots.
 *   Re-rendered only when geometry or a light changes (dirty flag).
 *   Most frames: zero draw calls here.
 *
 * DYNAMIC atlas — square, tiles 512x512. Re-rendered every frame.
 *   Size chosen at init() via DynamicShadowSlots:
 *
 *     OFF →  0 slots  → no VRAM allocated
 *     S4  →  4 slots  → 1024×1024  (~1 MB D32F)
 *     S16 → 16 slots  → 2048×2048  (~4 MB D32F)   ← default
 *     S64 → 64 slots  → 4096×4096  (~16 MB D32F)
 *
 *   N must be a perfect square: tiles_per_side = sqrt(N) must be integer
 *   so the atlas is square and UV coordinate math in the shader stays
 *   symmetric and branchless. (4→2, 16→4, 64→8.)
 * ----------------------------------------------------------------------- */

#define STATIC_ATLAS_RES      4096
#define STATIC_TILE_SIZE      1024
#define STATIC_PUNCTUAL_SLOTS 12   /* 4 cols × 3 rows below the CSM row */

#define DYNAMIC_TILE_SIZE     512

/* Selector for the dynamic atlas size. Exposed to game settings UI. */
enum class DynamicShadowSlots : uint32_t {
  OFF = 0,
  S4  = 4,
  S16 = 16,
  S64 = 64,
};

/* Set in LightEntry::flags for lights that should use the dynamic atlas.
 * Lights without this flag fall back to the static atlas. */
#define LIGHT_FLAG_SHADOW_DYNAMIC (1u << 0)

/* -----------------------------------------------------------------------
 * ShadowData — GPU-visible parameters (push constants / UBO payload)
 * ----------------------------------------------------------------------- */

struct ShadowData {
  float    global_lod_bias       = 0.0f;
  uint32_t shadow_ray_count      = 1;
  uint32_t shadow_ray_step_count = 6;
  bool     use_pcf               = true;
  bool     use_pcss              = false;
  float    pcf_offset_scale      = 1.0f;
  float    light_source_radius   = 0.01f; /* World-space radius for PCSS penumbra */

  /* Cascade matrices written by update_cascades(), uploaded as push constants */
  float4x4 cascade_viewproj[MAX_SHADOW_CASCADES] = {};
  float4   cascade_splits                         = float4(0.0f);
};

/* -----------------------------------------------------------------------
 * Per-slot CPU descriptors
 * ----------------------------------------------------------------------- */

/* One CSM cascade in the static atlas */
struct ShadowCascade {
  /* Kept separate: draw::View wants view and window matrices apart. */
  float4x4 view;
  float4x4 proj;
  float4x4 view_proj;
  float    split_depth;
};

/* One punctual light slot (static or dynamic atlas). A spot light renders one
 * face over the whole tile, a point light six 90 degree faces packed 3x2 in
 * the tile. */
struct ShadowPunctual {
  float4x4 face_view[6];
  float4x4 proj;
  float3   position;
  float    radius;        /* Influence radius: caster search and far plane */
  float    bias;          /* Receiver offset toward the light, world units */
  uint64_t uid;
  int      light_index;   /* Entry in LightModule::entries_ */
  int      face_count;    /* 1 spot, 6 point and area */
  uint32_t face_mask;     /* Faces to render: an area light skips those behind it */
  uint32_t atlas_index;   /* Flat tile index within its own atlas */
  bool     active;
  bool     is_dynamic;    /* True → lives in the dynamic atlas */
  bool     needs_update;  /* True → must re-render this frame (static path only) */
  uint32_t update_mask;   /* Faces to re-render this frame (static path only) */
  uint32_t overlay_mask;  /* Faces the casters that move touch this frame (static path only) */
};

/* -----------------------------------------------------------------------
 * ShadowModule
 * ----------------------------------------------------------------------- */

/* Shadow filter settings of the scene, shared by the sun mask and the lighting pass.
 * Half width of the fixed PCF kernel in taps (1 = 3x3 ... 4 = 9x9). */
int shadow_pcf_kernel(const SceneEEVEE &eevee);
/* Blocker search and filter taps of the soft shadows of a light of this quality
 * (eLightGameShadowQuality), the sun (false) or a local light. */
void shadow_soft_taps(int quality, bool local, int &r_blocker, int &r_filter);
/* Rays per penumbra pixel of the sun's ray traced filter. */
int shadow_rt_rays_sun(int quality);

class ShadowModule {
 public:
  /* Warp of the EVSM moments, e^(c d) with d in [0, 1]: 40 keeps e^(2 c) within float range. */
  static constexpr float evsm_exponent = 40.0f;

  ShadowModule(class GameInstance &inst, ShadowData &data);
  ~ShadowModule() = default;

  /* Allocates both atlases. Must be called once before the first frame.
   * dynamic_slots controls dynamic atlas VRAM; static atlas is always 4096. */
  void init(DynamicShadowSlots dynamic_slots = DynamicShadowSlots::S16);

  void begin_sync();
  void end_sync();

  /* Register an object as a shadow caster.
   * Called once per mesh from SyncModule::sync_mesh(), before its draws. uid is the stable
   * ObjectKey hash. Each instance of a range of duplis is a caster of its own, with its own
   * matrix and motion state. Feeds the cascade near plane and the caster signatures
   * that decide which static tiles are re-rendered.
   * Returns true when the object (or any instance of the range) moves or just stopped: its
   * shadow is drawn over the cached maps each frame instead of being kept in them. */
  bool sync_object(const ObjectRef &ob_ref, uint64_t uid);

  /* Render both shadow atlases, then dispatch the PCF compute pass that
   * writes shadow_mask_tx for the deferred lighting pass. */
  void set_view(View &view, int2 extent);

  const ShadowData &get_data()         const { return data_; }
  gpu::Texture     *get_static_atlas()       { return static_atlas_tx_; }
  /* May be null when dynamic_slots_ == OFF. */
  gpu::Texture     *get_dynamic_atlas()      { return dynamic_atlas_tx_; }

  /* Returns the configured slot count (0 when OFF). Used by instance.cc
   * for shadow_index encoding during end_sync(). */
  int dynamic_slot_count() const { return int(uint32_t(dynamic_slots_)); }

  /* Bind the shadow face buffer and both atlases (punctual shadow lookup). */
  void bind_resources(PassSimple &ps);
  /* The atlases read without the compare (shadow_*_atlas_depth): the soft shadows of the local
   * lights. */
  void bind_depth_resources(PassSimple &ps);
  /* The BVH of the ray traced soft shadows of the local lights (eevee_game_local_shadow_comp). */
  void bind_bvh_resources(PassSimple &ps);
  /* The faces of the shadowed lights, for passes that only need them. */
  StorageArrayBuffer<GameShadowTileData, MAX_SHADOW_TILES> &tile_buf()
  {
    return tile_buf_;
  }
  /* Instances of the ray traced shadows' BVH, 0 when there is none (valid after end_sync). */
  int bvh_instance_count() const
  {
    return bvh_.instance_count();
  }
  /* Same, by the slots of `eevee_game_light_data`: for passes whose shaders
   * are only known per sub-pass (forward materials). */
  template<typename PassT> void bind_resources_by_slot(PassT &pass)
  {
    pass.bind_ssbo(LIGHT_TILE_BUF_SLOT, &tile_buf_);
    pass.bind_texture(SHADOW_TILEMAPS_TEX_SLOT, static_atlas_tx_);
    pass.bind_texture(SHADOW_ATLAS_TEX_SLOT,
                      dynamic_atlas_tx_.is_valid() ? (gpu::Texture *)dynamic_atlas_tx_ :
                                                     (gpu::Texture *)static_atlas_tx_);
  }

 private:
  void update_cascades(class GameCamera &camera, struct LightEntry &light);
  /* The light's filter settings into its tiles [first, tile_count_). */
  void tiles_filter_write(int first, const struct LightEntry &light);
  void allocate_static_atlas();
  void allocate_dynamic_atlas();

  /* Re-render the CSM cascades and the static punctual slots. */
  void render_static_atlas();

  /* Re-render all dynamic slots (runs every frame). */
  void render_dynamic_atlas();

  /* The casters a tile is drawn with: the ones that stay where they are (the cached maps), the
   * ones that move (drawn over them), or both (the maps redrawn every frame). */
  enum class CasterSet { Static, Dynamic, All };
  /* Draw the shadow casters into one atlas tile from one light's viewpoint. */
  void render_tile(Framebuffer &fb, View &view, int2 tile_origin, int tile_size, CasterSet set);
  /* Render the `faces` of a punctual slot into its tile. */
  void render_punctual(Framebuffer &fb,
                       std::vector<std::unique_ptr<View>> &views,
                       const ShadowPunctual &slot,
                       int2 tile_origin,
                       int tile_size,
                       uint32_t faces,
                       CasterSet set);
  /* Build the faces of a slot and write them to tile_buf_. */
  void punctual_faces_build(ShadowPunctual &slot, const LightEntry &light, int tile_size);
  void punctual_tiles_write(const ShadowPunctual &slot,
                            int2 tile_origin,
                            int tile_size,
                            int atlas_res,
                            int atlas);
  /* Order independent hash of the casters that stay where they are touching a face. */
  uint64_t caster_signature(const ShadowPunctual &slot, int face) const;
  /* The faces of a slot the casters that move touch. */
  uint32_t dynamic_face_mask(const ShadowPunctual &slot) const;

  /* Dispatch the PCF 3x3 compute shader.
   * Reads G-Buffer depth + normals, writes shadow_mask_tx. */
  void dispatch_pcf(int2 extent);
  /** GPU refit of the deforming meshes' BVHs, when they moved. */
  void refit_bvh();

  GameInstance       *inst_;
  ShadowData         &data_;
  DynamicShadowSlots  dynamic_slots_ = DynamicShadowSlots::S16;

  /* Static atlas: what the shaders read. The cache below, and over it the shadow of the casters
   * that move, redrawn every frame they do. */
  Texture static_atlas_tx_ = {"shadow_static_atlas"};
  Framebuffer static_fb_ = {"shadow_static_fb"};
  /* The casters that stay where they are only, persistent, re-rendered on dirty only. */
  Texture static_cache_tx_ = {"shadow_static_cache"};
  Framebuffer cache_fb_ = {"shadow_cache_fb"};
  /* The atlas holds casters that move: it is copied from the cache before the next frame's. */
  bool overlay_prev_ = false;
  bool cascade_overlay_prev_ = false;

  /* Dynamic atlas: re-rendered every frame; null when OFF */
  Texture dynamic_atlas_tx_ = {"shadow_dynamic_atlas"};
  Framebuffer dynamic_fb_ = {"shadow_dynamic_fb"};

  /* One persistent draw::View per atlas tile. A View owns GPU buffers
   * (matrices, culling data, visibility bits), so building one per tile per
   * frame would allocate and free dozens of buffers every frame. Created
   * once in init(); only sync() is called per frame. */
  std::vector<std::unique_ptr<View>> cascade_views_;
  std::vector<std::unique_ptr<View>> static_views_;
  std::vector<std::unique_ptr<View>> dynamic_views_;

  /* PCF 3x3 compute pass → shadow_mask_tx */
  PassSimple pcf_ps_{"Shadow.PCF"};
  /* EVSM moments of the sun cascades (the bottom row of the static atlas), with mips: the
   * variance soft filter. Built when the cascades are redrawn and the filter uses them. */
  Texture cascade_moments_tx_ = {"shadow_cascade_moments"};
  PassSimple moments_ps_{"Shadow.Moments"};
  bool moments_dirty_ = true;
  void build_moments();

  /* EVSM moments of the local lights' faces, half the resolution of their atlas, with mips:
   * the variance soft filter of the local lights. The static ones are rebuilt when a static
   * face is redrawn, the dynamic ones every frame. Bound by reference through the *_bind_
   * pointers, a 1x1 placeholder until built. */
  Texture static_moments_tx_ = {"shadow_static_moments"};
  Texture dynamic_moments_tx_ = {"shadow_dynamic_moments"};
  Texture moments_dummy_tx_ = {"shadow_moments_dummy"};
  gpu::Texture *static_moments_bind_ = nullptr;
  gpu::Texture *dynamic_moments_bind_ = nullptr;
  PassSimple local_moments_ps_{"Shadow.LocalMoments"};
  bool static_local_moments_dirty_ = true;
  /* Static meshes on the GPU: the ray traced soft shadow filter of the sun. */
  ShadowBVH bvh_;
  PassSimple bvh_refit_ps_{"Shadow.BVHRefit"};
  /* The size option the static moments were built at. */
  int static_moments_size_ = -1;
  void build_local_moments(
      Texture &moments_tx, gpu::Texture *atlas, int atlas_res, int atlas_id, char size_option);

  /* PCSS output before the denoise: shadow factor (R) and view depth (G). */
  Texture shadow_raw_tx_ = {"shadow_raw_tx"};

  /* CSM cascades — always live in the static atlas */
  std::vector<ShadowCascade> cascades_;

  /* Punctual light slots — routed by LIGHT_FLAG_SHADOW_DYNAMIC */
  std::vector<ShadowPunctual> static_punctual_;   /* max STATIC_PUNCTUAL_SLOTS */
  std::vector<ShadowPunctual> dynamic_punctual_;  /* max dynamic_slots_ count  */

  /* World AABB of the shadow casters synced this frame (empty: min > max). */
  float3 caster_min_ = float3(FLT_MAX);
  float3 caster_max_ = float3(-FLT_MAX);

  /* Casters of this frame: world box and a key that changes when the object
   * moves, deforms or is a different object. */
  struct CasterRecord {
    float3   center;
    float3   half_size;
    uint64_t key;
    bool     dynamic;
  };
  std::vector<CasterRecord> casters_;
  /* Sum of the keys of the casters that stay where they are. */
  uint64_t casters_signature_ = 0;
  int dynamic_caster_count_ = 0;

  /* What the casters did in the last frames: one that moved is drawn over the cached maps until
   * it has been still for a while. */
  struct CasterState {
    uint64_t key;
    uint32_t still;  /* Frames without changes, up to `caster_still_frames` */
    uint32_t seen;   /* Frame it was last synced */
  };
  static constexpr uint32_t caster_still_frames = 30;
  Map<uint64_t, CasterState> caster_state_;
  uint32_t sync_serial_ = 0;
  /* The sun cascades are drawn over by casters that move. */
  bool cascades_overlay_ = false;

  /* What each static tile holds, to skip the tiles that would be redrawn
   * identical: same light, same matrices, same casters. */
  struct StaticTileCache {
    uint64_t light_uid;
    float4x4 face_view0;
    float4x4 proj;
    /* Per face: the sum of the keys of the casters its frustum holds. */
    uint64_t face_signature[6];
    uint32_t face_mask;
    bool     valid;
    bool     used;        /* Claimed by a light this frame */
  };
  StaticTileCache static_cache_[STATIC_PUNCTUAL_SLOTS] = {};

  struct CascadeCache {
    float4x4 view_proj[MAX_SHADOW_CASCADES];
    int      count;
    uint64_t signature;
    bool     valid;
  };
  CascadeCache cascade_cache_ = {};
  /* Tangent of the angular radius of the shadowed sun (soft shadow penumbra). */
  float sun_tan_radius_ = 0.0f;
  /* Filter settings of the shadowed sun (LightEntry), for the sun mask pass. */
  int sun_filter_ = SHADOW_FILTER_HARD;
  int sun_quality_ = 1;
  float sun_softness_ = 1.0f;
  /* A shadowed local light has the variance filter: the moments of the atlases are built. */
  bool local_variance_ = false;
  bool cascades_need_update_ = true;

  /* Faces of every shadowed punctual light, indexed by GameLightData::shadow_index. */
  StorageArrayBuffer<GameShadowTileData, MAX_SHADOW_TILES> tile_buf_ = {"shadow_tile_buf"};
  int tile_count_ = 0;
};

} // namespace blender::eevee_game
