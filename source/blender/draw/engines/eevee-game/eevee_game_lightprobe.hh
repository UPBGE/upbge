/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Light probes.
 *
 * Volume probes: the irradiance grids baked by EEVEE (Bake Light Caches) and stored on the
 * light probe objects. They are loaded into EEVEE's irradiance atlas with EEVEE's own load
 * shader, so the data, the composition of nested grids, the dilation of the invalid samples
 * and the sampling biases are EEVEE's. The atlas also holds the world: one brick written from
 * the spherical harmonics of the world lighting (WorldModule), sampled outside of every grid.
 *
 * Nothing is done per frame for a static scene: the grids are uploaded when they appear, when
 * one changes and when the world lighting changes (the padding of the grids holds it).
 *
 * Sphere probes: cube maps captured in the game, with the game's own deferred lighting, from
 * the probe object position, GGX pre-filtered like the world lighting, and blended into the
 * reflections of the points inside their influence volume. They are captured when they appear,
 * when one changes and when the world lighting changes, one per frame.
 *
 * Planar probes: mirrors. Every frame each one renders the scene seen by the camera mirrored by
 * its plane (opaque prepass, G-Buffer and the lighting of the sphere probe captures), clipped by
 * the plane, into a layer of a radiance array the size of the frame. The deferred lighting traces
 * the smooth reflections in it, as EEVEE's planar ray tracing.
 */

#include "BLI_map.hh"
#include "BLI_vector.hh"

#include "DRW_gpu_wrapper.hh"
#include "draw_handle.hh"
#include "draw_pass.hh"

#include "eevee_game_defines.hh"
#include "eevee_game_shader_shared.hh"

#include "../eevee/eevee_defines.hh"
#include "../eevee/eevee_lightprobe_shared.hh"

namespace blender {
struct LightProbeObjectCache;
struct Object;
}  // namespace blender

namespace blender::eevee_game {

using namespace draw;

class GameInstance;
struct ObjectHandle;

/* Storage slot of the brick descriptors in the surface shaders: EEVEE's
 * IRRADIANCE_BRICK_BUF_SLOT holds the world spherical harmonics here, and EEVEE only uses this
 * one during the surfel capture of a bake. */
#define GAME_VOLUME_PROBE_BRICK_BUF_SLOT 5
/* Uniform slot of the planar probe data in the deferred lighting and the forward surfaces, above
 * every other uniform slot of theirs. */
#define GAME_PLANAR_PROBE_BUF_SLOT 12

class VolumeProbeModule {
 public:
  VolumeProbeModule(GameInstance &inst) : inst_(inst) {}

  void begin_sync();
  /* A light probe object of type Volume. */
  void sync_object(const Object *ob, ObjectHandle &handle);
  /* Forgets the grids not synced this frame. */
  void end_sync();

  /**
   * Allocates the atlas and loads what changed into it. After the world lighting of the frame
   * was rendered (the world brick is made from it), before anything samples the grids.
   */
  void update();

  /* Grids loaded in the atlas. Zero: the surfaces read the world lighting directly. */
  int grid_count() const
  {
    return loaded_count_;
  }

  template<typename PassT> void bind_resources(PassT &pass)
  {
    pass.bind_ubo(IRRADIANCE_GRID_BUF_SLOT, &grids_infos_buf_);
    pass.bind_ssbo(GAME_VOLUME_PROBE_BRICK_BUF_SLOT, &bricks_infos_buf_);
    pass.bind_texture(VOLUME_PROBE_TEX_SLOT, &atlas_ref_);
  }

 private:
  struct Grid : public eevee::VolumeProbeData {
    bool used = false;
    bool initialized = false;
    /* The atlas content is out of date. */
    bool do_update = true;
    float4x4 object_to_world = float4x4::identity();
    /* Owned by the object, valid while it is synced. */
    const LightProbeObjectCache *cache = nullptr;
    /* Atlas bricks holding the grid, empty while it is not loaded. */
    Vector<IrradianceBrickPacked> bricks;
    /* Index in grids_infos_buf_. */
    int grid_index = 0;
    float validity_threshold = 0.0f;
    float dilation_threshold = 0.0f;
    float dilation_radius = 0.0f;
    float intensity = 1.0f;
  };

  /* (Re)creates the atlas at the scene pool size. True when it was (re)created. */
  bool atlas_ensure();
  Vector<IrradianceBrickPacked> bricks_alloc(int brick_len);
  void bricks_free(Vector<IrradianceBrickPacked> &bricks);

  GameInstance &inst_;

  Map<ObjectKey, Grid> grids_;

  /* 4x4x4 bricks of L1 spherical harmonics (4 layers) and the validity bits of their cells. */
  Texture atlas_tx_ = {"VolumeProbe.Atlas"};
  /* Bound while there is no atlas: no grid with baked data in the scene. */
  Texture dummy_atlas_tx_ = {"VolumeProbe.DummyAtlas"};
  gpu::Texture *atlas_ref_ = nullptr;

  StorageVectorBuffer<IrradianceBrickPacked, 16> bricks_infos_buf_ = {"VolumeProbe.Bricks"};
  UniformArrayBuffer<eevee::VolumeProbeData, IRRADIANCE_GRID_MAX> grids_infos_buf_ = {
      "VolumeProbe.Grids"};

  /* Free atlas bricks. The first brick of the atlas is the world's. */
  Vector<IrradianceBrickPacked> brick_pool_;
  IrradianceBrickPacked world_brick_ = 0;

  PassSimple world_ps_ = {"VolumeProbe.World"};
  PassSimple load_ps_ = {"VolumeProbe.Load"};

  /* Scene pool size (MB) the atlas was made for. */
  int pool_size_ = 0;
  /* WorldModule::lighting_version() the world brick was written from. */
  uint64_t world_version_ = uint64_t(-1);
  /* A grid appeared, disappeared or changed: every grid is composited again. */
  bool any_update_ = false;
  int loaded_count_ = 0;
};

class SphereProbeModule {
 public:
  SphereProbeModule(GameInstance &inst) : inst_(inst) {}

  void begin_sync();
  /* A light probe object of type Sphere. */
  void sync_object(const Object *ob, ObjectHandle &handle);
  /**
   * Gives the probes their layer and (re)allocates the radiance array. Before
   * WorldModule::sync(): the world lighting is layer 0 of the array.
   */
  void end_sync();

  /**
   * Captures the next probe waiting for it, if the frame can. After the world lighting and the
   * grids of the frame (the capture is lit with them), before the frame's own prepass (it draws
   * in the frame's buffers).
   */
  void update();

  /* A probe still waits for its capture. */
  bool capture_pending() const
  {
    return capture_pending_;
  }

  /* Pre-filtered radiance, one cube map per layer, the world's in layer 0. */
  Texture &radiance_tx()
  {
    return radiance_tx_;
  }

  /* The radiance array, read by everything that reads the world lighting. */
  template<typename PassT> void bind_radiance(PassT &pass)
  {
    const GPUSamplerState filter = {GPU_SAMPLER_FILTERING_MIPMAP | GPU_SAMPLER_FILTERING_LINEAR};
    pass.bind_texture(SPHERE_PROBE_TEX_SLOT, &radiance_tx_, filter);
  }
  /* `eevee_game_sphere_probe_data`. */
  template<typename PassT> void bind_resources(PassT &pass)
  {
    pass.bind_ubo(PLANAR_PROBE_BUF_SLOT, &probes_buf_);
    pass.bind_ssbo(LIGHT_CULL_BUF_SLOT, &sh_buf_);
  }

  /* Captured probes in probes_buf_. */
  int probe_count() const
  {
    return captured_count_;
  }

 private:
  struct Probe {
    bool used = false;
    bool initialized = false;
    /* The layer holds nothing yet, or something out of date. */
    bool do_capture = true;
    /* The layer holds a capture (maybe out of date): it can be shaded with. */
    bool captured = false;
    int layer = 0;
    float4x4 object_to_world = float4x4::identity();
    float influence_distance = 1.0f;
    float falloff = 0.1f;
    float parallax_distance = 1.0f;
    int influence_shape = 0;
    int parallax_shape = 0;
    float clip_start = 0.1f;
    float clip_end = 40.0f;
  };

  void capture(Probe &probe);

  GameInstance &inst_;

  Map<ObjectKey, Probe> probes_;

  /* Cube map array, layer 0 the world, layer n probe n. */
  Texture radiance_tx_ = {"SphereProbe.Radiance"};
  /* Radiance of the capture being made, with its full mip chain: the filtering source. */
  Texture capture_tx_ = {"SphereProbe.Capture"};
  Framebuffer capture_fb_ = {"SphereProbe.Capture"};
  View capture_view_ = {"SphereProbe.Capture"};

  UniformArrayBuffer<GameSphereProbeData, GAME_SPHERE_PROBE_MAX> probes_buf_ = {
      "SphereProbe.Data"};
  /* Harmonics of each layer's capture, 4 float4 per layer (the world module writes its own). */
  StorageArrayBuffer<float4, 4 * (GAME_SPHERE_PROBE_MAX + 1)> sh_buf_ = {"SphereProbe.SH"};

  PassSimple light_ps_ = {"SphereProbe.Light"};
  PassSimple sh_ps_ = {"SphereProbe.SH"};
  PassSimple prefilter_ps_ = {"SphereProbe.Prefilter"};
  /* Third row of the camera view matrix, for the light pass. */
  float4 main_view_z_ = float4(0.0f);

  /* Face size of the array and of the captures. */
  int resolution_ = 0;
  int layer_count_ = 0;
  int captured_count_ = 0;
  bool capture_pending_ = false;
  /* Frames rendered: the shadow atlases are only there from the second one. */
  int frame_count_ = 0;
  uint64_t world_version_ = uint64_t(-1);
};

class PlanarProbeModule {
 public:
  PlanarProbeModule(GameInstance &inst) : inst_(inst) {}

  void begin_sync();
  /* A light probe object of type Plane. */
  void sync_object(const Object *ob, ObjectHandle &handle);
  void end_sync();

  /**
   * Renders the reflection of every probe for the camera of `main_view`. After the world
   * lighting and the grids of the frame (the captures are lit with them), before the frame's
   * own prepass (they draw in the frame's buffers).
   */
  void update(const View &main_view);

  /* `eevee_game::PlanarProbes`. */
  template<typename PassT> void bind_resources(PassT &pass)
  {
    pass.bind_ubo(GAME_PLANAR_PROBE_BUF_SLOT, &probes_buf_);
    pass.bind_texture(PLANAR_PROBE_RADIANCE_TEX_SLOT, &radiance_tx_);
  }

  /**
   * Draws the preview plane of the probes showing it (Show Preview Plane, while the overlays are
   * shown), as EEVEE: the probe rectangle with its capture. After the frame's surfaces, depth
   * tested against them.
   */
  void display_draw(View &view, Framebuffer &fb);

 private:
  struct Probe {
    bool used = false;
    /* Object transform, its Z axis normalized. */
    float4x4 plane_to_world = float4x4::identity();
    /* Distance behind the plane where the capture is clipped. */
    float clip_offset = 0.0f;
    /* Shows its preview plane. */
    bool display = false;
  };

  void capture(int layer, View &view);

  GameInstance &inst_;

  Map<ObjectKey, Probe> probes_;

  /* One layer per probe, the size of the frame. */
  Texture radiance_tx_ = {"PlanarProbe.Radiance"};
  Framebuffer capture_fb_ = {"PlanarProbe.Capture"};
  View capture_view_ = {"PlanarProbe.Capture"};

  UniformArrayBuffer<GamePlanarProbeData, GAME_PLANAR_PROBE_MAX> probes_buf_ = {
      "PlanarProbe.Data"};

  PassSimple light_ps_ = {"PlanarProbe.Light"};
  PassSimple display_ps_ = {"PlanarProbe.Display"};
  /* Third row of the camera view matrix, for the light pass. */
  float4 main_view_z_ = float4(0.0f);
  /* Preview planes in display_ps_. */
  int display_count_ = 0;
};

}  // namespace blender::eevee_game
