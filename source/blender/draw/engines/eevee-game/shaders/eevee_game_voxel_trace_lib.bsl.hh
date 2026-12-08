/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Ray traversal of the voxelized scene.
 *
 * Box stepping: from the current voxel the ray jumps to where it leaves the box around it, the
 * whole occupancy block when nothing is in it, the voxel otherwise. The face a ray enters a
 * voxel through is the axis whose slab it crossed last, which gives the radiance of that face
 * (see eevee_game_voxel_lib.bsl.hh).
 */

#include "eevee_game_ddgi_common_lib.bsl.hh"
#include "eevee_game_shader_defines.hh"
#include "eevee_game_voxel_lib.bsl.hh"
#include "gpu_shader_compat.hh"
#include "gpu_shader_math_vector_reduce.bsl.hh"
#include "gpu_shader_shared_exponent.bsl.hh"

namespace eevee_game {

struct VoxelHit {
  bool hit;
  /* The ray entered the voxel through a face no surface of it faces: the back of a surface. */
  bool backface;
  /* World distance. */
  float t;
  float3 radiance;
};

/* Parameter where the ray leaves the box [box_min, box_max], and the axis of that face. */
float voxel_box_exit(float3 origin, float3 inv_dir, float3 box_min, float3 box_max, int &axis)
{
  float3 t_a = (box_min - origin) * inv_dir;
  float3 t_b = (box_max - origin) * inv_dir;
  float3 t_far = max(t_a, t_b);
  axis = (t_far.x < t_far.y) ? ((t_far.x < t_far.z) ? 0 : 2) : ((t_far.y < t_far.z) ? 1 : 2);
  return reduce_min(t_far);
}

/* The voxelized scene. */
struct VoxelData {
  [[sampler(0)]] usampler3D voxel_faces_tx;
  [[sampler(1)]] usampler3D voxel_radiance_tx;
  [[sampler(2)]] usampler3D voxel_block_tx;

  /**
   * First surface along the ray from P (world) in direction `dir`, up to `t_max` (world), in the
   * voxels of cascade `c0` first, then of the coarser ones from where it leaves each volume (each
   * cascade holds the finer ones). The voxel holding P is skipped: the surfaces in it are not in
   * a definite direction from P.
   */
  VoxelHit trace(const DDGIUniform &ddgi, int c0, float3 P, float3 dir, float t_max) const
  {
    VoxelHit result;
    result.hit = false;
    result.backface = false;
    result.t = t_max;
    result.radiance = float3(0.0f);

    int3 voxel_res = ddgi.ddgi_buf.voxel_res;
    float3 res = float3(voxel_res);
    float3 safe_dir = dir;
    for (int a = 0; a < 3; a++) {
      if (abs(safe_dir[a]) < 1e-6f) {
        safe_dir[a] = 1e-6f;
      }
    }
    float3 inv_dir = 1.0f / safe_dir;
    const int block = DDGI_VOXEL_BLOCK;

    /* World distance the ray has covered in the finer cascades. */
    float t_world = 0.0f;
    /* Axis of the face of the finer volume the ray left through. */
    int exit_axis = 0;
    for (int c = c0; c < DDGI_CASCADE_COUNT && t_world < t_max; c++) {
      float voxel_size = ddgi.voxel_size(c);
      /* In voxel units. */
      float3 origin = (P - ddgi.voxel_origin(c)) / voxel_size;

      /* Clip to the voxel volume, from where the finer cascade left off. */
      float3 t_a = (float3(0.0f) - origin) * inv_dir;
      float3 t_b = (res - origin) * inv_dir;
      float t = max(reduce_max(min(t_a, t_b)), t_world / voxel_size);
      float t_end = min(reduce_min(max(t_a, t_b)), t_max / voxel_size);
      float3 t_far = max(t_a, t_b);
      if (t >= t_end) {
        continue;
      }

      bool first = (c == c0) && all(greaterThanEqual(origin, float3(0.0f))) &&
                   all(lessThan(origin, res));
      int3 start_voxel = int3(floor(origin));
      /* Axis of the last slab crossed: the face the current voxel was entered through. */
      int axis = 0;
      {
        /* Entering from the finer cascade: the face it left through. From outside the volume:
         * the slab of the clipping. */
        float3 t_near = min(t_a, t_b);
        if (t_world > 0.0f) {
          axis = exit_axis;
        }
        else {
          axis = (t_near.x > t_near.y) ? ((t_near.x > t_near.z) ? 0 : 2) :
                                         ((t_near.y > t_near.z) ? 1 : 2);
        }
      }

      for (int i = 0; i < 1024 && t < t_end; i++) {
        /* Middle of the step into the box: never exactly on its faces. */
        float3 p = origin + dir * (t + 1e-3f);
        int3 voxel = clamp(int3(floor(p)), int3(0), voxel_res - 1);
        int3 block_coord = voxel / block;

        if (texelFetch(voxel_block_tx, voxel_texel(c, block_coord, voxel_res / block), 0).r == 0u)
        {
          float3 box_min = float3(block_coord * block);
          t = voxel_box_exit(origin, inv_dir, box_min, box_min + float(block), axis);
          first = false;
          continue;
        }

        uint faces = texelFetch(voxel_faces_tx, voxel_texel(c, voxel, voxel_res), 0).r;
        bool skip = first && all(equal(voxel, start_voxel));
        if (faces != 0u && !skip) {
          /* Moving toward +axis, the ray enters through the face looking toward -axis. */
          int face = axis * 2 + ((dir[axis] > 0.0f) ? 1 : 0);
          result.hit = true;
          /* The surface is somewhere in the voxel: its middle along the ray is the unbiased
           * estimate. The entry face is up to a voxel short, which the visibility test of the
           * sampling takes for an occluder in front of the surface itself. */
          result.t = (t + 0.5f) * voxel_size;
          if ((faces & (1u << uint(face))) != 0u) {
            uint radiance_packed = texelFetch(voxel_radiance_tx,
                                              voxel_radiance_texel(c, voxel, face, voxel_res),
                                              0)
                                       .r;
            result.radiance = rgb9e5_decode(radiance_packed);
          }
          else {
            result.backface = true;
          }
          return result;
        }

        float3 box_min = float3(voxel);
        t = voxel_box_exit(origin, inv_dir, box_min, box_min + 1.0f, axis);
        first = false;
      }
      t_world = t_end * voxel_size;
      exit_axis = (t_far.x < t_far.y) ? ((t_far.x < t_far.z) ? 0 : 2) :
                                        ((t_far.y < t_far.z) ? 1 : 2);
    }
    return result;
  }
};

}  // namespace eevee_game
