/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Rays of the probes updated this frame: one work group per entry of the update list. Each ray
 * stores the radiance it found and the distance of the hit: negative for the back of a surface
 * (the probe is inside the geometry), the world radiance and a far distance when it left the
 * voxels without a hit.
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_ddgi_trace)

#include "eevee_game_ddgi_lib.glsl"
#include "eevee_game_voxel_trace_lib.glsl"

void main()
{
  int entry = int(gl_WorkGroupID.x);
  if (entry >= ddgi_buf.update_count) {
    return;
  }
  uint update = ddgi_update_buf[entry];
  int c;
  int3 storage = ddgi_probe_storage_from_linear(int(update & ~DDGI_UPDATE_RESET_FLAG), c);
  /* A probe reused for a new position starts from its grid position. */
  bool reset = (update & DDGI_UPDATE_RESET_FLAG) != 0u;
  float3 P = ddgi_probe_position(c, ddgi_probe_world_from_storage(c, storage)) +
             (reset ? float3(0.0f) : ddgi_probe_offset(c, storage));

  /* Rays leaving the voxels of the coarsest cascade are not followed further than its volume
   * is wide. */
  float t_max = float(reduce_max(ddgi_buf.voxel_res)) * ddgi_voxel_size(DDGI_CASCADE_COUNT - 1);
  int ray_count = ddgi_buf.ray_count;
  for (int r = int(gl_LocalInvocationIndex); r < ray_count; r += int(gl_WorkGroupSize.x)) {
    float3 dir = ddgi_ray_direction(r, ray_count);
    VoxelHit hit = voxel_trace(c, P, dir, t_max);
    float4 result;
    if (!hit.hit) {
      float3 sky = textureLod(probe_radiance_tx,
                              float4(dir, 0.0f),
                              ddgi_buf.sky_roughness * WORLD_CUBE_LOD_MAX)
                       .rgb;
      result = float4(sky, 1e4f);
    }
    else if (hit.backface) {
      result = float4(0.0f, 0.0f, 0.0f, -0.2f * hit.t);
    }
    else {
      result = float4(hit.radiance, hit.t);
    }
    ddgi_ray_buf[entry * ray_count + r] = result;
  }
}
