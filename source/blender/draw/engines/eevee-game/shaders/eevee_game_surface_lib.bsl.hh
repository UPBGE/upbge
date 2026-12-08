/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * The resources of the game engine's forward surfaces (eevee_game_surf_forward.bsl.hh): the game
 * lights and their shadows, the indirect lighting, the fog and the opaque radiance for the
 * screen-space reflections. A member of EEVEE's KernelGlobals (`game`, condition
 * `use_game_lighting`), so that `closure_to_rgba` (Shader to RGB) can light the closures too.
 * The game swaps it for EEVEE's forward lighting (see eevee_game_shader.cc).
 */

#include "eevee_defines.hh"
#include "eevee_game_ddgi_lib.bsl.hh"
#include "eevee_game_gi_radiosity_lib.bsl.hh"
#include "eevee_game_light_lib.bsl.hh"
#include "eevee_game_lightprobe_lib.bsl.hh"
#include "gpu_shader_compat.hh"

namespace eevee_game {

struct SurfaceLighting {
  [[resource_table]] eevee_game::LightData lights;
  [[resource_table]] eevee_game::VolumeProbes grids;
  [[resource_table]] eevee_game::SphereProbes sphere_probes;
  [[resource_table]] eevee_game::PlanarProbes planar_probes;
  [[resource_table]] eevee_game::DDGIUniform ddgi;
  [[resource_table]] eevee_game::DDGIAtlas ddgi_atlas;
  [[resource_table]] eevee_game::Radiosity radiosity;

  /* Integrated fog grid from the camera: in-scatter and transmittance (RGB). The slots of
   * EEVEE's own forward volume inputs. */
  [[sampler(VOLUME_SCATTERING_TEX_SLOT)]] sampler3D volume_tx;
  [[sampler(VOLUME_TRANSMITTANCE_TEX_SLOT)]] sampler3D volume_transmittance_tx;
  /* Opaque radiance of this frame, for the screen-space reflections. A G-Buffer slot, which the
   * forward surfaces do not read (the planar probes have their radiance slot). */
  [[sampler(GBUF_CLOSURE_TEX_SLOT)]] sampler2D scene_color_tx;
};

}  // namespace eevee_game
