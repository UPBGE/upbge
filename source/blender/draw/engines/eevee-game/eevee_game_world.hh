/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * World lighting.
 *
 * The world shader is drawn into a small cube map, which is then reduced to
 * what the lighting reads per pixel: L1 spherical harmonics for the diffuse
 * lobes, a GGX pre-filtered mip chain for the specular ones (layer 0 of the radiance array of
 * the sphere probes, SphereProbeModule). All of it only
 * when the world changes (edit, new shader, compilation finished), so a
 * static world costs one SH dot product and one cube map fetch per closure
 * and nothing per frame on the CPU or in passes.
 */

#include "eevee_game_defines.hh"
#include "eevee_game_shader_shared.hh"

#include "../eevee/eevee_defines.hh"

#include "GPU_material.hh"
#include "GPU_texture.hh"

namespace blender {
struct World;
}

namespace blender::eevee_game {

class GameInstance;

class WorldModule {
 public:
  WorldModule(GameInstance &inst) : inst_(inst) {}

  /* Fetches the world shader and decides whether the lighting maps are stale. */
  void sync();
  /* Re-captures and filters them when sync() found them stale. */
  void render();
  /* Draws the world behind the opaque surfaces of the bound framebuffer, whose depth is the
   * prepass depth. No-op for a world without a shader: the color clear is the background. */
  void render_background(View &view);
  /* Color the frame is cleared to: the background of a world without a shader. */
  float4 background_clear_color() const
  {
    return float4((gpumat_ != nullptr) ? float3(0.0f) : constant_color_, 1.0f);
  }

  /* The sun extracted from the world (radiance above the world sun threshold, as in EEVEE):
   * the direction toward it and its irradiance. False while there is none, or before the first
   * capture of the world was read back (the frame after it). */
  bool sun_get(float3 &r_direction, float3 &r_irradiance);
  /* A capture extracted a sun that the lights do not have yet: the next sync adds it. */
  bool sun_pending() const
  {
    return sun_readback_;
  }

  /* Makes the lighting maps again at the next sync: the radiance array was reallocated. */
  void lighting_tag()
  {
    needs_update_ = true;
  }
  /* Changes every time the lighting maps are made again. */
  uint64_t lighting_version() const
  {
    return lighting_version_;
  }
  /* float4(A, B) per color channel, see sh_buf_. */
  StorageArrayBuffer<float4, 4> &sh_buf_get()
  {
    return sh_buf_;
  }

  /* World lighting inputs of the deferred lighting and forward shaders. The specular map is
   * bound with the sphere probes (SphereProbeModule::bind_radiance()). */
  template<typename PassT> void bind_resources(PassT &pass)
  {
    pass.bind_ssbo(IRRADIANCE_BRICK_BUF_SLOT, &sh_buf_);
  }

 private:
  /* Face size of the capture. Mirror-like reflections show its texels. */
  static constexpr int capture_res_ = 128;

  GameInstance &inst_;

  /* Captured radiance with a box filtered mip chain, the filtering source. */
  Texture radiance_tx_ = {"World.Radiance"};
  /* float4(A, B) per color channel: diffuse radiance = A + dot(B, N). */
  StorageArrayBuffer<float4, 4> sh_buf_ = {"World.SH"};

  PassSimple capture_ps_ = {"World.Capture"};
  PassSimple background_ps_ = {"World.Background"};
  PassSimple sh_ps_ = {"World.SH"};
  PassSimple prefilter_ps_ = {"World.Prefilter"};
  /* Sun extraction, per cube face, on a capture at the world probe resolution: the 128 texels
   * of the lighting capture miss a sun disc of half a degree. Freed after the update. */
  Texture sun_capture_tx_ = {"World.SunCapture"};
  int sun_capture_res_ = 0;
  PassSimple sun_ps_ = {"World.Sun"};
  /* Clamps the lighting capture as the extraction did the fine one, so the disc is not lit
   * twice. Its sums are not used. */
  PassSimple sun_clamp_ps_ = {"World.SunClamp"};
  /* Cube face of the extraction pass, and the first sun_buf_ element it writes. */
  int sun_face_ = 0;
  int sun_out_offset_ = 0;
  /* Per face f: [2f].rgb the irradiance of the extracted sun, [2f + 1] the direction sum
   * (xyz) and weight sum (w). [12], [13]: the clamp of the lighting capture. */
  StorageArrayBuffer<float4, 14> sun_buf_ = {"World.Sun"};
  /* The capture of this update extracts a sun, read back once by sun_get(). */
  bool use_sun_ = false;
  bool sun_readback_ = false;
  bool has_sun_ = false;
  float3 sun_direction_ = float3(0.0f, 0.0f, 1.0f);
  float3 sun_irradiance_ = float3(0.0f);
  View capture_view_ = {"World.Capture"};
  Framebuffer capture_fb_ = {"World.Capture"};

  /* World shader of this frame: null for a world without nodes, or while it
   * compiles. The constant color is then used instead. */
  GPUMaterial *gpumat_ = nullptr;
  float3 constant_color_ = float3(0.0f);

  /* What the maps were made from: any change makes them stale. */
  const World *captured_world_ = nullptr;
  uint64_t captured_update_ = 0;
  GPUMaterial *captured_gpumat_ = nullptr;
  float3 captured_color_ = float3(-1.0f);
  bool needs_update_ = true;
  uint64_t lighting_version_ = 0;
};

}  // namespace blender::eevee_game
