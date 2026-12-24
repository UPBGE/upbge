/* SPDX-FileCopyrightText:2025 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "draw_armature_skinning.hh"

#include <algorithm>
#include <cstring>
#include <map>

#include "BLI_hash_c.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_rotation_c.hh"

#include "BKE_armature.hh"
#include "BKE_deform.hh"
#include "BKE_mesh_gpu.hh"

#include "DNA_modifier_types.h"

#include "draw_cache_extract.hh"
#include "DRW_render.hh"

#include "GPU_compute.hh"

#include "draw_modifier_gpu_helpers.hh"

namespace blender {
namespace draw {

struct blender::draw::ArmatureSkinningManager::Impl {
  int ref_count = 0;

  /* Composite key: (Mesh*, modifier UID) to support multiple armatures per mesh */
  struct MeshModifierKey {
    Mesh *mesh;
    uint32_t modifier_uid; /* Use persistent_uid like all other modifiers */

    uint64_t hash() const
    {
      return (uint64_t(reinterpret_cast<uintptr_t>(mesh)) << 32) | uint64_t(modifier_uid);
    }

    bool operator==(const MeshModifierKey &other) const
    {
      return mesh == other.mesh && modifier_uid == other.modifier_uid;
    }
  };

  /* Static CPU-side buffers (kept per (mesh, modifier) key). */
  struct MeshStaticData {
    std::vector<int> in_influence_offsets; /* CSR mode: size = verts + 1 */
    std::vector<int> in_indices;           /* CSR: bone indices; Fixed4: packed 2x uint16 per uint */
    std::vector<float> in_weights;         /* CSR: weights; Fixed4: 4 floats per vert */
    std::vector<float> vgroup_weights;     /* per-vertex weight (0.0-1.0) for modifier filter */
    bool use_fixed4 = false;               /* True when every vertex has <= 4 influences & bones <= 65535 */
    int verts_num = 0;
    int bones = 0; /* Number of deformable bones in armature (cached to avoid recounting) */

    /* B-Bone support */
    std::vector<int> bone_segment_counts;      /* segments per bone (1 for simple, N for B-Bone) */
    std::vector<int> bone_segment_offsets_lbs; /* cumulative offset for LBS (segments+2) */
    std::vector<int> bone_segment_offsets_dqs; /* cumulative offset for DQS (segments+1) */
    std::vector<int> bone_curved_offsets;      /* boundary offset per bone (-1 if straight) */
    int total_segments_lbs = 0;                /* total slots for LBS */
    int total_segments_dqs = 0;                /* total slots for DQS */
    int total_curved_boundaries = 0;           /* total boundary entries across curved B-Bones */
    uint32_t bbone_config_hash = 0;            /* hash to detect B-Bone config changes */

    /* Reusable host scratch buffers to avoid per-frame heap allocations during uploads */
    std::vector<float> scratch_lbs_rows; /* 3 vec4 rows (12 floats) per LBS segment */
    std::vector<float> scratch_dq_qt;
    std::vector<float> scratch_dq_scales;
    std::vector<float> scratch_dq_scale_weights;
    std::vector<float> scratch_dqs_space_rows; /* 1 vec4 Y-row (4 floats) per bone for straight B-Bone */

    Object *arm = nullptr;
    Object *deformed = nullptr;
    /* Cache last computed hash to detect Armature changes */
    uint32_t last_verified_hash = 0;
  };

  Map<MeshModifierKey, MeshStaticData> static_map;
};

/* ============================================================================
 * SHARED GLSL HELPERS (Envelopes + Curved B-Bone BSP segment mapping)
 *
 * Buffer layout shared by both LBS and DQS shaders:
 * - bone_meta[b]:   ivec4(segments, pose_offset, curved_bnd_offset, bone_flags)
 *                   bone_flags bit 0 = BONE_MULT_VG_ENV
 * - bone_scalar[b]: vec4(rest_length, bbone_arc_length_reciprocal, bone_weight, envelope_dist)
 * - bbone_boundaries[]: 2 vec4s per boundary plane entry:
 *                   [2*k + 0] = vec4(plane_normal.xyz, plane_offset)
 *                   [2*k + 1] = vec4(depth_scale, 0, 0, 0)
 * - bone_env[]:     2 vec4s per bone:
 *                   [2*b + 0] = vec4(arm_head.xyz, rad_head)
 *                   [2*b + 1] = vec4(arm_tail.xyz, rad_tail)
 * - xforms[]:       [0] = premat (target_to_armature), [1] = postmat (armature_to_target)
 * - u_deform_flags: bit 0 = ARM_DEF_VGROUP
 *                   bit 1 = ARM_DEF_ENVELOPE
 *                   bit 2 = ARM_DEF_MULTI (multi-modifier)
 *                   bit 3 = FIXED4 fast-path (<= 4 influences/vert, packed uint16 indices)
 *
 * LBS optimization:
 * - bone_pose_rows[]: 3x4 affine matrices packed as 3 vec4 rows per segment (48 bytes vs 64 bytes)
 * DQS optimization:
 * - bone_bbone_space_row[]: only row 1 of bbone_deform_mats[0] per bone (16 bytes vs 64 bytes)
 * ============================================================================ */

static const char *skin_compute_lbs_src = R"GLSL(
#ifndef CONTRIB_THRESHOLD
  #define CONTRIB_THRESHOLD 1e-4
#endif

float bone_envelope_falloff(float distance_squared, float closest_radius, float falloff_distance) {
  if (distance_squared < closest_radius * closest_radius) {
    return 1.0;
  }
  float max_r = closest_radius + falloff_distance;
  if (falloff_distance == 0.0 || distance_squared >= max_r * max_r) {
    return 0.0;
  }
  float dist_envelope = sqrt(distance_squared) - closest_radius;
  return 1.0 - (dist_envelope * dist_envelope) / (falloff_distance * falloff_distance);
}

/* Port of distfactor_to_bone() from armature_deform.cc */
float distfactor_to_bone(vec3 position, int bone_idx) {
  vec4 env_h = bone_env[bone_idx * 2 + 0];
  vec4 env_t = bone_env[bone_idx * 2 + 1];
  vec3 head = env_h.xyz;
  vec3 tail = env_t.xyz;
  float radius_head = env_h.w;
  float radius_tail = env_t.w;
  float falloff_distance = bone_scalar[bone_idx].w;

  vec3 diff = tail - head;
  float bone_length = length(diff);
  vec3 bone_axis = (bone_length > 1e-35) ? (diff / bone_length) : vec3(0.0);
  vec3 pos_from_head = position - head;
  float height = dot(pos_from_head, bone_axis);

  if (height < 0.0) {
    float dist_sq = dot(pos_from_head, pos_from_head);
    return bone_envelope_falloff(dist_sq, radius_head, falloff_distance);
  }
  if (height > bone_length) {
    vec3 pos_from_tail = tail - position;
    float dist_sq = dot(pos_from_tail, pos_from_tail);
    return bone_envelope_falloff(dist_sq, radius_tail, falloff_distance);
  }
  float dist_sq = max(0.0, dot(pos_from_head, pos_from_head) - height * height);
  float closest_radius = (bone_length != 0.0) ? mix(radius_head, radius_tail, height / bone_length)
                                              : radius_head;
  return bone_envelope_falloff(dist_sq, closest_radius, falloff_distance);
}

/* Port of find_bbone_segment_index_curved() from armature.cc */
void find_bbone_segment_index_curved(int bone_idx,
                                     int segments,
                                     int bnd_offset,
                                     vec3 co,
                                     out int r_index,
                                     out float r_blend_next)
{
  float boundary_dist[33];
  int boundary_idx_stack[32];
  int stack_top = -1;

  int start = -1;
  int end = segments + 1;
  int bias = 0;

  while (end - start > 1) {
    int mid = (start + end + bias) / 2;
    vec4 plane = bbone_boundaries[(bnd_offset + mid) * 2];
    float dist = dot(co, plane.xyz) - plane.w;

    stack_top++;
    boundary_idx_stack[stack_top] = mid;
    boundary_dist[mid] = dist;

    if (dist < 0.0) {
      end = mid;
      bias = 1;
    }
    else {
      start = mid;
      bias = 0;
    }
  }

  float segment_size = 1.0 / float(segments);
  float head_tail;
  if (end <= 0) {
    head_tail = 0.0;
  }
  else if (start >= segments) {
    head_tail = 1.0;
  }
  else {
    float d1 = abs(boundary_dist[start]);
    float d2 = abs(boundary_dist[end]);
    float t = (d1 + d2 > 0.0) ? (d1 / (d1 + d2)) : 0.0;
    head_tail = segment_size * (float(start) + t);
  }

  float segment_scale = bone_scalar[bone_idx].y;
  for (int i = stack_top; i >= 0; --i) {
    int boundary_idx = boundary_idx_stack[i];
    float boundary_pos = float(boundary_idx) * segment_size;
    float point_dist = boundary_dist[boundary_idx] * segment_scale;
    float point_dist_abs = abs(point_dist);
    float mapped_dist = abs(head_tail - boundary_pos);
    float slope_gap = mapped_dist - point_dist_abs;

    if (slope_gap <= 0.0) {
      continue;
    }

    float depth_scale = bbone_boundaries[(bnd_offset + i) * 2 + 1].x;
    float dist_coeff = 1.0 - point_dist_abs * depth_scale;
    if (dist_coeff <= 0.0) {
      continue;
    }

    float scaled_gap = slope_gap * 3.0;
    float slope_coeff = scaled_gap / (scaled_gap + point_dist_abs);
    float dist_coeff_smooth = dist_coeff * dist_coeff * 8.0 / (7.0 * dist_coeff + 1.0);
    float target_pos = boundary_pos + point_dist;
    head_tail = mix(head_tail, target_pos, slope_coeff * dist_coeff_smooth);
  }

  float pre_blend = clamp(head_tail, 0.0, 1.0) * float(segments);
  r_index = clamp(int(floor(pre_blend)), 0, segments - 1);
  r_blend_next = clamp(pre_blend - float(r_index), 0.0, 1.0);
}

vec3 transform_3x4(int seg_idx, vec4 p) {
  int r = seg_idx * 3;
  return vec3(
      dot(bone_pose_rows[r + 0], p),
      dot(bone_pose_rows[r + 1], p),
      dot(bone_pose_rows[r + 2], p));
}

vec3 deform_point_by_bone(int bone_idx, vec4 rest_pos_object) {
  ivec4 meta = bone_meta[bone_idx];
  int segments = meta.x;
  int base_idx = meta.y;

  if (segments == 1) {
    return transform_3x4(base_idx, rest_pos_object);
  }

  int index;
  float blend;
  int bnd_offset = meta.z;
  if (bnd_offset >= 0) {
    find_bbone_segment_index_curved(bone_idx, segments, bnd_offset, rest_pos_object.xyz, index, blend);
  }
  else {
    /* Row 1 of mats[0] directly computes bone-space Y */
    float y = dot(bone_pose_rows[base_idx * 3 + 1], rest_pos_object);
    float bone_length = bone_scalar[bone_idx].x;
    float head_tail = (bone_length > 1e-4) ? (y / bone_length) : 0.0;
    head_tail = clamp(head_tail, 0.0, 1.0);
    float pre_blend = head_tail * float(segments);
    index = clamp(int(floor(pre_blend)), 0, segments - 1);
    blend = clamp(pre_blend - float(index), 0.0, 1.0);
  }

  vec3 pa = transform_3x4(base_idx + index + 1, rest_pos_object);
  if (blend <= 0.0) {
    return pa;
  }
  vec3 pb = transform_3x4(base_idx + index + 2, rest_pos_object);
  return mix(pa, pb, blend);
}

void accum_lbs_bone(int b, float w, vec4 rest_pos_object, inout vec3 position_delta, inout float total) {
  if ((bone_meta[b].w & 1) != 0) {
    w *= distfactor_to_bone(rest_pos_object.xyz, b);
  }
  if (w > 0.0) {
    vec3 p = deform_point_by_bone(b, rest_pos_object);
    position_delta += w * (p - rest_pos_object.xyz);
    total += w;
  }
}

vec4 skin_pos_object(int v_idx, vec4 src_pos) {
  vec4 rest_pos_object = xforms[0] * src_pos;

  vec3 position_delta = vec3(0.0);
  float total = 0.0;
  bool deformed = false;

  if ((u_deform_flags & 1) != 0) {
    if ((u_deform_flags & 8) != 0) {
      /* Fixed <=4 influences fast-path: zero indirection, packed uint16 bone indices */
      int wb = v_idx * 4;
      float w0 = in_wgt[wb + 0];
      if (w0 > 0.0) {
        deformed = true;
        uint p0 = uint(in_idx[v_idx * 2 + 0]);
        accum_lbs_bone(int(p0 & 0xFFFFu), w0, rest_pos_object, position_delta, total);

        float w1 = in_wgt[wb + 1];
        if (w1 > 0.0) {
          accum_lbs_bone(int(p0 >> 16), w1, rest_pos_object, position_delta, total);

          float w2 = in_wgt[wb + 2];
          if (w2 > 0.0) {
            uint p1 = uint(in_idx[v_idx * 2 + 1]);
            accum_lbs_bone(int(p1 & 0xFFFFu), w2, rest_pos_object, position_delta, total);

            float w3 = in_wgt[wb + 3];
            if (w3 > 0.0) {
              accum_lbs_bone(int(p1 >> 16), w3, rest_pos_object, position_delta, total);
            }
          }
        }
      }
    }
    else {
      /* General CSR path: unlimited influences per vertex */
      int start_idx = in_offsets[v_idx];
      int end_idx   = in_offsets[v_idx + 1];
      int influence_count = end_idx - start_idx;
      if (influence_count > 0) {
        deformed = true;
        for (int i = 0; i < influence_count; ++i) {
          int idx = start_idx + i;
          accum_lbs_bone(in_idx[idx], in_wgt[idx], rest_pos_object, position_delta, total);
        }
      }
    }
  }

  if (!deformed && (u_deform_flags & 2) != 0) {
    for (int b = 0; b < u_bone_count; ++b) {
      float b_wgt = bone_scalar[b].z;
      if (b_wgt == 0.0) {
        continue;
      }
      float fac = distfactor_to_bone(rest_pos_object.xyz, b);
      float w = fac * b_wgt;
      if (w > 0.0) {
        vec3 p = deform_point_by_bone(b, rest_pos_object);
        position_delta += w * (p - rest_pos_object.xyz);
        total += w;
      }
    }
  }

  if (total <= CONTRIB_THRESHOLD) {
    return rest_pos_object;
  }

  return vec4(rest_pos_object.xyz + position_delta / total, 1.0);
}

void main() {
  uint v = gl_GlobalInvocationID.x;
  if (v >= skinned_vert_positions_out.length()) {
    return;
  }

  float modifier_weight = 1.0;
  if (vgroup_weights.length() > 0 && v < vgroup_weights.length()) {
    modifier_weight = vgroup_weights[v];
  }

  if (modifier_weight < 1e-6) {
    skinned_vert_positions_out[v] = skinned_vert_positions_in[v];
    return;
  }

  bool use_multi = (u_deform_flags & 4) != 0;
  vec4 src_pos = use_multi ? prev_vert_positions_in[v] : skinned_vert_positions_in[v];
  vec4 skinned_arm = skin_pos_object(int(v), src_pos);
  vec4 skinned_obj = xforms[1] * skinned_arm;

  if (use_multi) {
    skinned_vert_positions_out[v] = mix(skinned_vert_positions_in[v], skinned_obj, modifier_weight);
  }
  else {
    vec4 rest_arm = xforms[0] * src_pos;
    skinned_vert_positions_out[v] = xforms[1] * mix(rest_arm, skinned_arm, modifier_weight);
  }
}
)GLSL";

/* Dual Quaternion Skinning shader with Straight + Curved B-Bone, Envelope & Fixed4 fast-path */
static const char *skin_compute_dqs_src = R"GLSL(
#ifndef CONTRIB_THRESHOLD
  #define CONTRIB_THRESHOLD 1e-4
#endif

float dot_qtqt(vec4 a, vec4 b) {
  return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
}

float bone_envelope_falloff(float distance_squared, float closest_radius, float falloff_distance) {
  if (distance_squared < closest_radius * closest_radius) {
    return 1.0;
  }
  float max_r = closest_radius + falloff_distance;
  if (falloff_distance == 0.0 || distance_squared >= max_r * max_r) {
    return 0.0;
  }
  float dist_envelope = sqrt(distance_squared) - closest_radius;
  return 1.0 - (dist_envelope * dist_envelope) / (falloff_distance * falloff_distance);
}

float distfactor_to_bone(vec3 position, int bone_idx) {
  vec4 env_h = bone_env[bone_idx * 2 + 0];
  vec4 env_t = bone_env[bone_idx * 2 + 1];
  vec3 head = env_h.xyz;
  vec3 tail = env_t.xyz;
  float radius_head = env_h.w;
  float radius_tail = env_t.w;
  float falloff_distance = bone_scalar[bone_idx].w;

  vec3 diff = tail - head;
  float bone_length = length(diff);
  vec3 bone_axis = (bone_length > 1e-35) ? (diff / bone_length) : vec3(0.0);
  vec3 pos_from_head = position - head;
  float height = dot(pos_from_head, bone_axis);

  if (height < 0.0) {
    float dist_sq = dot(pos_from_head, pos_from_head);
    return bone_envelope_falloff(dist_sq, radius_head, falloff_distance);
  }
  if (height > bone_length) {
    vec3 pos_from_tail = tail - position;
    float dist_sq = dot(pos_from_tail, pos_from_tail);
    return bone_envelope_falloff(dist_sq, radius_tail, falloff_distance);
  }
  float dist_sq = max(0.0, dot(pos_from_head, pos_from_head) - height * height);
  float closest_radius = (bone_length != 0.0) ? mix(radius_head, radius_tail, height / bone_length)
                                              : radius_head;
  return bone_envelope_falloff(dist_sq, closest_radius, falloff_distance);
}

void find_bbone_segment_index_straight(int bone_idx,
                                       int segments,
                                       vec3 co_armature_space,
                                       out int r_index,
                                       out float r_blend_next)
{
  /* Single vec4 row 1 of bbone_deform_mats[0] computes bone-space Y directly */
  float y = dot(bone_bbone_space_row[bone_idx], vec4(co_armature_space, 1.0));
  float bone_length = bone_scalar[bone_idx].x;
  float head_tail = (bone_length > 1e-4) ? (y / bone_length) : 0.0;
  head_tail = clamp(head_tail, 0.0, 1.0);

  float pre_blend = head_tail * float(segments);
  r_index = clamp(int(floor(pre_blend)), 0, segments - 1);
  r_blend_next = clamp(pre_blend - float(r_index), 0.0, 1.0);
}

void find_bbone_segment_index_curved(int bone_idx,
                                     int segments,
                                     int bnd_offset,
                                     vec3 co,
                                     out int r_index,
                                     out float r_blend_next)
{
  float boundary_dist[33];
  int boundary_idx_stack[32];
  int stack_top = -1;

  int start = -1;
  int end = segments + 1;
  int bias = 0;

  while (end - start > 1) {
    int mid = (start + end + bias) / 2;
    vec4 plane = bbone_boundaries[(bnd_offset + mid) * 2];
    float dist = dot(co, plane.xyz) - plane.w;

    stack_top++;
    boundary_idx_stack[stack_top] = mid;
    boundary_dist[mid] = dist;

    if (dist < 0.0) {
      end = mid;
      bias = 1;
    }
    else {
      start = mid;
      bias = 0;
    }
  }

  float segment_size = 1.0 / float(segments);
  float head_tail;
  if (end <= 0) {
    head_tail = 0.0;
  }
  else if (start >= segments) {
    head_tail = 1.0;
  }
  else {
    float d1 = abs(boundary_dist[start]);
    float d2 = abs(boundary_dist[end]);
    float t = (d1 + d2 > 0.0) ? (d1 / (d1 + d2)) : 0.0;
    head_tail = segment_size * (float(start) + t);
  }

  float segment_scale = bone_scalar[bone_idx].y;
  for (int i = stack_top; i >= 0; --i) {
    int boundary_idx = boundary_idx_stack[i];
    float boundary_pos = float(boundary_idx) * segment_size;
    float point_dist = boundary_dist[boundary_idx] * segment_scale;
    float point_dist_abs = abs(point_dist);
    float mapped_dist = abs(head_tail - boundary_pos);
    float slope_gap = mapped_dist - point_dist_abs;

    if (slope_gap <= 0.0) {
      continue;
    }

    float depth_scale = bbone_boundaries[(bnd_offset + i) * 2 + 1].x;
    float dist_coeff = 1.0 - point_dist_abs * depth_scale;
    if (dist_coeff <= 0.0) {
      continue;
    }

    float scaled_gap = slope_gap * 3.0;
    float slope_coeff = scaled_gap / (scaled_gap + point_dist_abs);
    float dist_coeff_smooth = dist_coeff * dist_coeff * 8.0 / (7.0 * dist_coeff + 1.0);
    float target_pos = boundary_pos + point_dist;
    head_tail = mix(head_tail, target_pos, slope_coeff * dist_coeff_smooth);
  }

  float pre_blend = clamp(head_tail, 0.0, 1.0) * float(segments);
  r_index = clamp(int(floor(pre_blend)), 0, segments - 1);
  r_blend_next = clamp(pre_blend - float(r_index), 0.0, 1.0);
}

void add_weighted_dq_dq_pivot(
  inout vec4 dq_sum_quat,
  inout vec4 dq_sum_trans,
  inout mat4 dq_sum_scale,
  inout float dq_sum_scale_weight,
  vec4 bone_quat,
  vec4 bone_trans,
  mat4 bone_scale,
  float bone_scale_weight,
  vec3 pivot,
  float weight)
{
  if (dot_qtqt(bone_quat, dq_sum_quat) < 0.0) {
    weight = -weight;
  }

  if (bone_scale_weight > 0.0) {
    vec4 mdq_quat  = bone_quat;
    vec4 mdq_trans = bone_trans;
    mat4 mdq_scale = bone_scale;

    vec3 dst = (mdq_scale * vec4(pivot, 1.0)).xyz - pivot;

    mdq_trans.x -= 0.5 * (mdq_quat.y * dst.x + mdq_quat.z * dst.y + mdq_quat.w * dst.z);
    mdq_trans.y += 0.5 * (mdq_quat.x * dst.x + mdq_quat.z * dst.z - mdq_quat.w * dst.y);
    mdq_trans.z += 0.5 * (mdq_quat.x * dst.y + mdq_quat.w * dst.x - mdq_quat.y * dst.z);
    mdq_trans.w += 0.5 * (mdq_quat.x * dst.z + mdq_quat.y * dst.y - mdq_quat.z * dst.x);

    mdq_scale[3].xyz -= dst;

    dq_sum_quat  += weight * mdq_quat;
    dq_sum_trans += weight * mdq_trans;

    float scale_w = abs(weight);
    dq_sum_scale        += scale_w * mdq_scale;
    dq_sum_scale_weight += scale_w;
  }
  else {
    dq_sum_quat  += weight * bone_quat;
    dq_sum_trans += weight * bone_trans;
  }
}

void normalize_dq(inout vec4 dq_quat,
                  inout vec4 dq_trans,
                  inout mat4 dq_scale,
                  inout float dq_scale_weight,
                  float totweight)
{
  float scale = 1.0 / totweight;
  dq_quat  *= scale;
  dq_trans *= scale;

  if (dq_scale_weight > 0.0) {
    float addweight = totweight - dq_scale_weight;
    if (addweight > 0.0) {
      dq_scale[0][0] += addweight;
      dq_scale[1][1] += addweight;
      dq_scale[2][2] += addweight;
      dq_scale[3][3] += addweight;
    }
    dq_scale        *= scale;
    dq_scale_weight  = 1.0;
  }
}

vec3 mul_v3_dq(vec3 co,
               vec4 dq_quat,
               vec4 dq_trans,
               mat4 dq_scale,
               float dq_scale_weight)
{
  float w  = dq_quat.x,  x  = dq_quat.y,  y  = dq_quat.z,  z  = dq_quat.w;
  float t0 = dq_trans.x, t1 = dq_trans.y, t2 = dq_trans.z, t3 = dq_trans.w;

  mat3 M;
  M[0][0] = w*w + x*x - y*y - z*z;
  M[1][0] = 2.0*(x*y - w*z);
  M[2][0] = 2.0*(x*z + w*y);

  M[0][1] = 2.0*(x*y + w*z);
  M[1][1] = w*w + y*y - x*x - z*z;
  M[2][1] = 2.0*(y*z - w*x);

  M[0][2] = 2.0*(x*z - w*y);
  M[1][2] = 2.0*(y*z + w*x);
  M[2][2] = w*w + z*z - x*x - y*y;

  float len2 = dot_qtqt(dq_quat, dq_quat);
  if (len2 > 0.0) {
    len2 = 1.0 / len2;
  }

  vec3 t;
  t.x = 2.0*(-t0*x + w*t1 - t2*z + y*t3);
  t.y = 2.0*(-t0*y + t1*z - x*t3 + w*t2);
  t.z = 2.0*(-t0*z + x*t2 + w*t3 - t1*y);

  vec3 result = co;
  if (dq_scale_weight > 0.0) {
    result = (dq_scale * vec4(result, 1.0)).xyz;
  }

  result = M * result;
  result = (result + t) * len2;
  return result;
}

void accumulate_bone_dq(int bone_idx,
                        vec3 co,
                        float w,
                        inout vec4 dq_sum_quat,
                        inout vec4 dq_sum_trans,
                        inout mat4 dq_sum_scale,
                        inout float dq_sum_scale_weight)
{
  ivec4 meta = bone_meta[bone_idx];
  int segments = meta.x;
  int base_idx = meta.y;

  if (segments == 1) {
    add_weighted_dq_dq_pivot(dq_sum_quat, dq_sum_trans, dq_sum_scale, dq_sum_scale_weight,
                             bone_dq_qt[base_idx * 2 + 0],
                             bone_dq_qt[base_idx * 2 + 1],
                             bone_dq_scale[base_idx],
                             bone_dq_scale_weight[base_idx],
                             co, w);
    return;
  }

  int index;
  float blend;
  int bnd_offset = meta.z;
  if (bnd_offset >= 0) {
    find_bbone_segment_index_curved(bone_idx, segments, bnd_offset, co, index, blend);
  }
  else {
    find_bbone_segment_index_straight(bone_idx, segments, co, index, blend);
  }

  int idx_a = base_idx + index;
  int idx_b = base_idx + index + 1;
  add_weighted_dq_dq_pivot(dq_sum_quat, dq_sum_trans, dq_sum_scale, dq_sum_scale_weight,
                           bone_dq_qt[idx_a * 2 + 0],
                           bone_dq_qt[idx_a * 2 + 1],
                           bone_dq_scale[idx_a],
                           bone_dq_scale_weight[idx_a],
                           co, w * (1.0 - blend));
  if (blend > 0.0) {
    add_weighted_dq_dq_pivot(dq_sum_quat, dq_sum_trans, dq_sum_scale, dq_sum_scale_weight,
                             bone_dq_qt[idx_b * 2 + 0],
                             bone_dq_qt[idx_b * 2 + 1],
                             bone_dq_scale[idx_b],
                             bone_dq_scale_weight[idx_b],
                             co, w * blend);
  }
}

void accum_dqs_bone(int b,
                    float w,
                    vec3 co,
                    inout vec4 dq_sum_quat,
                    inout vec4 dq_sum_trans,
                    inout mat4 dq_sum_scale,
                    inout float dq_sum_scale_weight,
                    inout float total)
{
  if ((bone_meta[b].w & 1) != 0) {
    w *= distfactor_to_bone(co, b);
  }
  if (w > 0.0) {
    accumulate_bone_dq(b, co, w, dq_sum_quat, dq_sum_trans, dq_sum_scale, dq_sum_scale_weight);
    total += w;
  }
}

vec4 skin_pos_object(int v_idx, vec4 src_pos) {
  vec3 co = (xforms[0] * src_pos).xyz;

  vec4  dq_sum_quat         = vec4(0.0);
  vec4  dq_sum_trans        = vec4(0.0);
  mat4  dq_sum_scale        = mat4(0.0);
  float dq_sum_scale_weight = 0.0;
  float total               = 0.0;
  bool  deformed            = false;

  if ((u_deform_flags & 1) != 0) {
    if ((u_deform_flags & 8) != 0) {
      int wb = v_idx * 4;
      float w0 = in_wgt[wb + 0];
      if (w0 > 0.0) {
        deformed = true;
        uint p0 = uint(in_idx[v_idx * 2 + 0]);
        accum_dqs_bone(int(p0 & 0xFFFFu), w0, co, dq_sum_quat, dq_sum_trans, dq_sum_scale, dq_sum_scale_weight, total);

        float w1 = in_wgt[wb + 1];
        if (w1 > 0.0) {
          accum_dqs_bone(int(p0 >> 16), w1, co, dq_sum_quat, dq_sum_trans, dq_sum_scale, dq_sum_scale_weight, total);

          float w2 = in_wgt[wb + 2];
          if (w2 > 0.0) {
            uint p1 = uint(in_idx[v_idx * 2 + 1]);
            accum_dqs_bone(int(p1 & 0xFFFFu), w2, co, dq_sum_quat, dq_sum_trans, dq_sum_scale, dq_sum_scale_weight, total);

            float w3 = in_wgt[wb + 3];
            if (w3 > 0.0) {
              accum_dqs_bone(int(p1 >> 16), w3, co, dq_sum_quat, dq_sum_trans, dq_sum_scale, dq_sum_scale_weight, total);
            }
          }
        }
      }
    }
    else {
      int start_idx       = in_offsets[v_idx];
      int end_idx         = in_offsets[v_idx + 1];
      int influence_count = end_idx - start_idx;
      if (influence_count > 0) {
        deformed = true;
        for (int i = 0; i < influence_count; ++i) {
          int idx = start_idx + i;
          accum_dqs_bone(in_idx[idx], in_wgt[idx], co, dq_sum_quat, dq_sum_trans, dq_sum_scale, dq_sum_scale_weight, total);
        }
      }
    }
  }

  if (!deformed && (u_deform_flags & 2) != 0) {
    for (int b = 0; b < u_bone_count; ++b) {
      float b_wgt = bone_scalar[b].z;
      if (b_wgt == 0.0) {
        continue;
      }
      float fac = distfactor_to_bone(co, b);
      float w = fac * b_wgt;
      if (w > 0.0) {
        accumulate_bone_dq(b, co, w, dq_sum_quat, dq_sum_trans, dq_sum_scale, dq_sum_scale_weight);
        total += w;
      }
    }
  }

  if (total <= CONTRIB_THRESHOLD) {
    return vec4(co, 1.0);
  }

  normalize_dq(dq_sum_quat, dq_sum_trans, dq_sum_scale, dq_sum_scale_weight, total);
  vec3 result = mul_v3_dq(co, dq_sum_quat, dq_sum_trans, dq_sum_scale, dq_sum_scale_weight);
  return vec4(result, 1.0);
}

void main() {
  uint v = gl_GlobalInvocationID.x;
  if (v >= skinned_vert_positions_out.length()) {
    return;
  }

  float modifier_weight = 1.0;
  if (vgroup_weights.length() > 0 && v < vgroup_weights.length()) {
    modifier_weight = vgroup_weights[v];
  }

  if (modifier_weight < 1e-6) {
    skinned_vert_positions_out[v] = skinned_vert_positions_in[v];
    return;
  }

  bool use_multi = (u_deform_flags & 4) != 0;
  vec4 src_pos = use_multi ? prev_vert_positions_in[v] : skinned_vert_positions_in[v];
  vec4 skinned_arm = skin_pos_object(int(v), src_pos);
  vec4 skinned_obj = xforms[1] * skinned_arm;

  if (use_multi) {
    skinned_vert_positions_out[v] = mix(skinned_vert_positions_in[v], skinned_obj, modifier_weight);
  }
  else {
    vec4 rest_arm = xforms[0] * src_pos;
    skinned_vert_positions_out[v] = xforms[1] * mix(rest_arm, skinned_arm, modifier_weight);
  }
}
)GLSL";

/* ============================================================================
 * B-BONE & ENVELOPE HELPER FUNCTIONS
 * ============================================================================ */

namespace {

/* Pack column-major 4x4 affine matrix into 3 row-major vec4s (3x4 = 48 bytes) */
static inline void pack_mat4_to_3x4_rows(float dst[12], const float mat[4][4])
{
  dst[0] = mat[0][0];
  dst[1] = mat[1][0];
  dst[2] = mat[2][0];
  dst[3] = mat[3][0];

  dst[4] = mat[0][1];
  dst[5] = mat[1][1];
  dst[6] = mat[2][1];
  dst[7] = mat[3][1];

  dst[8] = mat[0][2];
  dst[9] = mat[1][2];
  dst[10] = mat[2][2];
  dst[11] = mat[3][2];
}

/* Compute hash of B-Bone configuration (segment counts + curved mapping state) */
static uint32_t compute_bbone_config_hash(Object *arm_ob)
{
  if (!arm_ob || !arm_ob->pose) {
    return 0;
  }

  uint32_t hash = 0;
  bArmature *armature = id_cast<bArmature *>(arm_ob->data);
  for (bPoseChannel *pchan = arm_ob->pose->chanbase.first(); pchan; pchan = pchan->next) {
    Bone *bone = pchan->bone_get(*armature);
    if (!(bone->flag & BONE_NO_DEFORM)) {
      hash = BLI_hash_int_2d(hash, bone->segments);
      const int has_curved = (bone->segments > 1 && pchan->runtime.bbone_segments == bone->segments &&
                              pchan->runtime.bbone_segment_boundaries != nullptr) ?
                                 1 :
                                 0;
      hash = BLI_hash_int_2d(hash, has_curved);
    }
  }
  return hash;
}

/* Compute B-Bone segment offsets for LBS, DQS, and curved boundary planes */
static void compute_bbone_segment_info(Object *arm_ob,
                                       int bone_count,
                                       std::vector<int> &out_segment_counts,
                                       std::vector<int> &out_offsets_lbs,
                                       std::vector<int> &out_offsets_dqs,
                                       std::vector<int> &out_curved_offsets,
                                       int &out_total_lbs,
                                       int &out_total_dqs,
                                       int &out_total_curved_boundaries)
{
  out_segment_counts.resize(bone_count);
  out_offsets_lbs.resize(bone_count);
  out_offsets_dqs.resize(bone_count);
  out_curved_offsets.resize(bone_count);

  out_total_lbs = 0;
  out_total_dqs = 0;
  out_total_curved_boundaries = 0;

  bArmature *armature = id_cast<bArmature *>(arm_ob->data);
  int bi = 0;
  for (bPoseChannel *pchan = arm_ob->pose->chanbase.first(); pchan; pchan = pchan->next) {
    Bone *bone = pchan->bone_get(*armature);
    if (bone->flag & BONE_NO_DEFORM) {
      continue;
    }

    const int segments = bone->segments;
    out_segment_counts[bi] = segments;

    out_offsets_lbs[bi] = out_total_lbs;
    out_total_lbs += (segments > 1) ? (segments + 2) : 1;

    out_offsets_dqs[bi] = out_total_dqs;
    out_total_dqs += (segments > 1) ? (segments + 1) : 1;

    if (segments > 1 && pchan->runtime.bbone_segments == segments &&
        pchan->runtime.bbone_segment_boundaries != nullptr)
    {
      out_curved_offsets[bi] = out_total_curved_boundaries;
      out_total_curved_boundaries += (segments + 1);
    }
    else {
      out_curved_offsets[bi] = -1;
    }

    bi++;
  }
}

/* Ensure & upload static rest-pose per-bone metadata, scalars, envelopes, and curved boundaries.
 * Because all four buffers are rest-pose static, each is uploaded ONCE upon creation (or after
 * invalidation when B-Bone config / pipeline hash changes), avoiding redundant per-frame DMA. */
static void ensure_static_bone_common_data(Object *eval_arm_ob,
                                           int bone_count,
                                           const std::vector<int> &segment_counts,
                                           const std::vector<int> &pose_offsets,
                                           const std::vector<int> &curved_offsets,
                                           int total_curved_boundaries,
                                           Mesh *mesh_owner,
                                           Object *deformed_eval,
                                           const std::string &key_bone_meta,
                                           const std::string &key_bone_scalar,
                                           const std::string &key_bbone_boundaries,
                                           const std::string &key_bone_env)
{
  gpu::StorageBuf *ssbo_meta = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner, key_bone_meta);
  gpu::StorageBuf *ssbo_scalar = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner, key_bone_scalar);
  gpu::StorageBuf *ssbo_bnds = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner,
                                                                   key_bbone_boundaries);
  gpu::StorageBuf *ssbo_env = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner, key_bone_env);

  const bool need_meta = (ssbo_meta == nullptr);
  const bool need_scalar = (ssbo_scalar == nullptr);
  const bool need_bnds = (ssbo_bnds == nullptr);
  const bool need_env = (ssbo_env == nullptr);

  if (!need_meta && !need_scalar && !need_bnds && !need_env) {
    return;
  }

  const int safe_bones = std::max(bone_count, 1);
  const int safe_bnds = std::max(total_curved_boundaries, 1);

  if (need_meta) {
    ssbo_meta = bke::BKE_mesh_gpu_internal_ssbo_ensure(
        mesh_owner, deformed_eval, key_bone_meta, sizeof(int) * 4 * safe_bones);
  }
  if (need_scalar) {
    ssbo_scalar = bke::BKE_mesh_gpu_internal_ssbo_ensure(
        mesh_owner, deformed_eval, key_bone_scalar, sizeof(float) * 4 * safe_bones);
  }
  if (need_bnds) {
    ssbo_bnds = bke::BKE_mesh_gpu_internal_ssbo_ensure(
        mesh_owner, deformed_eval, key_bbone_boundaries, sizeof(float) * 8 * safe_bnds);
  }
  if (need_env) {
    ssbo_env = bke::BKE_mesh_gpu_internal_ssbo_ensure(
        mesh_owner, deformed_eval, key_bone_env, sizeof(float) * 8 * safe_bones);
  }

  std::vector<int> meta_data(need_meta ? size_t(safe_bones) * 4 : 0, 0);
  std::vector<float> scalar_data(need_scalar ? size_t(safe_bones) * 4 : 0, 0.0f);
  std::vector<float> bnd_data(need_bnds ? size_t(safe_bnds) * 8 : 0, 0.0f);
  std::vector<float> env_data(need_env ? size_t(safe_bones) * 8 : 0, 0.0f);

  bArmature *armature = id_cast<bArmature *>(eval_arm_ob->data);
  int bi = 0;
  for (bPoseChannel *pchan = eval_arm_ob->pose->chanbase.first(); pchan; pchan = pchan->next) {
    Bone *bone = pchan->bone_get(*armature);
    if (bone->flag & BONE_NO_DEFORM) {
      continue;
    }

    const int segments = segment_counts[bi];
    const int curved_off = curved_offsets[bi];

    if (need_meta) {
      const int bflags = (bone->flag & BONE_MULT_VG_ENV) ? 1 : 0;
      meta_data[bi * 4 + 0] = segments;
      meta_data[bi * 4 + 1] = pose_offsets[bi];
      meta_data[bi * 4 + 2] = curved_off;
      meta_data[bi * 4 + 3] = bflags;
    }
    if (need_scalar) {
      scalar_data[bi * 4 + 0] = bone->length;
      scalar_data[bi * 4 + 1] = (curved_off >= 0) ? pchan->runtime.bbone_arc_length_reciprocal :
                                                    0.0f;
      scalar_data[bi * 4 + 2] = bone->weight;
      scalar_data[bi * 4 + 3] = bone->dist;
    }
    if (need_env) {
      env_data[bi * 8 + 0] = bone->arm_head[0];
      env_data[bi * 8 + 1] = bone->arm_head[1];
      env_data[bi * 8 + 2] = bone->arm_head[2];
      env_data[bi * 8 + 3] = bone->rad_head;
      env_data[bi * 8 + 4] = bone->arm_tail[0];
      env_data[bi * 8 + 5] = bone->arm_tail[1];
      env_data[bi * 8 + 6] = bone->arm_tail[2];
      env_data[bi * 8 + 7] = bone->rad_tail;
    }
    if (need_bnds && curved_off >= 0 && pchan->runtime.bbone_segment_boundaries != nullptr &&
        pchan->runtime.bbone_segments == segments)
    {
      for (int s = 0; s <= segments; ++s) {
        const bPoseChannel_BBoneSegmentBoundary &b = pchan->runtime.bbone_segment_boundaries[s];
        const size_t base = size_t(curved_off + s) * 8;
        bnd_data[base + 0] = b.plane_normal[0];
        bnd_data[base + 1] = b.plane_normal[1];
        bnd_data[base + 2] = b.plane_normal[2];
        bnd_data[base + 3] = b.plane_offset;
        bnd_data[base + 4] = b.depth_scale;
        bnd_data[base + 5] = 0.0f;
        bnd_data[base + 6] = 0.0f;
        bnd_data[base + 7] = 0.0f;
      }
    }

    bi++;
  }

  if (need_meta && ssbo_meta) {
    GPU_storagebuf_update(ssbo_meta, meta_data.data());
  }
  if (need_scalar && ssbo_scalar) {
    GPU_storagebuf_update(ssbo_scalar, scalar_data.data());
  }
  if (need_bnds && ssbo_bnds) {
    GPU_storagebuf_update(ssbo_bnds, bnd_data.data());
  }
  if (need_env && ssbo_env) {
    GPU_storagebuf_update(ssbo_env, env_data.data());
  }
}

/* Upload packed 3x4 affine bone matrices for LBS (48 bytes/segment instead of 64) */
static void upload_bone_matrices_lbs_3x4(Object *eval_arm_ob,
                                         int total_segments,
                                         const std::vector<int> &segment_counts,
                                         std::vector<float> &scratch_rows,
                                         Mesh *mesh_owner,
                                         Object *deformed_eval,
                                         const std::string &key_matrices)
{
  const int safe_segs = std::max(total_segments, 1);
  gpu::StorageBuf *ssbo_mat = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner, key_matrices);
  if (!ssbo_mat) {
    ssbo_mat = bke::BKE_mesh_gpu_internal_ssbo_ensure(
        mesh_owner, deformed_eval, key_matrices, sizeof(float) * 12 * safe_segs);
  }

  if (!ssbo_mat) {
    return;
  }

  scratch_rows.resize(size_t(safe_segs) * 12);
  bArmature *armature = id_cast<bArmature *>(eval_arm_ob->data);
  int bi = 0;
  int mat_idx = 0;
  for (bPoseChannel *pchan = eval_arm_ob->pose->chanbase.first(); pchan; pchan = pchan->next) {
    Bone *bone = pchan->bone_get(*armature);
    if (bone->flag & BONE_NO_DEFORM) {
      continue;
    }

    const int segments = segment_counts[bi];

    if (segments > 1 && pchan->runtime.bbone_segments == segments &&
        pchan->runtime.bbone_deform_mats)
    {
      for (int seg = 0; seg < segments + 2; seg++) {
        pack_mat4_to_3x4_rows(&scratch_rows[mat_idx * 12],
                              pchan->runtime.bbone_deform_mats[seg].mat);
        mat_idx++;
      }
    }
    else if (segments > 1) {
      float identity[4][4];
      unit_m4(identity);
      pack_mat4_to_3x4_rows(&scratch_rows[mat_idx * 12], identity);
      mat_idx++;
      for (int seg = 1; seg < segments + 2; seg++) {
        pack_mat4_to_3x4_rows(&scratch_rows[mat_idx * 12], pchan->chan_mat);
        mat_idx++;
      }
    }
    else {
      pack_mat4_to_3x4_rows(&scratch_rows[mat_idx * 12], pchan->chan_mat);
      mat_idx++;
    }

    bi++;
  }

  GPU_storagebuf_update(ssbo_mat, scratch_rows.data());
}

/* Upload only row 1 of mats[0] (16 bytes/bone vs 64 bytes/bone) for DQS straight mapping */
static void upload_bbone_space_rows_dqs(Object *eval_arm_ob,
                                        int bone_count,
                                        const std::vector<int> &segment_counts,
                                        std::vector<float> &scratch_rows,
                                        Mesh *mesh_owner,
                                        Object *deformed_eval,
                                        const std::string &key_space_row)
{
  const int safe_bones = std::max(bone_count, 1);
  gpu::StorageBuf *ssbo_space = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner, key_space_row);
  if (!ssbo_space) {
    ssbo_space = bke::BKE_mesh_gpu_internal_ssbo_ensure(
        mesh_owner, deformed_eval, key_space_row, sizeof(float) * 4 * safe_bones);
  }
  if (!ssbo_space) {
    return;
  }

  scratch_rows.resize(size_t(safe_bones) * 4);
  bArmature *armature = id_cast<bArmature *>(eval_arm_ob->data);
  int bi = 0;
  for (bPoseChannel *pchan = eval_arm_ob->pose->chanbase.first(); pchan; pchan = pchan->next) {
    Bone *bone = pchan->bone_get(*armature);
    if (bone->flag & BONE_NO_DEFORM) {
      continue;
    }

    const int segments = segment_counts[bi];
    if (segments > 1 && pchan->runtime.bbone_segments == segments &&
        pchan->runtime.bbone_deform_mats)
    {
      const float (*m)[4] = pchan->runtime.bbone_deform_mats[0].mat;
      scratch_rows[bi * 4 + 0] = m[0][1];
      scratch_rows[bi * 4 + 1] = m[1][1];
      scratch_rows[bi * 4 + 2] = m[2][1];
      scratch_rows[bi * 4 + 3] = m[3][1];
    }
    else {
      scratch_rows[bi * 4 + 0] = 0.0f;
      scratch_rows[bi * 4 + 1] = 1.0f;
      scratch_rows[bi * 4 + 2] = 0.0f;
      scratch_rows[bi * 4 + 3] = 0.0f;
    }

    bi++;
  }

  GPU_storagebuf_update(ssbo_space, scratch_rows.data());
}

/* Upload packed dual quaternions for DQS using persistent scratch buffers */
static void upload_bone_dual_quats_dqs(Object *eval_arm_ob,
                                       int total_segments,
                                       const std::vector<int> &segment_counts,
                                       std::vector<float> &scratch_qt,
                                       std::vector<float> &scratch_scales,
                                       std::vector<float> &scratch_scale_weights,
                                       Mesh *mesh_owner,
                                       Object *deformed_eval,
                                       const std::string &key_qt,
                                       const std::string &key_scale,
                                       const std::string &key_scale_weight)
{
  const int safe_segs = std::max(total_segments, 1);

  gpu::StorageBuf *ssbo_qt = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner, key_qt);
  if (!ssbo_qt) {
    ssbo_qt = bke::BKE_mesh_gpu_internal_ssbo_ensure(
        mesh_owner, deformed_eval, key_qt, sizeof(float) * 8 * safe_segs);
  }

  gpu::StorageBuf *ssbo_scale = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner, key_scale);
  if (!ssbo_scale) {
    ssbo_scale = bke::BKE_mesh_gpu_internal_ssbo_ensure(
        mesh_owner, deformed_eval, key_scale, sizeof(float) * 16 * safe_segs);
  }

  gpu::StorageBuf *ssbo_scale_weight = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner,
                                                                           key_scale_weight);
  if (!ssbo_scale_weight) {
    ssbo_scale_weight = bke::BKE_mesh_gpu_internal_ssbo_ensure(
        mesh_owner, deformed_eval, key_scale_weight, sizeof(float) * safe_segs);
  }

  if (ssbo_qt && ssbo_scale && ssbo_scale_weight) {
    scratch_qt.resize(size_t(safe_segs) * 8);
    scratch_scales.resize(size_t(safe_segs) * 16);
    scratch_scale_weights.resize(size_t(safe_segs));

    auto write_dq = [&](int idx, const DualQuat &dq) {
      scratch_qt[idx * 8 + 0] = dq.quat[0];
      scratch_qt[idx * 8 + 1] = dq.quat[1];
      scratch_qt[idx * 8 + 2] = dq.quat[2];
      scratch_qt[idx * 8 + 3] = dq.quat[3];
      scratch_qt[idx * 8 + 4] = dq.trans[0];
      scratch_qt[idx * 8 + 5] = dq.trans[1];
      scratch_qt[idx * 8 + 6] = dq.trans[2];
      scratch_qt[idx * 8 + 7] = dq.trans[3];
      memcpy(&scratch_scales[idx * 16], dq.scale, sizeof(float) * 16);
      scratch_scale_weights[idx] = dq.scale_weight;
    };

    bArmature *armature = id_cast<bArmature *>(eval_arm_ob->data);
    int bi = 0;
    int dq_idx = 0;
    for (bPoseChannel *pchan = eval_arm_ob->pose->chanbase.first(); pchan; pchan = pchan->next) {
      Bone *bone = pchan->bone_get(*armature);
      if (bone->flag & BONE_NO_DEFORM) {
        continue;
      }

      const int segments = segment_counts[bi];

      if (segments > 1 && pchan->runtime.bbone_segments == segments &&
          pchan->runtime.bbone_dual_quats)
      {
        for (int seg = 0; seg < segments + 1; seg++) {
          write_dq(dq_idx++, pchan->runtime.bbone_dual_quats[seg]);
        }
      }
      else {
        DualQuat local_dq;
        mat4_to_dquat(&local_dq, bone->arm_mat, pchan->chan_mat);

        const int count = (segments > 1) ? (segments + 1) : 1;
        for (int seg = 0; seg < count; seg++) {
          write_dq(dq_idx++, local_dq);
        }
      }

      bi++;
    }

    GPU_storagebuf_update(ssbo_qt, scratch_qt.data());
    GPU_storagebuf_update(ssbo_scale, scratch_scales.data());
    GPU_storagebuf_update(ssbo_scale_weight, scratch_scale_weights.data());
  }
}

}  // namespace

/* ============================================================================
 * ARMATURE SKINNING MANAGER IMPLEMENTATION
 * ============================================================================ */

ArmatureSkinningManager &ArmatureSkinningManager::instance()
{
  static ArmatureSkinningManager manager;
  return manager;
}

ArmatureSkinningManager::ArmatureSkinningManager() : impl_(new Impl()) {}
ArmatureSkinningManager::~ArmatureSkinningManager() {}

/* Compute a hash of the Armature deformation state to detect changes */
uint32_t ArmatureSkinningManager::compute_armature_hash(const Mesh *mesh_orig,
                                                        const ArmatureModifierData *amd)
{
  if (!mesh_orig || !amd) {
    return 0;
  }

  uint32_t hash = 0;
  hash = BLI_hash_int_2d(hash, mesh_orig->verts_num);

  if (amd->object) {
    hash = BLI_hash_int_2d(hash, (int)(intptr_t)amd->object);
  }

  /* Hash deform flags except ARM_DEF_QUATERNION (so LBS/DQS toggle stays instant) */
  const uint32_t static_flags = uint32_t(amd->deformflag) & ~uint32_t(ARM_DEF_QUATERNION);
  hash = BLI_hash_int_2d(hash, static_flags);
  hash = BLI_hash_int_2d(hash, uint32_t(amd->multi != 0 ? 1 : 0));

  if (amd->defgrp_name[0] != '\0') {
    hash = BLI_hash_int_2d(hash, BLI_hash_string(amd->defgrp_name));
  }

  blender::Span<MDeformVert> dverts = mesh_orig->deform_verts();
  hash = BLI_hash_int_2d(hash, uint32_t(reinterpret_cast<uintptr_t>(dverts.data())));

  return hash;
}

void ArmatureSkinningManager::ensure_static_resources(const ArmatureModifierData *amd,
                                                      Object *arm_ob,
                                                      Object *deformed_ob,
                                                      Mesh *orig_mesh,
                                                      uint32_t pipeline_hash)
{
  (void)deformed_ob;
  if (!orig_mesh || !amd || !arm_ob) {
    return;
  }

  Impl::MeshModifierKey key{orig_mesh, uint32_t(amd->modifier.persistent_uid)};
  Impl::MeshStaticData &msd = impl_->static_map.lookup_or_add_default(key);

  const bool first_time = (msd.last_verified_hash == 0);
  const bool hash_changed = (pipeline_hash != msd.last_verified_hash);

  if (!first_time && !hash_changed) {
    return;
  }

  msd.last_verified_hash = pipeline_hash;

  const int verts_num = orig_mesh->verts_num;
  msd.verts_num = verts_num;
  msd.bones = 0;
  msd.use_fixed4 = false;
  msd.bone_segment_counts.clear();
  msd.bone_segment_offsets_lbs.clear();
  msd.bone_segment_offsets_dqs.clear();
  msd.bone_curved_offsets.clear();
  msd.total_segments_lbs = 0;
  msd.total_segments_dqs = 0;
  msd.total_curved_boundaries = 0;
  msd.bbone_config_hash = 0;

  msd.in_influence_offsets.clear();
  msd.in_indices.clear();
  msd.in_weights.clear();

  /* Build group name -> bone index map from armature pose. */
  Map<std::string, int> bone_name_to_index;
  int deform_bone_count = 0;
  if (arm_ob && arm_ob->pose) {
    bArmature *armature = id_cast<bArmature *>(arm_ob->data);
    for (bPoseChannel *pchan = arm_ob->pose->chanbase.first(); pchan; pchan = pchan->next) {
      Bone *bone = pchan->bone_get(*armature);
      if (!(bone->flag & BONE_NO_DEFORM)) {
        bone_name_to_index.add_new(pchan->name, deform_bone_count++);
      }
    }
  }

  /* Map mesh vertex group index directly to deform bone index (-1 if not a deform bone)
   * to avoid O(verts * groups) string lookups! */
  std::vector<int> vgroup_to_bone;
  const ListBaseT<bDeformGroup> *defbase = BKE_id_defgroup_list_get(&orig_mesh->id);
  if (defbase) {
    for (const bDeformGroup *dg = defbase->first(); dg; dg = dg->next) {
      if (auto *it = bone_name_to_index.lookup_ptr(dg->name)) {
        vgroup_to_bone.push_back(*it);
      }
      else {
        vgroup_to_bone.push_back(-1);
      }
    }
  }

  blender::Span<MDeformVert> dverts = orig_mesh->deform_verts();
  const int vgroup_count = int(vgroup_to_bone.size());

  if (dverts.is_empty()) {
    msd.in_influence_offsets.assign(verts_num + 1, 0);
    msd.use_fixed4 = false;
  }
  else {
    /* Pass 1: count influences per vertex and detect max influences for Fixed4 fast-path */
    msd.in_influence_offsets.resize(verts_num + 1, 0);
    int total_influences = 0;
    int max_inf_per_vert = 0;

    for (int v = 0; v < verts_num; ++v) {
      msd.in_influence_offsets[v] = total_influences;
      const MDeformVert &dvert = dverts[v];
      int v_inf_count = 0;
      for (int j = 0; j < dvert.totweight; ++j) {
        const int def_nr = dvert.dw[j].def_nr;
        if (def_nr >= 0 && def_nr < vgroup_count && vgroup_to_bone[def_nr] != -1 &&
            dvert.dw[j].weight > 0.0f)
        {
          v_inf_count++;
        }
      }
      total_influences += v_inf_count;
      if (v_inf_count > max_inf_per_vert) {
        max_inf_per_vert = v_inf_count;
      }
    }
    msd.in_influence_offsets[verts_num] = total_influences;

    /* Use packed Fixed4 layout whenever max influences <= 4, at least 1 influence exists,
     * and bone count fits in uint16. Zero indirection and coalesced GPU loads! */
    msd.use_fixed4 = (total_influences > 0) && (max_inf_per_vert <= 4) &&
                     (deform_bone_count <= 65535);

    struct Influence {
      int bone_idx;
      float weight;
    };

    if (msd.use_fixed4) {
      msd.in_indices.assign(size_t(verts_num) * 2, 0);
      msd.in_weights.assign(size_t(verts_num) * 4, 0.0f);

      for (int v = 0; v < verts_num; ++v) {
        const MDeformVert &dvert = dverts[v];
        Influence infs[4];
        int count = 0;
        for (int j = 0; j < dvert.totweight; ++j) {
          const int def_nr = dvert.dw[j].def_nr;
          if (def_nr >= 0 && def_nr < vgroup_count) {
            const int b = vgroup_to_bone[def_nr];
            const float w = dvert.dw[j].weight;
            if (b != -1 && w > 0.0f) {
              /* Merge duplicate bone entry if present */
              bool merged = false;
              for (int k = 0; k < count; ++k) {
                if (infs[k].bone_idx == b) {
                  infs[k].weight += w;
                  merged = true;
                  break;
                }
              }
              if (!merged && count < 4) {
                infs[count++] = {b, w};
              }
            }
          }
        }

        /* Sort descending by weight so early-exit on w == 0.0 skips empty slots */
        for (int a = 0; a < count; ++a) {
          for (int b = a + 1; b < count; ++b) {
            if (infs[b].weight > infs[a].weight) {
              std::swap(infs[a], infs[b]);
            }
          }
        }

        uint32_t b0 = (count > 0) ? uint32_t(infs[0].bone_idx) : 0u;
        uint32_t b1 = (count > 1) ? uint32_t(infs[1].bone_idx) : 0u;
        uint32_t b2 = (count > 2) ? uint32_t(infs[2].bone_idx) : 0u;
        uint32_t b3 = (count > 3) ? uint32_t(infs[3].bone_idx) : 0u;

        msd.in_indices[size_t(v) * 2 + 0] = int((b0 & 0xFFFFu) | ((b1 & 0xFFFFu) << 16));
        msd.in_indices[size_t(v) * 2 + 1] = int((b2 & 0xFFFFu) | ((b3 & 0xFFFFu) << 16));
        for (int k = 0; k < count; ++k) {
          msd.in_weights[size_t(v) * 4 + k] = infs[k].weight;
        }
      }
      /* Offsets array not needed in Fixed4 mode; keep minimal 1-element dummy */
      msd.in_influence_offsets.assign(1, 0);
    }
    else {
      /* General CSR path: unlimited influences per vertex */
      msd.in_indices.resize(total_influences);
      msd.in_weights.resize(total_influences);

      int influence_idx = 0;
      std::vector<Influence> influences;
      for (int v = 0; v < verts_num; ++v) {
        msd.in_influence_offsets[v] = influence_idx;
        const MDeformVert &dvert = dverts[v];
        influences.clear();

        for (int j = 0; j < dvert.totweight; ++j) {
          const int def_nr = dvert.dw[j].def_nr;
          if (def_nr >= 0 && def_nr < vgroup_count) {
            const int b = vgroup_to_bone[def_nr];
            const float w = dvert.dw[j].weight;
            if (b != -1 && w > 0.0f) {
              bool merged = false;
              for (auto &inf : influences) {
                if (inf.bone_idx == b) {
                  inf.weight += w;
                  merged = true;
                  break;
                }
              }
              if (!merged) {
                influences.push_back({b, w});
              }
            }
          }
        }

        std::sort(influences.begin(), influences.end(), [](const Influence &a, const Influence &b) {
          return a.weight > b.weight;
        });

        for (const auto &inf : influences) {
          msd.in_indices[influence_idx] = inf.bone_idx;
          msd.in_weights[influence_idx] = inf.weight;
          influence_idx++;
        }
      }
      msd.in_influence_offsets[verts_num] = influence_idx;
      msd.in_indices.resize(influence_idx);
      msd.in_weights.resize(influence_idx);
    }
  }

  msd.arm = arm_ob;
  msd.deformed = deformed_ob;

  /* Extract modifier vertex group mask weights, applying ARM_DEF_INVERT_VGROUP. */
  msd.vgroup_weights.clear();
  const bool invert_vgroup = (amd->deformflag & ARM_DEF_INVERT_VGROUP) != 0;
  if (amd->defgrp_name[0] != '\0') {
    const int defgrp_index = BKE_id_defgroup_name_index(&orig_mesh->id, amd->defgrp_name);
    if (defgrp_index != -1 && !dverts.is_empty()) {
      msd.vgroup_weights.resize(orig_mesh->verts_num, invert_vgroup ? 1.0f : 0.0f);
      for (int v = 0; v < orig_mesh->verts_num; ++v) {
        const float w = BKE_defvert_find_weight(&dverts[v], defgrp_index);
        msd.vgroup_weights[v] = invert_vgroup ? (1.0f - w) : w;
      }
    }
  }
}

gpu::StorageBuf *ArmatureSkinningManager::dispatch_skinning(
    const ArmatureModifierData *amd,
    Depsgraph * /*depsgraph*/,
    Object *eval_armature_ob,
    Object *deformed_eval,
    MeshBatchCache *cache,
    gpu::StorageBuf *ssbo_in,
    gpu::StorageBuf *ssbo_prev_in)
{
  if (!amd || !eval_armature_ob || !eval_armature_ob->pose || !ssbo_in) {
    return nullptr;
  }

  Mesh *mesh_owner = (cache && cache->mesh_owner) ? cache->mesh_owner : nullptr;
  if (!mesh_owner) {
    return nullptr;
  }

  Impl::MeshModifierKey key{mesh_owner, uint32_t(amd->modifier.persistent_uid)};
  Impl::MeshStaticData *msd_ptr = impl_->static_map.lookup_ptr(key);
  if (!msd_ptr) {
    return nullptr;
  }
  Impl::MeshStaticData &msd = *msd_ptr;

  const bool use_dual_quaternions = (amd->deformflag & ARM_DEF_QUATERNION) != 0;
  const bool use_vgroups = (amd->deformflag & ARM_DEF_VGROUP) != 0;
  const bool use_envelopes = (amd->deformflag & ARM_DEF_ENVELOPE) != 0;
  const bool use_multi = (amd->multi != 0) && (ssbo_prev_in != nullptr);

  const std::string key_prefix = "armature_" + std::to_string(key.hash()) + "_";

  const std::string key_in_idx = key_prefix + "in_idx";
  const std::string key_in_wgt = key_prefix + "in_wgt";
  const std::string key_in_offsets = key_prefix + "in_offsets";
  const std::string key_xforms = key_prefix + "xforms";
  const std::string key_vgroup = key_prefix + "vgroup_weights";
  const std::string key_bone_meta = key_prefix +
                                    (use_dual_quaternions ? "bone_meta_dqs" : "bone_meta_lbs");
  const std::string key_bone_scalar = key_prefix + "bone_scalar";
  const std::string key_bbone_boundaries = key_prefix + "bbone_boundaries";
  const std::string key_bone_env = key_prefix + "bone_env";

  /* Compute premat (target_to_armature) and postmat (armature_to_target) */
  float xforms[32];
  float premat[4][4], postmat[4][4], obinv[4][4];
  invert_m4_m4(obinv, deformed_eval->object_to_world().ptr());
  mul_m4_m4m4(postmat, obinv, eval_armature_ob->object_to_world().ptr());
  invert_m4_m4(premat, postmat);
  memcpy(&xforms[0], &premat[0][0], sizeof(float) * 16);
  memcpy(&xforms[16], &postmat[0][0], sizeof(float) * 16);

  /* Ensure/upload per-mesh influence SSBOs (always >= 1 element for Vulkan/GL safety) */
  gpu::StorageBuf *ssbo_in_offsets = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner,
                                                                         key_in_offsets);
  if (!ssbo_in_offsets) {
    const size_t count = std::max<size_t>(msd.in_influence_offsets.size(), 1);
    ssbo_in_offsets = bke::BKE_mesh_gpu_internal_ssbo_ensure(
        mesh_owner, deformed_eval, key_in_offsets, sizeof(int) * count);
    if (!ssbo_in_offsets) {
      return nullptr;
    }
    if (!msd.in_influence_offsets.empty()) {
      GPU_storagebuf_update(ssbo_in_offsets, msd.in_influence_offsets.data());
    }
  }

  gpu::StorageBuf *ssbo_in_idx = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner, key_in_idx);
  if (!ssbo_in_idx) {
    const size_t count = std::max<size_t>(msd.in_indices.size(), 1);
    ssbo_in_idx = bke::BKE_mesh_gpu_internal_ssbo_ensure(
        mesh_owner, deformed_eval, key_in_idx, sizeof(int) * count);
    if (!ssbo_in_idx) {
      return nullptr;
    }
    if (!msd.in_indices.empty()) {
      GPU_storagebuf_update(ssbo_in_idx, msd.in_indices.data());
    }
  }

  gpu::StorageBuf *ssbo_in_wgt = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner, key_in_wgt);
  if (!ssbo_in_wgt) {
    const size_t count = std::max<size_t>(msd.in_weights.size(), 1);
    ssbo_in_wgt = bke::BKE_mesh_gpu_internal_ssbo_ensure(
        mesh_owner, deformed_eval, key_in_wgt, sizeof(float) * count);
    if (!ssbo_in_wgt) {
      return nullptr;
    }
    if (!msd.in_weights.empty()) {
      GPU_storagebuf_update(ssbo_in_wgt, msd.in_weights.data());
    }
  }

  gpu::StorageBuf *ssbo_vgroup = modifier_gpu_helpers::ensure_vgroup_ssbo(
      mesh_owner, deformed_eval, key_vgroup, msd.vgroup_weights, msd.verts_num);

  const std::string key_skinned_out = key_prefix + "skinned_pos_out";
  gpu::StorageBuf *ssbo_skinned_out = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner,
                                                                          key_skinned_out);
  if (!ssbo_skinned_out) {
    const size_t size_skinned = sizeof(float) * 4 * std::max(msd.verts_num, 1);
    ssbo_skinned_out = bke::BKE_mesh_gpu_internal_ssbo_ensure(
        mesh_owner, deformed_eval, key_skinned_out, size_skinned);
  }

  gpu::StorageBuf *ssbo_xforms = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner, key_xforms);
  if (!ssbo_xforms) {
    ssbo_xforms = bke::BKE_mesh_gpu_internal_ssbo_ensure(
        mesh_owner, deformed_eval, key_xforms, sizeof(float) * 32);
    if (!ssbo_xforms) {
      return nullptr;
    }
  }
  GPU_storagebuf_update(ssbo_xforms, xforms);

  /* Count deformable bones from evaluated armature if not cached */
  if (msd.bones == 0) {
    int bc = 0;
    bArmature *armature = id_cast<bArmature *>(eval_armature_ob->data);
    for (bPoseChannel *pchan = eval_armature_ob->pose->chanbase.first(); pchan;
         pchan = pchan->next)
    {
      Bone *bone = pchan->bone_get(*armature);
      if (!(bone->flag & BONE_NO_DEFORM)) {
        bc++;
      }
    }
    msd.bones = bc;
  }

  gpu::StorageBuf *ssbo_bone_dq_qt = nullptr;
  gpu::StorageBuf *ssbo_bone_dq_scale = nullptr;
  gpu::StorageBuf *ssbo_bone_dq_scale_weight = nullptr;
  gpu::StorageBuf *ssbo_bbone_space_row = nullptr;
  gpu::StorageBuf *ssbo_bone_rows_lbs = nullptr;

  if (msd.bones > 0) {
    const uint32_t current_bbone_hash = compute_bbone_config_hash(eval_armature_ob);
    if (msd.bbone_config_hash != 0 && current_bbone_hash != msd.bbone_config_hash) {
      invalidate_all(mesh_owner);
      msd.bone_segment_counts.clear();
      msd.bone_segment_offsets_lbs.clear();
      msd.bone_segment_offsets_dqs.clear();
      msd.bone_curved_offsets.clear();
      msd.total_segments_lbs = 0;
      msd.total_segments_dqs = 0;
      msd.total_curved_boundaries = 0;
      msd.bbone_config_hash = 0;
      return nullptr;
    }

    if (msd.bone_segment_counts.empty()) {
      compute_bbone_segment_info(eval_armature_ob,
                                 msd.bones,
                                 msd.bone_segment_counts,
                                 msd.bone_segment_offsets_lbs,
                                 msd.bone_segment_offsets_dqs,
                                 msd.bone_curved_offsets,
                                 msd.total_segments_lbs,
                                 msd.total_segments_dqs,
                                 msd.total_curved_boundaries);
      msd.bbone_config_hash = current_bbone_hash;
    }

    /* Static rest-pose bone metadata, scalars, curved boundaries, and envelopes (uploaded once) */
    ensure_static_bone_common_data(eval_armature_ob,
                                   msd.bones,
                                   msd.bone_segment_counts,
                                   use_dual_quaternions ? msd.bone_segment_offsets_dqs :
                                                          msd.bone_segment_offsets_lbs,
                                   msd.bone_curved_offsets,
                                   msd.total_curved_boundaries,
                                   mesh_owner,
                                   deformed_eval,
                                   key_bone_meta,
                                   key_bone_scalar,
                                   key_bbone_boundaries,
                                   key_bone_env);

    if (use_dual_quaternions) {
      const std::string key_dq_qt = key_prefix + "dq_qt";
      const std::string key_dq_scale = key_prefix + "dq_scale";
      const std::string key_dq_scale_weight = key_prefix + "dq_scale_weight";
      const std::string key_bbone_space_row = key_prefix + "dq_bbone_space_row";

      upload_bbone_space_rows_dqs(eval_armature_ob,
                                  msd.bones,
                                  msd.bone_segment_counts,
                                  msd.scratch_dqs_space_rows,
                                  mesh_owner,
                                  deformed_eval,
                                  key_bbone_space_row);

      upload_bone_dual_quats_dqs(eval_armature_ob,
                                 msd.total_segments_dqs,
                                 msd.bone_segment_counts,
                                 msd.scratch_dq_qt,
                                 msd.scratch_dq_scales,
                                 msd.scratch_dq_scale_weights,
                                 mesh_owner,
                                 deformed_eval,
                                 key_dq_qt,
                                 key_dq_scale,
                                 key_dq_scale_weight);

      ssbo_bone_dq_qt = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner, key_dq_qt);
      ssbo_bone_dq_scale = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner, key_dq_scale);
      ssbo_bone_dq_scale_weight = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner,
                                                                      key_dq_scale_weight);
      ssbo_bbone_space_row = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner, key_bbone_space_row);
    }
    else {
      const std::string key_bone_pose = key_prefix + "bone_pose_lbs_3x4";
      upload_bone_matrices_lbs_3x4(eval_armature_ob,
                                   msd.total_segments_lbs,
                                   msd.bone_segment_counts,
                                   msd.scratch_lbs_rows,
                                   mesh_owner,
                                   deformed_eval,
                                   key_bone_pose);
      ssbo_bone_rows_lbs = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner, key_bone_pose);
    }
  }
  else {
    return ssbo_in;
  }

  gpu::StorageBuf *ssbo_bone_meta = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner, key_bone_meta);
  gpu::StorageBuf *ssbo_bone_scalar = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner,
                                                                          key_bone_scalar);
  gpu::StorageBuf *ssbo_bbone_bnds = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner,
                                                                         key_bbone_boundaries);
  gpu::StorageBuf *ssbo_bone_env = bke::BKE_mesh_gpu_internal_ssbo_get(mesh_owner, key_bone_env);

  const std::string shader_key = use_dual_quaternions ? "armature_skinning_dqs_v3" :
                                                        "armature_skinning_lbs_v3";
  gpu::Shader *compute_sh = bke::BKE_mesh_gpu_internal_shader_get(mesh_owner, shader_key);
  if (!compute_sh) {
    using namespace gpu::shader;
    ShaderCreateInfo info("pyGPU_Shader");
    info.local_group_size(256, 1, 1);
    info.push_constant(Type::int_t, "u_deform_flags");
    info.push_constant(Type::int_t, "u_bone_count");

    if (use_dual_quaternions) {
      info.compute_source_generated = skin_compute_dqs_src;
      info.storage_buf(0, Qualifier::read, "vec4", "skinned_vert_positions_in[]");
      info.storage_buf(1, Qualifier::read, "int", "in_offsets[]");
      info.storage_buf(2, Qualifier::read, "int", "in_idx[]");
      info.storage_buf(3, Qualifier::read, "float", "in_wgt[]");
      info.storage_buf(4, Qualifier::read, "vec4", "bone_dq_qt[]");
      info.storage_buf(5, Qualifier::read, "mat4", "bone_dq_scale[]");
      info.storage_buf(6, Qualifier::read, "float", "bone_dq_scale_weight[]");
      info.storage_buf(7, Qualifier::read, "mat4", "xforms[]");
      info.storage_buf(8, Qualifier::read, "float", "vgroup_weights[]");
      info.storage_buf(9, Qualifier::read, "ivec4", "bone_meta[]");
      info.storage_buf(10, Qualifier::read, "vec4", "bone_scalar[]");
      info.storage_buf(11, Qualifier::read, "vec4", "bone_bbone_space_row[]");
      info.storage_buf(12, Qualifier::read, "vec4", "bbone_boundaries[]");
      info.storage_buf(13, Qualifier::read, "vec4", "bone_env[]");
      info.storage_buf(14, Qualifier::read, "vec4", "prev_vert_positions_in[]");
      info.storage_buf(15, Qualifier::write, "vec4", "skinned_vert_positions_out[]");
    }
    else {
      info.compute_source_generated = skin_compute_lbs_src;
      info.storage_buf(0, Qualifier::read, "vec4", "skinned_vert_positions_in[]");
      info.storage_buf(1, Qualifier::read, "int", "in_offsets[]");
      info.storage_buf(2, Qualifier::read, "int", "in_idx[]");
      info.storage_buf(3, Qualifier::read, "float", "in_wgt[]");
      info.storage_buf(4, Qualifier::read, "vec4", "bone_pose_rows[]");
      info.storage_buf(5, Qualifier::read, "mat4", "xforms[]");
      info.storage_buf(6, Qualifier::read, "float", "vgroup_weights[]");
      info.storage_buf(7, Qualifier::read, "ivec4", "bone_meta[]");
      info.storage_buf(8, Qualifier::read, "vec4", "bone_scalar[]");
      info.storage_buf(9, Qualifier::read, "vec4", "bbone_boundaries[]");
      info.storage_buf(10, Qualifier::read, "vec4", "bone_env[]");
      info.storage_buf(11, Qualifier::read, "vec4", "prev_vert_positions_in[]");
      info.storage_buf(15, Qualifier::write, "vec4", "skinned_vert_positions_out[]");
    }
    compute_sh = bke::BKE_mesh_gpu_internal_shader_ensure(
        mesh_owner, deformed_eval, shader_key, info);
  }

  if (!compute_sh) {
    return nullptr;
  }

  const gpu::shader::SpecializationConstants *constants = &GPU_shader_get_default_constant_state(
      compute_sh);
  GPU_shader_bind(compute_sh, constants);

  gpu::StorageBuf *ssbo_prev_bound = use_multi ? ssbo_prev_in : ssbo_in;

  if (use_dual_quaternions) {
    GPU_storagebuf_bind(ssbo_in, 0);
    GPU_storagebuf_bind(ssbo_in_offsets, 1);
    GPU_storagebuf_bind(ssbo_in_idx, 2);
    GPU_storagebuf_bind(ssbo_in_wgt, 3);
    if (ssbo_bone_dq_qt) {
      GPU_storagebuf_bind(ssbo_bone_dq_qt, 4);
    }
    if (ssbo_bone_dq_scale) {
      GPU_storagebuf_bind(ssbo_bone_dq_scale, 5);
    }
    if (ssbo_bone_dq_scale_weight) {
      GPU_storagebuf_bind(ssbo_bone_dq_scale_weight, 6);
    }
    GPU_storagebuf_bind(ssbo_xforms, 7);
    if (ssbo_vgroup) {
      GPU_storagebuf_bind(ssbo_vgroup, 8);
    }
    if (ssbo_bone_meta) {
      GPU_storagebuf_bind(ssbo_bone_meta, 9);
    }
    if (ssbo_bone_scalar) {
      GPU_storagebuf_bind(ssbo_bone_scalar, 10);
    }
    if (ssbo_bbone_space_row) {
      GPU_storagebuf_bind(ssbo_bbone_space_row, 11);
    }
    if (ssbo_bbone_bnds) {
      GPU_storagebuf_bind(ssbo_bbone_bnds, 12);
    }
    if (ssbo_bone_env) {
      GPU_storagebuf_bind(ssbo_bone_env, 13);
    }
    GPU_storagebuf_bind(ssbo_prev_bound, 14);
    if (ssbo_skinned_out) {
      GPU_storagebuf_bind(ssbo_skinned_out, 15);
    }
  }
  else {
    GPU_storagebuf_bind(ssbo_in, 0);
    GPU_storagebuf_bind(ssbo_in_offsets, 1);
    GPU_storagebuf_bind(ssbo_in_idx, 2);
    GPU_storagebuf_bind(ssbo_in_wgt, 3);
    if (ssbo_bone_rows_lbs) {
      GPU_storagebuf_bind(ssbo_bone_rows_lbs, 4);
    }
    GPU_storagebuf_bind(ssbo_xforms, 5);
    if (ssbo_vgroup) {
      GPU_storagebuf_bind(ssbo_vgroup, 6);
    }
    if (ssbo_bone_meta) {
      GPU_storagebuf_bind(ssbo_bone_meta, 7);
    }
    if (ssbo_bone_scalar) {
      GPU_storagebuf_bind(ssbo_bone_scalar, 8);
    }
    if (ssbo_bbone_bnds) {
      GPU_storagebuf_bind(ssbo_bbone_bnds, 9);
    }
    if (ssbo_bone_env) {
      GPU_storagebuf_bind(ssbo_bone_env, 10);
    }
    GPU_storagebuf_bind(ssbo_prev_bound, 11);
    if (ssbo_skinned_out) {
      GPU_storagebuf_bind(ssbo_skinned_out, 15);
    }
  }

  int deform_flags = (use_vgroups ? 1 : 0) | (use_envelopes ? 2 : 0) | (use_multi ? 4 : 0) |
                     (msd.use_fixed4 ? 8 : 0);
  int bone_count = msd.bones;
  int loc_flags = GPU_shader_get_uniform(compute_sh, "u_deform_flags");
  if (loc_flags != -1) {
    GPU_shader_uniform_int_ex(compute_sh, loc_flags, 1, 1, &deform_flags);
  }
  int loc_bones = GPU_shader_get_uniform(compute_sh, "u_bone_count");
  if (loc_bones != -1) {
    GPU_shader_uniform_int_ex(compute_sh, loc_bones, 1, 1, &bone_count);
  }

  const int group_size = 256;
  int num_groups = (msd.verts_num + group_size - 1) / group_size;
  GPU_compute_dispatch(compute_sh, num_groups, 1, 1, constants);
  GPU_memory_barrier(GPU_BARRIER_SHADER_STORAGE);
  GPU_shader_unbind();

  return ssbo_skinned_out;
}

void ArmatureSkinningManager::free_resources_for_mesh(Mesh *mesh)
{
  if (!mesh) {
    return;
  }

  Vector<Impl::MeshModifierKey> keys_to_remove;
  for (const auto &item : impl_->static_map.items()) {
    if (item.key.mesh == mesh) {
      keys_to_remove.append(item.key);
    }
  }

  for (const Impl::MeshModifierKey &key : keys_to_remove) {
    impl_->static_map.remove(key);
  }
}

void ArmatureSkinningManager::invalidate_all(Mesh *mesh)
{
  if (!mesh) {
    return;
  }

  bke::BKE_mesh_gpu_internal_resources_free_for_mesh(mesh);
}

void ArmatureSkinningManager::free_all()
{
  impl_->static_map.clear();
}

}  // namespace draw
}  // namespace blender
