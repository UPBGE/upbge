/* SPDX-FileCopyrightText: 2023 Blender Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "eevee_game_defines.hh"
#include "eevee_game_shader_shared.hh"
#include "GPU_texture.hh"

namespace blender::eevee_game {

/**
 * Depth of field of the scene camera, with the shape of its aperture (bokeh): blades, rotation
 * and anamorphic ratio. A gather at half resolution of a background and a foreground layer,
 * then composited at full resolution over the sharp image (eevee_game_dof_comp.glsl).
 */
class DepthOfField {
 public:
  DepthOfField(class GameInstance &inst);

  void init();
  void sync();

  /** Writes the blurred input_color_tx to output_color_tx (render resolution). */
  void render(gpu::Texture *input_color_tx, gpu::Texture *output_color_tx);

  /* When false render() writes nothing and the caller must keep using its input texture. */
  bool enabled() const
  {
    return enabled_;
  }

 private:
  GameInstance *inst_;

  bool enabled_ = false;
  /* (1 / focus distance, CoC scale, largest CoC radius, unused): the CoC radius in render
   * resolution pixels is CoC scale * (1 / focus distance - 1 / depth). */
  float4 focus_params_ = float4(0.0f);
  float2 z_planes_ = float2(0.0f);
  float noise_offset_ = 0.0f;

  /* Aperture outline of shape_key_, see DOF_SHAPE_LEN. */
  StorageArrayBuffer<float2, DOF_SHAPE_LEN> shape_buf_ = {"DOF.Shape"};
  float3 shape_key_ = float3(-1.0f);

  /* Half resolution. The setup has mipmaps: the outer rings of the gather read the color
   * averaged over their sample spacing, so that small bright spots are not missed. */
  Texture setup_tx_ = {"DOF.Setup"};
  TextureFromPool tiles_tx_ = {"DOF.Tiles"};
  TextureFromPool tiles_dilated_tx_ = {"DOF.TilesDilated"};
  TextureFromPool background_tx_[2] = {{"DOF.Background"}, {"DOF.Background"}};
  TextureFromPool foreground_tx_[2] = {{"DOF.Foreground"}, {"DOF.Foreground"}};

  gpu::Texture *input_color_tx_ = nullptr;
  gpu::Texture *output_color_tx_ = nullptr;
  int3 dispatch_half_ = int3(1);
  int3 dispatch_tiles_ = int3(1);
  int3 dispatch_full_ = int3(1);

  PassSimple setup_ps_ = {"DOF.Setup"};
  PassSimple dof_ps_ = {"DepthOfField"};

  void shape_update(int blades, float rotation, float ratio);
};

}  // namespace blender::eevee_game
