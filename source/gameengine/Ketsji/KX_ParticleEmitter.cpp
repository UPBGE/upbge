/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "KX_ParticleEmitter.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>

#include "BKE_bvhutils.hh"
#include "BKE_collection.hh"
#include "BKE_mesh.hh"
#include "BLI_index_mask.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_vector.hh"
#include "BLI_task.hh"
#include "BLI_vector.hh"
#include "DNA_mesh_types.h"
#include "DNA_object_force_types.h"
#include "DNA_object_types.h"
#include "DNA_particle_types.h"

#include "CM_Message.h"
#include "KX_GameObject.h"
#include "KX_PyMath.h"
#include "PHY_IPhysicsController.h"
#include "PHY_IPhysicsEnvironment.h"

using namespace blender;

static int next_pow2_clamped(int v, int max_n)
{
  int n = 1;
  while (n < v && n < max_n) {
    n <<= 1;
  }
  return std::min(n, max_n);
}

static float3 orthogonal_tangent(const float3 &n)
{
  const float3 ref = (fabsf(n.z) < 0.9f) ? float3(0.0f, 0.0f, 1.0f) : float3(1.0f, 0.0f, 0.0f);
  const float3 t = math::cross(ref, n);
  const float len = math::length(t);
  return (len > 1e-6f) ? (t / len) : float3(1.0f, 0.0f, 0.0f);
}

KX_ParticleEmitter::KX_ParticleEmitter(KX_GameObject *owner,
                                       const Object *ob_orig,
                                       const ParticleSettings *part,
                                       int psys_index,
                                       const Mesh *eval_mesh,
                                       float scene_fps)
    : m_owner(owner),
      m_obOrig(ob_orig),
      m_part(part),
      m_psysIndex(psys_index),
      m_mode(part->game.mode),
      m_emission(part->game.emission),
      m_billboardAlign(part->game.billboard_align),
      m_collision(part->game.collision),
      m_collisionResponse(part->game.collision_response),
      m_gameFlag(part->game.flag),
      m_capacity(std::clamp(part->game.capacity > 0 ? part->game.capacity : part->totpart,
                            1,
                            PART_GAME_CAPACITY_MAX)),
      m_seed(uint32_t(part->game.seed)),
      m_rayBudget(std::max(0, part->game.ray_budget)),
      m_collisionMask(part->game.collision_mask),
      m_cullDistance(std::max(0.0f, part->game.cull_distance)),
      m_restitution(part->game.restitution),
      m_friction(part->game.friction),
      m_softFade(std::max(0.0f, part->game.soft_fade)),
      m_sphericalNormals(std::clamp(part->game.spherical_normals, 0.0f, 1.0f)),
      m_sizeOverLifeStart(std::max(0.0f, part->game.size_over_life_start)),
      m_sizeOverLifeEnd(std::max(0.0f, part->game.size_over_life_end)),
      m_angularVelocity(part->game.angular_velocity),
      m_angularVelocityRandom(std::max(0.0f, part->game.angular_velocity_random)),
      m_effectorAllWeight(part->effector_weights ? part->effector_weights->weight[PFIELD_NULL] :
                                                   1.0f),
      m_windWeight(part->effector_weights ? part->effector_weights->weight[PFIELD_WIND] : 1.0f),
      m_forceWeight(part->effector_weights ? part->effector_weights->weight[PFIELD_FORCE] : 1.0f),
      m_vortexWeight(part->effector_weights ? part->effector_weights->weight[PFIELD_VORTEX] :
                                              1.0f),
      m_turbulenceWeight(
          part->effector_weights ? part->effector_weights->weight[PFIELD_TURBULENCE] : 1.0f),
      m_dragWeight(part->effector_weights ? part->effector_weights->weight[PFIELD_DRAG] : 1.0f),
      m_effectorGroup(part->effector_weights ? part->effector_weights->group : nullptr),
      m_turbulenceStrength(std::max(0.0f, part->game.turbulence_strength)),
      m_turbulenceScale(std::max(0.01f, part->game.turbulence_scale)),
      m_trailSegments(part->game.trail_segments >= 2 ?
                          std::clamp(part->game.trail_segments, 2, 32) :
                          0),
      m_trailWidth(part->game.trail_width > 0.0f ? part->game.trail_width : 1.0f),
      m_trailMinDistance(std::max(0.0f, part->game.trail_min_distance)),
      m_trailTaper(std::clamp(part->game.trail_taper, 0.0f, 1.0f)),
      m_subEmitterOb(part->game.sub_emitter_ob),
      m_subEmitterTrigger(part->game.sub_emitter_trigger),
      m_subEmitterCount(short(std::clamp(int(part->game.sub_emitter_count), 1, 64))),
      m_subEmitterInheritVel(std::clamp(part->game.sub_emitter_inherit_vel, 0.0f, 2.0f)),
      m_emissionShape(part->game.emission_shape),
      m_shapeEmitFromShell(part->game.shape_emit_from_shell),
      m_shapeRadius(std::max(0.0f, part->game.shape_radius)),
      m_shapeInnerRadius(std::max(0.0f, part->game.shape_inner_radius)),
      m_shapeAngle(std::clamp(part->game.shape_angle, 0.0f, float(M_PI_2))),
      m_shapeLength(std::max(0.0f, part->game.shape_length)),
      m_shapeBoxSize(std::max(0.0f, part->game.shape_box_size[0]),
                     std::max(0.0f, part->game.shape_box_size[1]),
                     std::max(0.0f, part->game.shape_box_size[2])),
      m_localSpace((part->game.flag & PART_GAME_LOCAL_SPACE) != 0),
      m_prewarm((part->game.flag & PART_GAME_PREWARM) != 0),
      m_prewarmDone(false),
      m_prewarmTime(std::max(0.0f, part->game.prewarm_time)),
      m_rateOverDistance(std::max(0.0f, part->game.rate_over_distance)),
      m_distAccum(0.0f),
      m_lastStepDelta(0.0f),
      m_morphTargetOb(part->game.morph_target_ob),
      m_morphStrength(std::max(0.0f, part->game.morph_strength)),
      m_morphDamping(std::max(0.0f, part->game.morph_damping)),
      m_morphTargetMatrix(float4x4::identity()),
      m_vfType(part->game.vector_field_type),
      m_vfResParam(short(std::clamp(int(part->game.vector_field_res), 8, 32))),
      m_vfStrength(std::max(0.0f, part->game.vector_field_strength)),
      m_vfTightness(std::max(0.0f, part->game.vector_field_tightness)),
      m_vfBounds(std::max(0.1f, part->game.vector_field_bounds[0]),
                 std::max(0.1f, part->game.vector_field_bounds[1]),
                 std::max(0.1f, part->game.vector_field_bounds[2])),
      m_vfRes(0),
      m_sdfColliderOb(part->game.sdf_collider_ob),
      m_sdfResParam(std::clamp(part->game.sdf_resolution > 0 ? part->game.sdf_resolution : 32,
                               16,
                               64)),
      m_sdfRes(0),
      m_sdfBmin(0.0f),
      m_sdfInvSize(1.0f),
      m_sdfLocalToWorld(part->game.sdf_collider_ob ? part->game.sdf_collider_ob->object_to_world() :
                                                     float4x4::identity()),
      m_simTime(0.0f),
      m_rate(0.0f),
      m_lifetimeSec(1.0f),
      m_lifetimeRandom(std::clamp(part->randlife, 0.0f, 1.0f)),
      m_lifetimeFrames(std::max(1.0f, part->lifetime)),
      m_normalFactor(part->normfac),
      m_objectFactor(part->obfac),
      m_factorRandom(part->randfac),
      m_tangentFactor(part->tanfac),
      m_size(std::max(1e-4f, part->size)),
      m_sizeRandom(std::clamp(part->randsize, 0.0f, 1.0f)),
      m_dragFactor(std::max(0.0f, part->dragfac)),
      m_brownianFactor(std::max(0.0f, part->brownfac)),
      m_damping(std::clamp(part->dampfac, 0.0f, 1.0f)),
      m_gravityWeight(part->effector_weights ? part->effector_weights->global_gravity : 1.0f),
      m_burstCount(std::max(1, part->totpart)),
      m_boundRadius(10.0f),
      m_active(true),
      m_burstDone(false),
      m_clearRequested(true),
      m_spawnAccum(0.0f),
      m_rngState(uint32_t(part->game.seed) ^ 0x9e3779b9u),
      m_worldMatrix(float4x4::identity()),
      m_prevOwnerPos(0.0f),
      m_ownerVelocity(0.0f),
      m_hasPrevPos(false),
      m_gpuPendingSpawns(0),
      m_gpuAccumDt(0.0f),
      m_rayCursor(0)
{
  const float fps = (scene_fps > 1.0f) ? scene_fps : 60.0f;
  m_lifetimeSec = std::max(1.0f / fps, part->lifetime / fps);
  const float emit_frames = std::max(1.0f, part->end - part->sta);
  m_rate = float(std::max(1, part->totpart)) / (emit_frames / fps);

  if (m_rngState == 0u) {
    m_rngState = 0x12345678u;
  }
  {
    const int requested = part->game.capacity > 0 ? part->game.capacity : part->totpart;
    if (requested > PART_GAME_CAPACITY_MAX) {
      CM_Warning("Game particles: '" << GetName() << "' requests " << requested
                                     << " particles, clamped to " << PART_GAME_CAPACITY_MAX
                                     << ".");
    }
  }

  /* Conservative emitter bounding sphere (§5.1). */
  const float max_speed = fabsf(m_normalFactor) + fabsf(m_factorRandom) + fabsf(m_tangentFactor);
  const float max_life = m_lifetimeSec;
  const float max_g = 9.81f * fabsf(m_gravityWeight);
  const float shape_extent = std::max(
      {m_shapeRadius + m_shapeLength, math::length(m_shapeBoxSize), 0.0f});
  m_boundRadius = max_speed * max_life + 0.5f * max_g * max_life * max_life + m_size +
                  shape_extent + 2.0f;

  if (m_emissionShape == PART_GAME_SHAPE_MESH) {
    BakeEmissionTable(eval_mesh);
  }
  BakeMorphTable();
  BuildVectorField();
  BakeSDFGrid();

  if (m_mode == PART_GAME_MODE_CPU) {
    m_soa.Allocate(m_capacity);
    m_sortA.resize(size_t(m_soa.capacity));
    m_sortB.resize(size_t(m_soa.capacity));
    if (m_trailSegments >= 2) {
      m_cpuTrails.resize(size_t(m_soa.capacity) * size_t(m_trailSegments + 1), float4(0.0f));
    }
  }
  else if (m_mode == PART_GAME_MODE_MIXED) {
    m_mixedSpawnRing.reserve(size_t(std::min(m_capacity, 4096)));
  }

  UpdateOwnerTransform(0.0f);
}

KX_ParticleEmitter::~KX_ParticleEmitter() = default;

KX_ParticleEmitter *KX_ParticleEmitter::GetReplicaFor(KX_GameObject *owner, const Object *ob_orig)
{
  /* Member-wise copy keeps settings and baked tables; KX_ParticleSoA copies as an empty buffer
   * of the same capacity and CM_RefCount restarts at 1. */
  KX_ParticleEmitter *replica = new KX_ParticleEmitter(*this);
  replica->ProcessReplica();

  replica->m_owner = owner;
  replica->m_obOrig = ob_orig;

  /* Decorrelate random streams so replicas don't emit identical particles. */
  const uint32_t owner_hash = uint32_t(reinterpret_cast<uintptr_t>(owner) >> 4) * 2654435761u;
  replica->m_seed = m_seed ^ owner_hash;
  replica->m_rngState = replica->m_seed ^ 0x9e3779b9u;
  if (replica->m_rngState == 0u) {
    replica->m_rngState = 0x12345678u;
  }

  /* Reset per-instance runtime state. The owner's scene graph node is not attached yet during
   * replication, so the world transform is picked up on the first Step(). */
  replica->m_soa.count = 0;
  replica->m_subEmitEvents.clear();
  replica->m_mixedSpawnRing.clear();
  replica->m_gpuPendingSpawns = 0;
  replica->m_gpuAccumDt = 0.0f;
  replica->m_spawnAccum = 0.0f;
  replica->m_distAccum = 0.0f;
  replica->m_simTime = 0.0f;
  replica->m_burstDone = false;
  replica->m_prewarmDone = false;
  replica->m_clearRequested = true;
  replica->m_hasPrevPos = false;
  replica->m_lastStepDelta = float3(0.0f);
  replica->m_ownerVelocity = float3(0.0f);
  replica->m_rayCursor = 0;
  return replica;
}

std::string KX_ParticleEmitter::GetName()
{
  return m_part ? std::string(m_part->id.name + 2) : "KX_ParticleEmitter";
}

uint32_t KX_ParticleEmitter::NextRng()
{
  /* PCG32-style xorshift + multiply step: fast, small state, good bit diffusion. */
  uint32_t x = m_rngState;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  m_rngState = x;
  return x * 0x27d4eb2du;
}

float KX_ParticleEmitter::NextRand01()
{
  return float(NextRng() >> 8) * (1.0f / 16777216.0f);
}

float KX_ParticleEmitter::NextRandM11()
{
  return NextRand01() * 2.0f - 1.0f;
}

void KX_ParticleEmitter::BakeEmissionTable(const Mesh *eval_mesh)
{
  const int table_n = next_pow2_clamped(m_capacity, 4096);
  m_emitTable.resize(size_t(table_n));

  if (eval_mesh == nullptr || eval_mesh->verts_num == 0) {
    for (int i = 0; i < table_n; i++) {
      m_emitTable[i].pos = float4(0.0f, 0.0f, 0.0f, 0.0f);
      m_emitTable[i].normal = float4(0.0f, 0.0f, 1.0f, 0.0f);
      m_emitTable[i].tangent = float4(1.0f, 0.0f, 0.0f, 0.0f);
    }
    return;
  }

  const Span<float3> verts = eval_mesh->vert_positions();
  const Span<float3> vnormals = eval_mesh->vert_normals();
  const short emit_from = m_part->from;

  if (emit_from == PART_FROM_VERT || eval_mesh->faces_num == 0) {
    for (int i = 0; i < table_n; i++) {
      const int vi = int(NextRng() % uint32_t(verts.size()));
      const float3 p = verts[vi];
      const float3 n = (!vnormals.is_empty()) ? math::normalize(vnormals[vi]) :
                                                float3(0.0f, 0.0f, 1.0f);
      const float3 t = orthogonal_tangent(n);
      m_emitTable[i].pos = float4(p, 0.0f);
      m_emitTable[i].normal = float4(n, 0.0f);
      m_emitTable[i].tangent = float4(t, 0.0f);
    }
    return;
  }

  /* Area-weighted triangle sampling for FACE (and VOLUME fallback). */
  const Span<int> corner_verts = eval_mesh->corner_verts();
  const Span<int3> corner_tris = eval_mesh->corner_tris();
  if (corner_tris.is_empty()) {
    for (int i = 0; i < table_n; i++) {
      const int vi = int(NextRng() % uint32_t(verts.size()));
      m_emitTable[i].pos = float4(verts[vi], 0.0f);
      m_emitTable[i].normal = float4(0.0f, 0.0f, 1.0f, 0.0f);
      m_emitTable[i].tangent = float4(1.0f, 0.0f, 0.0f, 0.0f);
    }
    return;
  }

  std::vector<float> cdf(corner_tris.size());
  float total_area = 0.0f;
  for (int i = 0; i < corner_tris.size(); i++) {
    const int3 tri = corner_tris[i];
    const float3 &v0 = verts[corner_verts[tri[0]]];
    const float3 &v1 = verts[corner_verts[tri[1]]];
    const float3 &v2 = verts[corner_verts[tri[2]]];
    const float area = 0.5f * math::length(math::cross(v1 - v0, v2 - v0));
    total_area += area;
    cdf[i] = total_area;
  }

  if (emit_from == PART_FROM_VOLUME) {
    const std::optional<Bounds<float3>> bounds = eval_mesh->bounds_min_max();
    if (bounds) {
      const float3 bmin = bounds->min;
      const float3 bsize = bounds->max - bounds->min;
      for (int i = 0; i < table_n; i++) {
        const float3 p = bmin + float3(NextRand01() * bsize.x,
                                       NextRand01() * bsize.y,
                                       NextRand01() * bsize.z);
        const float3 n = float3(0.0f, 0.0f, 1.0f);
        m_emitTable[i].pos = float4(p, 0.0f);
        m_emitTable[i].normal = float4(n, 0.0f);
        m_emitTable[i].tangent = float4(1.0f, 0.0f, 0.0f, 0.0f);
      }
      return;
    }
  }

  for (int i = 0; i < table_n; i++) {
    int ti = 0;
    if (total_area > 1e-12f) {
      const float r = NextRand01() * total_area;
      auto it = std::lower_bound(cdf.begin(), cdf.end(), r);
      ti = int(std::min<ptrdiff_t>(it - cdf.begin(), ptrdiff_t(corner_tris.size()) - 1));
    }
    else {
      ti = int(NextRng() % uint32_t(corner_tris.size()));
    }
    const int3 tri = corner_tris[ti];
    const float3 &v0 = verts[corner_verts[tri[0]]];
    const float3 &v1 = verts[corner_verts[tri[1]]];
    const float3 &v2 = verts[corner_verts[tri[2]]];

    float u = NextRand01();
    float v = NextRand01();
    if (u + v > 1.0f) {
      u = 1.0f - u;
      v = 1.0f - v;
    }
    const float w = 1.0f - u - v;
    const float3 p = v0 * w + v1 * u + v2 * v;
    const float3 e1 = v1 - v0;
    const float3 e2 = v2 - v0;
    const float3 raw_n = math::cross(e1, e2);
    const float nlen = math::length(raw_n);
    const float3 n = (nlen > 1e-6f) ? (raw_n / nlen) : float3(0.0f, 0.0f, 1.0f);
    const float elen = math::length(e1);
    const float3 t = (elen > 1e-6f) ? (e1 / elen) : orthogonal_tangent(n);

    m_emitTable[i].pos = float4(p, 0.0f);
    m_emitTable[i].normal = float4(n, 0.0f);
    m_emitTable[i].tangent = float4(t, 0.0f);
  }
}

void KX_ParticleEmitter::BakeSDFGrid()
{
  m_sdfGrid.clear();
  m_sdfRes = int3(0);
  if (m_sdfColliderOb == nullptr || m_sdfColliderOb->type != OB_MESH ||
      m_sdfColliderOb->data == nullptr)
  {
    return;
  }
  const Mesh *mesh = reinterpret_cast<const Mesh *>(m_sdfColliderOb->data);
  const Span<float3> verts = mesh->vert_positions();
  if (verts.is_empty() || mesh->faces_num <= 0) {
    return;
  }

  float3 bmin(1e30f);
  float3 bmax(-1e30f);
  for (const float3 &v : verts) {
    bmin = math::min(bmin, v);
    bmax = math::max(bmax, v);
  }
  const float3 ext = bmax - bmin;
  const float max_dim = std::max({ext.x, ext.y, ext.z, 0.1f});
  const float pad = std::max(0.15f, max_dim * 0.12f);
  bmin -= float3(pad);
  bmax += float3(pad);
  const float3 size = math::max(bmax - bmin, float3(1e-3f));

  bke::BVHTreeFromMesh bvh = bke::bvhtree_from_mesh_tris_init(*mesh, IndexMask(mesh->faces_num));
  if (bvh.tree == nullptr) {
    return;
  }

  const int res = std::clamp(m_sdfResParam, 16, 64);
  m_sdfRes = int3(res, res, res);
  m_sdfBmin = bmin;
  m_sdfInvSize = float3(1.0f / size.x, 1.0f / size.y, 1.0f / size.z);
  m_sdfGrid.resize(size_t(res) * size_t(res) * size_t(res), float4(0.0f, 0.0f, 1.0f, 100.0f));

  const float inv_r = 1.0f / float(std::max(1, res - 1));
  for (int z = 0; z < res; z++) {
    const float fz = float(z) * inv_r;
    for (int y = 0; y < res; y++) {
      const float fy = float(y) * inv_r;
      for (int x = 0; x < res; x++) {
        const float fx = float(x) * inv_r;
        const float3 co(bmin.x + fx * size.x, bmin.y + fy * size.y, bmin.z + fz * size.z);
        BVHTreeNearest nearest;
        nearest.index = -1;
        nearest.dist_sq = 1e30f;
        BLI_bvhtree_find_nearest(bvh.tree, &co.x, &nearest, bvh.nearest_callback, &bvh);
        if (nearest.index < 0) {
          continue;
        }
        const float3 diff = co - float3(nearest.co);
        const float d = math::length(diff);
        const float3 f_no = math::normalize(float3(nearest.no));
        const bool inside = (math::dot(diff, f_no) < 0.0f);
        float3 n = f_no;
        if (d > 1e-5f) {
          n = inside ? (-diff / d) : (diff / d);
        }
        const float sd = inside ? -d : d;
        const size_t idx = size_t(x) + size_t(res) * (size_t(y) + size_t(res) * size_t(z));
        m_sdfGrid[idx] = float4(n.x, n.y, n.z, sd);
      }
    }
  }
}

void KX_ParticleEmitter::BakeMorphTable()
{
  m_morphTable.clear();
  if (m_morphTargetOb == nullptr || m_morphTargetOb->type != OB_MESH ||
      m_morphTargetOb->data == nullptr)
  {
    return;
  }
  const Mesh *me = reinterpret_cast<const Mesh *>(m_morphTargetOb->data);
  if (me->verts_num == 0) {
    return;
  }
  const int table_n = 4096;
  m_morphTable.resize(size_t(table_n));
  const Span<float3> verts = me->vert_positions();
  const Span<int> corner_verts = me->corner_verts();
  const Span<int3> corner_tris = me->corner_tris();

  if (corner_tris.is_empty()) {
    for (int i = 0; i < table_n; i++) {
      const int vi = int(NextRng() % uint32_t(verts.size()));
      m_morphTable[i] = float4(verts[vi], 1.0f);
    }
    return;
  }

  std::vector<float> cdf(corner_tris.size());
  float total_area = 0.0f;
  for (int i = 0; i < corner_tris.size(); i++) {
    const int3 tri = corner_tris[i];
    const float3 &v0 = verts[corner_verts[tri[0]]];
    const float3 &v1 = verts[corner_verts[tri[1]]];
    const float3 &v2 = verts[corner_verts[tri[2]]];
    total_area += 0.5f * math::length(math::cross(v1 - v0, v2 - v0));
    cdf[i] = total_area;
  }

  for (int i = 0; i < table_n; i++) {
    int ti = 0;
    if (total_area > 1e-12f) {
      const float r = NextRand01() * total_area;
      auto it = std::lower_bound(cdf.begin(), cdf.end(), r);
      ti = int(std::min<ptrdiff_t>(it - cdf.begin(), ptrdiff_t(corner_tris.size()) - 1));
    }
    else {
      ti = int(NextRng() % uint32_t(corner_tris.size()));
    }
    const int3 tri = corner_tris[ti];
    const float3 &v0 = verts[corner_verts[tri[0]]];
    const float3 &v1 = verts[corner_verts[tri[1]]];
    const float3 &v2 = verts[corner_verts[tri[2]]];
    float u = NextRand01();
    float v = NextRand01();
    if (u + v > 1.0f) {
      u = 1.0f - u;
      v = 1.0f - v;
    }
    const float w = 1.0f - u - v;
    m_morphTable[i] = float4(v0 * w + v1 * u + v2 * v, 1.0f);
  }
}

void KX_ParticleEmitter::BuildVectorField()
{
  m_vfGrid.clear();
  m_vfRes = int3(0);
  if (m_vfType == PART_GAME_VFIELD_NONE) {
    return;
  }

  if (m_vfType == PART_GAME_VFIELD_FGA_FILE && m_part != nullptr &&
      m_part->game.vector_field_filepath[0] != '\0')
  {
    std::ifstream in(m_part->game.vector_field_filepath);
    if (in.is_open()) {
      std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      for (char &ch : content) {
        if (ch == ',') {
          ch = ' ';
        }
      }
      std::istringstream ss(content);
      int rx = 0, ry = 0, rz = 0;
      float minx = -1, miny = -1, minz = -1, maxx = 1, maxy = 1, maxz = 1;
      if (ss >> rx >> ry >> rz >> minx >> miny >> minz >> maxx >> maxy >> maxz && rx > 0 &&
          ry > 0 && rz > 0 && rx <= 64 && ry <= 64 && rz <= 64)
      {
        const size_t total = size_t(rx) * size_t(ry) * size_t(rz);
        m_vfGrid.resize(total, float4(0.0f));
        for (size_t i = 0; i < total; i++) {
          float vx = 0.0f, vy = 0.0f, vz = 0.0f;
          if (!(ss >> vx >> vy >> vz)) {
            break;
          }
          m_vfGrid[i] = float4(vx, vy, vz, 0.0f);
        }
        m_vfRes = int3(rx, ry, rz);
        m_vfBounds = float3(std::max(0.1f, 0.5f * fabsf(maxx - minx)),
                            std::max(0.1f, 0.5f * fabsf(maxy - miny)),
                            std::max(0.1f, 0.5f * fabsf(maxz - minz)));
        return;
      }
    }
  }

  const int res = std::clamp(int(m_vfResParam), 8, 32);
  m_vfRes = int3(res, res, res);
  m_vfGrid.resize(size_t(res) * size_t(res) * size_t(res), float4(0.0f));
  const float inv_r = 1.0f / float(std::max(1, res - 1));

  auto potential = [](float x, float y, float z) -> float3 {
    const float f1 = 3.14159265f;
    return float3(sinf(y * f1) * cosf(z * f1 * 1.3f) + 0.5f * cosf(x * f1 * 2.1f + z * f1),
                  sinf(z * f1) * cosf(x * f1 * 1.3f) + 0.5f * cosf(y * f1 * 2.1f + x * f1),
                  sinf(x * f1) * cosf(y * f1 * 1.3f) + 0.5f * cosf(z * f1 * 2.1f + y * f1));
  };

  for (int iz = 0; iz < res; iz++) {
    const float nz = float(iz) * inv_r * 2.0f - 1.0f;
    for (int iy = 0; iy < res; iy++) {
      const float ny = float(iy) * inv_r * 2.0f - 1.0f;
      for (int ix = 0; ix < res; ix++) {
        const float nx = float(ix) * inv_r * 2.0f - 1.0f;
        float3 v(0.0f);
        if (m_vfType == PART_GAME_VFIELD_CURL) {
          const float eps = 0.04f;
          const float3 px1 = potential(nx + eps, ny, nz);
          const float3 px0 = potential(nx - eps, ny, nz);
          const float3 py1 = potential(nx, ny + eps, nz);
          const float3 py0 = potential(nx, ny - eps, nz);
          const float3 pz1 = potential(nx, ny, nz + eps);
          const float3 pz0 = potential(nx, ny, nz - eps);
          const float inv2e = 0.5f / eps;
          v = float3((py1.z - py0.z - pz1.y + pz0.y) * inv2e,
                     (pz1.x - pz0.x - px1.z + px0.z) * inv2e,
                     (px1.y - px0.y - py1.x + py0.x) * inv2e) *
              0.35f;
        }
        else if (m_vfType == PART_GAME_VFIELD_TORNADO) {
          const float r = sqrtf(nx * nx + ny * ny);
          const float target_r = 0.18f + 0.45f * (nz * 0.5f + 0.5f);
          if (r > 1e-4f) {
            const float inv_r_xy = 1.0f / r;
            const float3 tang(-ny * inv_r_xy, nx * inv_r_xy, 0.0f);
            const float3 rad(nx * inv_r_xy, ny * inv_r_xy, 0.0f);
            const float spin = 1.6f / (0.25f + r);
            const float pull = (target_r - r) * 2.2f;
            v = tang * spin + rad * pull + float3(0.0f, 0.0f, 1.15f);
          }
          else {
            v = float3(0.0f, 0.0f, 1.4f);
          }
        }
        else if (m_vfType == PART_GAME_VFIELD_TORUS_FLOW) {
          const float r_maj = 0.55f;
          const float r_xy = sqrtf(nx * nx + ny * ny);
          if (r_xy > 1e-4f) {
            const float3 rad_xy(nx / r_xy, ny / r_xy, 0.0f);
            const float3 tang_xy(-ny / r_xy, nx / r_xy, 0.0f);
            const float dr = r_xy - r_maj;
            const float3 poloidal = rad_xy * (-nz) + float3(0.0f, 0.0f, dr);
            const float3 attract = rad_xy * (-dr * 1.4f) + float3(0.0f, 0.0f, -nz * 1.4f);
            v = tang_xy * 1.2f + poloidal * 1.8f + attract;
          }
          else {
            v = float3(0.0f, 0.0f, 1.0f);
          }
        }
        else if (m_vfType == PART_GAME_VFIELD_RADIAL_WAVE) {
          const float k = 3.14159265f * 2.0f;
          v = float3(sinf(ny * k) * cosf(nz * k),
                     sinf(nz * k) * cosf(nx * k),
                     sinf(nx * k) * cosf(ny * k));
        }
        const size_t idx = (size_t(iz) * size_t(res) + size_t(iy)) * size_t(res) + size_t(ix);
        m_vfGrid[idx] = float4(v, 0.0f);
      }
    }
  }
}

float3 KX_ParticleEmitter::SampleVectorField(const float3 &pos_ws, const float3 &center) const
{
  if (m_vfGrid.empty() || m_vfRes.x <= 0 || m_vfRes.y <= 0 || m_vfRes.z <= 0) {
    return float3(0.0f);
  }
  const float3 uvw((pos_ws.x - center.x) / (2.0f * m_vfBounds.x) + 0.5f,
                   (pos_ws.y - center.y) / (2.0f * m_vfBounds.y) + 0.5f,
                   (pos_ws.z - center.z) / (2.0f * m_vfBounds.z) + 0.5f);
  if (uvw.x < 0.0f || uvw.x > 1.0f || uvw.y < 0.0f || uvw.y > 1.0f || uvw.z < 0.0f || uvw.z > 1.0f)
  {
    return float3(0.0f);
  }
  const float fx = uvw.x * float(m_vfRes.x - 1);
  const float fy = uvw.y * float(m_vfRes.y - 1);
  const float fz = uvw.z * float(m_vfRes.z - 1);
  const int x0 = std::clamp(int(floorf(fx)), 0, m_vfRes.x - 1);
  const int y0 = std::clamp(int(floorf(fy)), 0, m_vfRes.y - 1);
  const int z0 = std::clamp(int(floorf(fz)), 0, m_vfRes.z - 1);
  const int x1 = std::min(x0 + 1, m_vfRes.x - 1);
  const int y1 = std::min(y0 + 1, m_vfRes.y - 1);
  const int z1 = std::min(z0 + 1, m_vfRes.z - 1);
  const float tx = fx - float(x0);
  const float ty = fy - float(y0);
  const float tz = fz - float(z0);
  auto at = [&](int x, int y, int z) -> float3 {
    return m_vfGrid[(size_t(z) * size_t(m_vfRes.y) + size_t(y)) * size_t(m_vfRes.x) + size_t(x)]
        .xyz();
  };
  const float3 c00 = at(x0, y0, z0) * (1.0f - tx) + at(x1, y0, z0) * tx;
  const float3 c10 = at(x0, y1, z0) * (1.0f - tx) + at(x1, y1, z0) * tx;
  const float3 c01 = at(x0, y0, z1) * (1.0f - tx) + at(x1, y0, z1) * tx;
  const float3 c11 = at(x0, y1, z1) * (1.0f - tx) + at(x1, y1, z1) * tx;
  const float3 c0 = c00 * (1.0f - ty) + c10 * ty;
  const float3 c1 = c01 * (1.0f - ty) + c11 * ty;
  return c0 * (1.0f - tz) + c1 * tz;
}

void KX_ParticleEmitter::UpdateOwnerMatrix()
{
  if (m_owner == nullptr) {
    return;
  }
  const MT_Vector3 pos = m_owner->NodeGetWorldPosition();
  const MT_Matrix3x3 rot = m_owner->NodeGetWorldOrientation();
  const MT_Vector3 scale = m_owner->NodeGetWorldScaling();

  float4x4 mat = float4x4::identity();
  for (int r = 0; r < 3; r++) {
    mat[0][r] = float(rot[r][0] * scale[0]);
    mat[1][r] = float(rot[r][1] * scale[1]);
    mat[2][r] = float(rot[r][2] * scale[2]);
    mat[3][r] = float(pos[r]);
  }
  m_worldMatrix = mat;
}

void KX_ParticleEmitter::UpdateOwnerTransform(float dt)
{
  if (m_owner == nullptr) {
    return;
  }
  UpdateOwnerMatrix();

  const float3 curr_pos = float3(m_worldMatrix.location());
  if (m_hasPrevPos && dt > 1e-6f) {
    m_lastStepDelta = m_prevOwnerPos - curr_pos;
    m_ownerVelocity = (curr_pos - m_prevOwnerPos) / dt;
  }
  else {
    m_lastStepDelta = float3(0.0f);
    m_ownerVelocity = float3(0.0f);
  }
  m_prevOwnerPos = curr_pos;
  m_hasPrevPos = true;
}

const float3 KX_ParticleEmitter::GetWorldCenter() const
{
  return float3(m_worldMatrix.location());
}

int KX_ParticleEmitter::GetCount() const
{
  return (m_mode == PART_GAME_MODE_CPU) ? m_soa.count : -1;
}

void KX_ParticleEmitter::SampleEmissionPoint(float3 &out_pos, float3 &out_nor, float3 &out_tan)
{
  out_pos = float3(0.0f);
  out_nor = float3(0.0f, 0.0f, 1.0f);
  out_tan = float3(1.0f, 0.0f, 0.0f);

  switch (m_emissionShape) {
    case PART_GAME_SHAPE_MESH: {
      if (!m_emitTable.empty()) {
        const uint32_t table_mask = uint32_t(m_emitTable.size() - 1);
        const KX_ParticleEmitPoint &ep = m_emitTable[NextRng() & table_mask];
        out_pos = ep.pos.xyz();
        out_nor = ep.normal.xyz();
        out_tan = ep.tangent.xyz();
      }
      break;
    }
    case PART_GAME_SHAPE_POINT: {
      break;
    }
    case PART_GAME_SHAPE_SPHERE: {
      const float z = NextRandM11();
      const float phi = NextRand01() * 6.2831853f;
      const float r_xy = std::sqrt(std::max(0.0f, 1.0f - z * z));
      const float3 dir(r_xy * std::cos(phi), r_xy * std::sin(phi), z);
      const float r_out = m_shapeRadius;
      const float r_in = std::clamp(m_shapeInnerRadius, 0.0f, r_out);
      float r = r_out;
      if (!m_shapeEmitFromShell) {
        const float u = NextRand01();
        const float r3 = r_in * r_in * r_in + (r_out * r_out * r_out - r_in * r_in * r_in) * u;
        r = std::cbrt(std::max(0.0f, r3));
      }
      out_pos = dir * r;
      out_nor = dir;
      const float3 ref_ax = (std::fabs(dir.z) < 0.9f) ? float3(0.0f, 0.0f, 1.0f) :
                                                        float3(1.0f, 0.0f, 0.0f);
      out_tan = math::normalize(math::cross(ref_ax, dir));
      break;
    }
    case PART_GAME_SHAPE_CONE: {
      const float phi = NextRand01() * 6.2831853f;
      const float r_frac = m_shapeEmitFromShell ? 1.0f : std::sqrt(NextRand01());
      const float r_base = m_shapeRadius * r_frac;
      const float cp = std::cos(phi);
      const float sp = std::sin(phi);
      const float3 radial(cp, sp, 0.0f);
      const float tilt = m_shapeEmitFromShell ? m_shapeAngle : (m_shapeAngle * r_frac);
      out_nor = math::normalize(radial * std::sin(tilt) + float3(0.0f, 0.0f, std::cos(tilt)));
      const float h = m_shapeLength * NextRand01();
      out_pos = radial * r_base + out_nor * h;
      out_tan = float3(-sp, cp, 0.0f);
      break;
    }
    case PART_GAME_SHAPE_RING: {
      const float phi = NextRand01() * 6.2831853f;
      const float r_out = m_shapeRadius;
      const float r_in = std::clamp(m_shapeInnerRadius, 0.0f, r_out);
      const float r = m_shapeEmitFromShell ?
                          r_out :
                          std::sqrt(r_in * r_in + (r_out * r_out - r_in * r_in) * NextRand01());
      const float cp = std::cos(phi);
      const float sp = std::sin(phi);
      out_pos = float3(r * cp, r * sp, 0.0f);
      out_nor = float3(0.0f, 0.0f, 1.0f);
      out_tan = float3(-sp, cp, 0.0f);
      break;
    }
    case PART_GAME_SHAPE_BOX: {
      const float sx = NextRandM11();
      const float sy = NextRandM11();
      const float sz = NextRandM11();
      if (!m_shapeEmitFromShell) {
        out_pos = float3(sx * m_shapeBoxSize.x, sy * m_shapeBoxSize.y, sz * m_shapeBoxSize.z);
      }
      else {
        const int face = std::min(5, int(NextRand01() * 6.0f));
        if (face == 0) {
          out_pos = float3(m_shapeBoxSize.x, sy * m_shapeBoxSize.y, sz * m_shapeBoxSize.z);
          out_nor = float3(1.0f, 0.0f, 0.0f);
          out_tan = float3(0.0f, 1.0f, 0.0f);
        }
        else if (face == 1) {
          out_pos = float3(-m_shapeBoxSize.x, sy * m_shapeBoxSize.y, sz * m_shapeBoxSize.z);
          out_nor = float3(-1.0f, 0.0f, 0.0f);
          out_tan = float3(0.0f, -1.0f, 0.0f);
        }
        else if (face == 2) {
          out_pos = float3(sx * m_shapeBoxSize.x, m_shapeBoxSize.y, sz * m_shapeBoxSize.z);
          out_nor = float3(0.0f, 1.0f, 0.0f);
          out_tan = float3(-1.0f, 0.0f, 0.0f);
        }
        else if (face == 3) {
          out_pos = float3(sx * m_shapeBoxSize.x, -m_shapeBoxSize.y, sz * m_shapeBoxSize.z);
          out_nor = float3(0.0f, -1.0f, 0.0f);
          out_tan = float3(1.0f, 0.0f, 0.0f);
        }
        else if (face == 4) {
          out_pos = float3(sx * m_shapeBoxSize.x, sy * m_shapeBoxSize.y, m_shapeBoxSize.z);
          out_nor = float3(0.0f, 0.0f, 1.0f);
          out_tan = float3(1.0f, 0.0f, 0.0f);
        }
        else {
          out_pos = float3(sx * m_shapeBoxSize.x, sy * m_shapeBoxSize.y, -m_shapeBoxSize.z);
          out_nor = float3(0.0f, 0.0f, -1.0f);
          out_tan = float3(-1.0f, 0.0f, 0.0f);
        }
      }
      break;
    }
  }
}

void KX_ParticleEmitter::SpawnCPUFromTable(int count, const float3 &pos_offset)
{
  if (count <= 0 || m_soa.count >= m_capacity) {
    return;
  }
  const int n = std::min(count, m_capacity - m_soa.count);

  /* Extract rotation/scale 3x3 for transforming normals & tangents. */
  const float3x3 rot3 = float3x3(m_worldMatrix);

  int idx = m_soa.count;
  for (int i = 0; i < n; i++, idx++) {
    float3 lp, ln, lt;
    SampleEmissionPoint(lp, ln, lt);
    float3 wp, wn, wt, vel;
    if (m_localSpace) {
      wp = lp + pos_offset;
      wn = ln;
      wt = lt;
      vel = wn * m_normalFactor + wt * m_tangentFactor;
    }
    else {
      wp = math::transform_point(m_worldMatrix, lp) + pos_offset;
      wn = rot3 * ln;
      const float wn_len = math::length(wn);
      wn = (wn_len > 1e-6f) ? (wn / wn_len) : float3(0.0f, 0.0f, 1.0f);
      wt = rot3 * lt;
      const float wt_len = math::length(wt);
      wt = (wt_len > 1e-6f) ? (wt / wt_len) : float3(1.0f, 0.0f, 0.0f);
      vel = wn * m_normalFactor + wt * m_tangentFactor + m_ownerVelocity * m_objectFactor;
    }
    if (m_factorRandom > 0.0f) {
      vel += float3(NextRandM11(), NextRandM11(), NextRandM11()) * m_factorRandom;
    }

    const float life = m_lifetimeSec * (1.0f - m_lifetimeRandom * NextRand01());
    const float sz = m_size * (1.0f - m_sizeRandom * NextRand01());

    m_soa.px[idx] = wp.x;
    m_soa.py[idx] = wp.y;
    m_soa.pz[idx] = wp.z;
    m_soa.vx[idx] = vel.x;
    m_soa.vy[idx] = vel.y;
    m_soa.vz[idx] = vel.z;
    m_soa.age[idx] = 0.0f;
    m_soa.life[idx] = std::max(1e-4f, life);
    m_soa.size[idx] = std::max(1e-4f, sz);
    m_soa.flags[idx] = NextSpawnId();
    if (m_trailSegments >= 2) {
      const size_t stride = size_t(m_trailSegments + 1);
      float4 *dst = m_cpuTrails.data() + size_t(idx) * stride;
      const float4 init_pt(wp, 0.0f);
      for (size_t k = 0; k < stride; k++) {
        dst[k] = init_pt;
      }
    }
  }
  m_soa.count = idx;
}

void KX_ParticleEmitter::SpawnCPUExplicit(int count,
                                          const float3 &pos_world,
                                          const float3 &vel_world)
{
  if (count <= 0) {
    return;
  }
  /* Explicit bursts (Python burst(count, pos, vel) and CPU sub-emitter events) are given in world
   * space. Local-space emitters store and simulate particles in emitter space. */
  float3 pos = pos_world;
  float3 vel = vel_world;
  if (m_localSpace) {
    UpdateOwnerMatrix();
    const float4x4 world_to_local = math::invert(m_worldMatrix);
    pos = math::transform_point(world_to_local, pos_world);
    vel = math::transform_direction(world_to_local, vel_world);
  }
  if (m_mode == PART_GAME_MODE_CPU) {
    const int n = std::min(count, m_capacity - m_soa.count);
    int idx = m_soa.count;
    for (int i = 0; i < n; i++, idx++) {
      float3 v = vel;
      if (m_factorRandom > 0.0f) {
        v += float3(NextRandM11(), NextRandM11(), NextRandM11()) * m_factorRandom;
      }
      const float life = m_lifetimeSec * (1.0f - m_lifetimeRandom * NextRand01());
      const float sz = m_size * (1.0f - m_sizeRandom * NextRand01());

      m_soa.px[idx] = pos.x;
      m_soa.py[idx] = pos.y;
      m_soa.pz[idx] = pos.z;
      m_soa.vx[idx] = v.x;
      m_soa.vy[idx] = v.y;
      m_soa.vz[idx] = v.z;
      m_soa.age[idx] = 0.0f;
      m_soa.life[idx] = std::max(1e-4f, life);
      m_soa.size[idx] = std::max(1e-4f, sz);
      m_soa.flags[idx] = NextSpawnId();
      if (m_trailSegments >= 2) {
        const size_t stride = size_t(m_trailSegments + 1);
        float4 *dst = m_cpuTrails.data() + size_t(idx) * stride;
        const float4 init_pt(pos, 0.0f);
        for (size_t k = 0; k < stride; k++) {
          dst[k] = init_pt;
        }
      }
    }
    m_soa.count = idx;
  }
  else if (m_mode == PART_GAME_MODE_MIXED || m_mode == PART_GAME_MODE_GPU) {
    /* GPU emitters queue explicit bursts as spawn records too; the renderer appends them with
     * an extra emit pass (eevee_game_particle_emit_comp.glsl, emit mode 3). */
    for (int i = 0; i < count; i++) {
      float3 v = vel;
      if (m_factorRandom > 0.0f) {
        v += float3(NextRandM11(), NextRandM11(), NextRandM11()) * m_factorRandom;
      }
      const float sz = std::max(1e-4f, m_size * (1.0f - m_sizeRandom * NextRand01()));
      const float life = std::max(1e-3f, m_lifetimeSec * (1.0f - m_lifetimeRandom * NextRand01()));
      bke::GameParticle rec;
      rec.pos_size = float4(pos, sz);
      rec.vel_age = float4(v, life);
      m_mixedSpawnRing.push_back(rec);
    }
  }
}

void KX_ParticleEmitter::Burst(int count)
{
  if (count <= 0) {
    return;
  }
  /* Only refresh the spawn matrix: UpdateOwnerTransform(0) would reset the owner velocity and
   * the last-step delta, breaking velocity inheritance and rate-over-distance interpolation
   * for MIXED emitters (Step() calls Burst()) and for any burst() issued from Python. */
  UpdateOwnerMatrix();
  if (m_mode == PART_GAME_MODE_CPU) {
    SpawnCPUFromTable(count);
  }
  else if (m_mode == PART_GAME_MODE_GPU) {
    m_gpuPendingSpawns += uint32_t(count);
  }
  else if (m_mode == PART_GAME_MODE_MIXED) {
    const float3x3 rot3 = float3x3(m_worldMatrix);
    for (int i = 0; i < count; i++) {
      float3 lp, ln, lt;
      SampleEmissionPoint(lp, ln, lt);
      float3 wp, wn, wt, vel;
      if (m_localSpace) {
        /* Local-space emitters simulate in emitter space (the renderer applies the object
         * matrix), so spawn records stay in emitter space, like SpawnCPUFromTable(). */
        wp = lp;
        wn = ln;
        wt = lt;
        vel = wn * m_normalFactor + wt * m_tangentFactor;
      }
      else {
        wp = math::transform_point(m_worldMatrix, lp);
        wn = rot3 * ln;
        const float wn_len = math::length(wn);
        wn = (wn_len > 1e-6f) ? (wn / wn_len) : float3(0.0f, 0.0f, 1.0f);
        wt = rot3 * lt;
        const float wt_len = math::length(wt);
        wt = (wt_len > 1e-6f) ? (wt / wt_len) : float3(1.0f, 0.0f, 0.0f);
        vel = wn * m_normalFactor + wt * m_tangentFactor + m_ownerVelocity * m_objectFactor;
      }
      if (m_factorRandom > 0.0f) {
        vel += float3(NextRandM11(), NextRandM11(), NextRandM11()) * m_factorRandom;
      }
      const float sz = std::max(1e-4f, m_size * (1.0f - m_sizeRandom * NextRand01()));
      const float life = std::max(1e-3f, m_lifetimeSec * (1.0f - m_lifetimeRandom * NextRand01()));
      bke::GameParticle rec;
      rec.pos_size = float4(wp, sz);
      rec.vel_age = float4(vel, life);
      m_mixedSpawnRing.push_back(rec);
    }
  }
}

void KX_ParticleEmitter::BurstExplicit(int count, const float3 &pos, const float3 &vel)
{
  if (count <= 0) {
    return;
  }
  SpawnCPUExplicit(count, pos, vel);
}

void KX_ParticleEmitter::Clear()
{
  m_soa.count = 0;
  m_spawnAccum = 0.0f;
  m_gpuPendingSpawns = 0;
  m_mixedSpawnRing.clear();
  m_clearRequested = true;
}

namespace {

struct ParticleRayCallback : public PHY_IRayCastFilterCallback {
  unsigned short mask;
  bool hit = false;
  blender::float3 hit_point = blender::float3(0.0f);
  blender::float3 hit_normal = blender::float3(0.0f, 0.0f, 1.0f);

  ParticleRayCallback(PHY_IPhysicsController *ignore, unsigned short collision_mask)
      : PHY_IRayCastFilterCallback(ignore, false, false), mask(collision_mask)
  {
  }

  bool needBroadphaseRayCast(PHY_IPhysicsController *controller) override
  {
    if (controller == nullptr || controller == m_ignoreController) {
      return false;
    }
    return (controller->GetCollisionGroup() & mask) != 0;
  }

  void reportHit(PHY_RayCastResult *result) override
  {
    hit = true;
    hit_point = blender::float3(
        float(result->m_hitPoint[0]), float(result->m_hitPoint[1]), float(result->m_hitPoint[2]));
    hit_normal = blender::float3(float(result->m_hitNormal[0]),
                                 float(result->m_hitNormal[1]),
                                 float(result->m_hitNormal[2]));
  }
};

}  // namespace

void KX_ParticleEmitter::CollideBullet(PHY_IPhysicsEnvironment *phys_env, float dt)
{
  const int n = m_soa.count;
  if (n <= 0 || phys_env == nullptr || m_rayBudget <= 0 || dt <= 1e-6f) {
    return;
  }

  PHY_IPhysicsController *ignore = m_owner ? m_owner->GetPhysicsController() : nullptr;
  const unsigned short mask = static_cast<unsigned short>(m_collisionMask & 0xFFFF);
  const float tang_keep = std::max(0.0f, 1.0f - m_friction);

  if (m_rayCursor >= n) {
    m_rayCursor = 0;
  }

  int rays_cast = 0;
  int visited = 0;
  int idx = m_rayCursor;

  while (visited < n && rays_cast < m_rayBudget) {
    visited++;
    if ((m_soa.flags[idx] & 1u) == 0u) {
      const float dx = m_soa.vx[idx] * dt;
      const float dy = m_soa.vy[idx] * dt;
      const float dz = m_soa.vz[idx] * dt;
      if (dx * dx + dy * dy + dz * dz > 1e-10f) {
        const float to_x = m_soa.px[idx];
        const float to_y = m_soa.py[idx];
        const float to_z = m_soa.pz[idx];
        const float from_x = to_x - dx;
        const float from_y = to_y - dy;
        const float from_z = to_z - dz;

        ParticleRayCallback cb(ignore, mask);
        phys_env->RayTest(cb, from_x, from_y, from_z, to_x, to_y, to_z);
        rays_cast++;

        if (cb.hit) {
          float3 normal = cb.hit_normal;
          const float nlen = math::length(normal);
          normal = (nlen > 1e-6f) ? (normal / nlen) : float3(0.0f, 0.0f, 1.0f);

          if (m_collisionResponse == PART_GAME_RESPONSE_KILL) {
            /* Compaction immediately after CollideBullet removes this particle. */
            if ((m_subEmitterTrigger & PART_GAME_SUBEMIT_COLLISION) != 0 &&
                m_subEmitterOb != nullptr && CanPushSubEmitEvent())
            {
              const float3 vel(m_soa.vx[idx], m_soa.vy[idx], m_soa.vz[idx]);
              m_subEmitEvents.push_back(
                  SubEmitEvent{cb.hit_point + normal * 0.02f, vel * m_subEmitterInheritVel});
            }
            m_soa.age[idx] = m_soa.life[idx];
          }
          else if (m_collisionResponse == PART_GAME_RESPONSE_STICK) {
            const float3 p_hit = cb.hit_point + normal * 1e-3f;
            if ((m_subEmitterTrigger & PART_GAME_SUBEMIT_COLLISION) != 0 &&
                m_subEmitterOb != nullptr && CanPushSubEmitEvent())
            {
              const float3 vel(m_soa.vx[idx], m_soa.vy[idx], m_soa.vz[idx]);
              m_subEmitEvents.push_back(
                  SubEmitEvent{cb.hit_point + normal * 0.02f, vel * m_subEmitterInheritVel});
            }
            m_soa.px[idx] = p_hit.x;
            m_soa.py[idx] = p_hit.y;
            m_soa.pz[idx] = p_hit.z;
            m_soa.vx[idx] = 0.0f;
            m_soa.vy[idx] = 0.0f;
            m_soa.vz[idx] = 0.0f;
            m_soa.flags[idx] |= 1u;
          }
          else {
            /* PART_GAME_COLLIDE_BOUNCE: reflect normal velocity with restitution,
             * damp tangential velocity with friction. */
            const float offset = std::max(m_soa.size[idx] * 0.5f, 1e-3f);
            const float3 p_hit = cb.hit_point + normal * offset;
            m_soa.px[idx] = p_hit.x;
            m_soa.py[idx] = p_hit.y;
            m_soa.pz[idx] = p_hit.z;

            const float3 vel(m_soa.vx[idx], m_soa.vy[idx], m_soa.vz[idx]);
            const float vn_mag = math::dot(vel, normal);
            const float3 vn = normal * vn_mag;
            const float3 vt = vel - vn;
            const float3 v_out = (-vn * m_restitution) + (vt * tang_keep);
            m_soa.vx[idx] = v_out.x;
            m_soa.vy[idx] = v_out.y;
            m_soa.vz[idx] = v_out.z;
            if (vn_mag < -m_minImpactSpeed &&
                (m_subEmitterTrigger & PART_GAME_SUBEMIT_COLLISION) != 0 &&
                m_subEmitterOb != nullptr && CanPushSubEmitEvent())
            {
              m_subEmitEvents.push_back(
                  SubEmitEvent{cb.hit_point + normal * 0.02f, v_out * m_subEmitterInheritVel});
            }
          }
        }
      }
    }

    idx++;
    if (idx >= n) {
      idx = 0;
    }
  }

  m_rayCursor = idx;
}

void KX_ParticleEmitter::CollideScene3D(
    const std::vector<bke::GameParticleColliderData> &colliders,
    const IndexRange range,
    std::vector<SubEmitEvent> *events)
{
  if (range.is_empty() || colliders.empty()) {
    return;
  }
  const float tang_keep = std::max(0.0f, 1.0f - m_friction);

  for (const int64_t i : range) {
    if (m_soa.age[i] >= m_soa.life[i]) {
      continue;
    }
    float3 pos(m_soa.px[i], m_soa.py[i], m_soa.pz[i]);
    float3 vel(m_soa.vx[i], m_soa.vy[i], m_soa.vz[i]);
    const float p_rad = std::max(m_soa.size[i] * 0.5f, 0.01f);
    bool died = false;

    for (const bke::GameParticleColliderData &c : colliders) {
      const int ctype = int(c.extents_type.w + 0.5f);
      const float3 ext = c.extents_type.xyz();
      const float3 pl(math::dot(c.inv_mat_x.xyz(), pos) + c.inv_mat_x.w,
                      math::dot(c.inv_mat_y.xyz(), pos) + c.inv_mat_y.w,
                      math::dot(c.inv_mat_z.xyz(), pos) + c.inv_mat_z.w);
      bool hit = false;
      float3 n_loc(0.0f, 0.0f, 1.0f);
      float pen = 0.0f;

      if (ctype == bke::GAME_PCOL_BOX) {
        const float3 q(fabsf(pl.x) - ext.x, fabsf(pl.y) - ext.y, fabsf(pl.z) - ext.z);
        const float3 qpos(std::max(q.x, 0.0f), std::max(q.y, 0.0f), std::max(q.z, 0.0f));
        const float out_d = math::length(qpos);
        const float in_d = std::min(std::max({q.x, q.y, q.z}), 0.0f);
        const float sd = out_d + in_d;
        if (sd < p_rad) {
          hit = true;
          pen = p_rad - sd;
          if (out_d > 1e-5f) {
            n_loc = math::normalize(float3(qpos.x * (pl.x >= 0.0f ? 1.0f : -1.0f),
                                           qpos.y * (pl.y >= 0.0f ? 1.0f : -1.0f),
                                           qpos.z * (pl.z >= 0.0f ? 1.0f : -1.0f)));
          }
          else if (q.x >= q.y && q.x >= q.z) {
            n_loc = float3(pl.x >= 0.0f ? 1.0f : -1.0f, 0.0f, 0.0f);
          }
          else if (q.y >= q.z) {
            n_loc = float3(0.0f, pl.y >= 0.0f ? 1.0f : -1.0f, 0.0f);
          }
          else {
            n_loc = float3(0.0f, 0.0f, pl.z >= 0.0f ? 1.0f : -1.0f);
          }
        }
      }
      else if (ctype == bke::GAME_PCOL_SPHERE) {
        const float d = math::length(pl);
        if (d < ext.x + p_rad) {
          hit = true;
          pen = (ext.x + p_rad) - d;
          n_loc = (d > 1e-5f) ? (pl / d) : float3(0.0f, 0.0f, 1.0f);
        }
      }
      else if (ctype == bke::GAME_PCOL_PLANE) {
        if (fabsf(pl.x) <= ext.x + p_rad && fabsf(pl.y) <= ext.y + p_rad &&
            pl.z < p_rad && pl.z > -ext.z)
        {
          hit = true;
          pen = p_rad - pl.z;
          n_loc = float3(0.0f, 0.0f, 1.0f);
        }
      }
      else if (ctype == bke::GAME_PCOL_CYLINDER) {
        const float r_xy = sqrtf(pl.x * pl.x + pl.y * pl.y);
        const float d_rad = r_xy - ext.x;
        const float d_z = fabsf(pl.z) - ext.z;
        const float out_d = sqrtf(std::max(d_rad, 0.0f) * std::max(d_rad, 0.0f) +
                                  std::max(d_z, 0.0f) * std::max(d_z, 0.0f));
        const float in_d = std::min(std::max(d_rad, d_z), 0.0f);
        const float sd = out_d + in_d;
        if (sd < p_rad) {
          hit = true;
          pen = p_rad - sd;
          if (d_z > d_rad) {
            n_loc = float3(0.0f, 0.0f, pl.z >= 0.0f ? 1.0f : -1.0f);
          }
          else if (r_xy > 1e-5f) {
            n_loc = float3(pl.x / r_xy, pl.y / r_xy, 0.0f);
          }
          else {
            n_loc = float3(1.0f, 0.0f, 0.0f);
          }
        }
      }

      if (hit) {
        const float3 n_ws = math::normalize(c.inv_mat_x.xyz() * n_loc.x +
                                            c.inv_mat_y.xyz() * n_loc.y +
                                            c.inv_mat_z.xyz() * n_loc.z);
        pos += n_ws * pen;
        const bool impact = (m_collisionResponse == PART_GAME_RESPONSE_KILL) ||
                            (math::dot(vel, n_ws) < -m_minImpactSpeed);
        if (m_collisionResponse == PART_GAME_RESPONSE_KILL) {
          m_soa.age[i] = m_soa.life[i] + 1.0f;
          died = true;
        }
        else if (m_collisionResponse == PART_GAME_RESPONSE_STICK) {
          vel = float3(0.0f);
        }
        else {
          const float vn_mag = math::dot(vel, n_ws);
          if (vn_mag < 0.0f) {
            const float3 vn = n_ws * vn_mag;
            const float3 vt = vel - vn;
            vel = (-vn * m_restitution) + (vt * tang_keep);
          }
        }
        if (impact && events != nullptr) {
          events->push_back(SubEmitEvent{pos, vel * m_subEmitterInheritVel});
        }
        if (died) {
          break;
        }
      }
    }

    m_soa.px[i] = pos.x;
    m_soa.py[i] = pos.y;
    m_soa.pz[i] = pos.z;
    m_soa.vx[i] = vel.x;
    m_soa.vy[i] = vel.y;
    m_soa.vz[i] = vel.z;
  }
}

void KX_ParticleEmitter::CollideSDF3D(const IndexRange range, std::vector<SubEmitEvent> *events)
{
  if (m_sdfGrid.empty() || m_sdfRes.x <= 1 || m_sdfRes.y <= 1 || m_sdfRes.z <= 1) {
    return;
  }
  const float4x4 w2l = math::invert(m_sdfLocalToWorld);
  const float tang_keep = std::max(0.0f, 1.0f - m_friction);
  const int rx = m_sdfRes.x;
  const int ry = m_sdfRes.y;
  const int rz = m_sdfRes.z;
  auto at = [&](int x, int y, int z) -> const float4 & {
    return m_sdfGrid[size_t(x) + size_t(rx) * (size_t(y) + size_t(ry) * size_t(z))];
  };

  for (const int64_t i : range) {
    if (m_soa.age[i] >= m_soa.life[i]) {
      continue;
    }
    float3 pos(m_soa.px[i], m_soa.py[i], m_soa.pz[i]);
    const float3 p_loc = math::transform_point(w2l, pos);
    const float3 uvw = (p_loc - m_sdfBmin) * m_sdfInvSize;
    if (uvw.x < 0.0f || uvw.y < 0.0f || uvw.z < 0.0f || uvw.x > 1.0f || uvw.y > 1.0f ||
        uvw.z > 1.0f)
    {
      continue;
    }
    const float fx = uvw.x * float(rx - 1);
    const float fy = uvw.y * float(ry - 1);
    const float fz = uvw.z * float(rz - 1);
    const int x0 = std::clamp(int(floorf(fx)), 0, rx - 1);
    const int y0 = std::clamp(int(floorf(fy)), 0, ry - 1);
    const int z0 = std::clamp(int(floorf(fz)), 0, rz - 1);
    const int x1 = std::min(x0 + 1, rx - 1);
    const int y1 = std::min(y0 + 1, ry - 1);
    const int z1 = std::min(z0 + 1, rz - 1);
    const float tx = fx - float(x0);
    const float ty = fy - float(y0);
    const float tz = fz - float(z0);
    const float4 c00 = math::interpolate(at(x0, y0, z0), at(x1, y0, z0), tx);
    const float4 c10 = math::interpolate(at(x0, y1, z0), at(x1, y1, z0), tx);
    const float4 c01 = math::interpolate(at(x0, y0, z1), at(x1, y0, z1), tx);
    const float4 c11 = math::interpolate(at(x0, y1, z1), at(x1, y1, z1), tx);
    const float4 samp = math::interpolate(
        math::interpolate(c00, c10, ty), math::interpolate(c01, c11, ty), tz);

    const float p_rad = std::max(m_soa.size[i] * 0.5f, 0.01f);
    if (samp.w >= p_rad) {
      continue;
    }
    const float3 n_loc = math::normalize(float3(samp.x, samp.y, samp.z));
    const float3 n_ws = math::normalize(float3x3(m_sdfLocalToWorld) * n_loc);
    pos += n_ws * (p_rad - samp.w);

    float3 vel(m_soa.vx[i], m_soa.vy[i], m_soa.vz[i]);
    const bool impact = (m_collisionResponse == PART_GAME_RESPONSE_KILL) ||
                        (math::dot(vel, n_ws) < -m_minImpactSpeed);
    if (m_collisionResponse == PART_GAME_RESPONSE_KILL) {
      m_soa.age[i] = m_soa.life[i] + 1.0f;
    }
    else if (m_collisionResponse == PART_GAME_RESPONSE_STICK) {
      vel = float3(0.0f);
    }
    else {
      const float vn_mag = math::dot(vel, n_ws);
      if (vn_mag < 0.0f) {
        const float3 vn = n_ws * vn_mag;
        const float3 vt = vel - vn;
        vel = (-vn * m_restitution) + (vt * tang_keep);
      }
    }
    if (impact && events != nullptr) {
      events->push_back(SubEmitEvent{pos, vel * m_subEmitterInheritVel});
    }
    m_soa.px[i] = pos.x;
    m_soa.py[i] = pos.y;
    m_soa.pz[i] = pos.z;
    m_soa.vx[i] = vel.x;
    m_soa.vy[i] = vel.y;
    m_soa.vz[i] = vel.z;
  }
}

static float eval_force_falloff(float dist, float power, float min_dist, float max_dist)
{
  if (max_dist > 0.0f && dist >= max_dist) {
    return 0.0f;
  }
  if (power <= 0.0f) {
    return 1.0f;
  }
  const float d = 1.0f + std::max(dist - min_dist, 0.0f);
  if (power == 1.0f) {
    return 1.0f / d;
  }
  if (power == 2.0f) {
    return 1.0f / (d * d);
  }
  return powf(d, -power);
}

static float3 eval_curl_noise(const float3 &p, float sc, float time_off)
{
  const float qx = p.x * sc + time_off;
  const float qy = p.y * sc + time_off * 0.73f;
  const float qz = p.z * sc - time_off * 0.51f;
  return float3(
      KX_FastSin(qy) * KX_FastCos(qz) - KX_FastCos(qy * 1.73f + 1.1f) * KX_FastSin(qz * 1.37f),
      KX_FastSin(qz) * KX_FastCos(qx) - KX_FastCos(qz * 1.73f + 2.3f) * KX_FastSin(qx * 1.37f),
      KX_FastSin(qx) * KX_FastCos(qy) - KX_FastCos(qx * 1.73f + 3.7f) * KX_FastSin(qy * 1.37f));
}

void KX_ParticleEmitter::ApplyForcesCPU(const float dt, const float time_off)
{
  const int n = m_soa.count;
  const bool use_turb = m_turbulenceStrength > 1e-4f;
  const bool use_fields = !m_activeForceFields.empty();
  const bool use_vf = m_vfStrength > 1e-4f && !m_vfGrid.empty();
  const bool use_morph = m_morphStrength > 1e-4f && !m_morphTable.empty();
  const bool local = m_localSpace;
  if (n <= 0 || !(use_turb || use_fields || use_vf || use_morph || local)) {
    return;
  }

  const float4x4 emitter_to_world = m_worldMatrix;
  const float3x3 emitter_rot = float3x3(emitter_to_world);
  const float turb_dt = m_turbulenceStrength * dt;
  const float turb_scale = m_turbulenceScale;
  const float3 vf_center = local ? float3(0.0f) : GetWorldCenter();
  const float vf_blend = std::clamp(m_vfTightness * dt, 0.0f, 1.0f);
  const bool vf_tight = m_vfTightness > 1e-4f;
  const uint32_t morph_mask = use_morph ? uint32_t(m_morphTable.size() - 1) : 0u;

  /* SIMD curl-noise passes over aligned chunks, before the per-particle pass:
   * - the emitter turbulence, sampled in the storage space so it stays attached to the emitter;
   * - scene Turbulence fields without distance falloff (power 0), when particles are in world
   *   space. Adding them to the velocity before the per-particle pass is equivalent: that pass
   *   only adds the other accelerations and then applies the Drag fields decay. */
  Vector<KX_ParticleCurlNoiseParams, 4> curl_passes;
  if (use_turb) {
    KX_ParticleCurlNoiseParams cp;
    cp.scale = turb_scale;
    cp.time_off = time_off;
    cp.amount = turb_dt;
    curl_passes.append(cp);
  }
  Vector<bool, 16> field_done(m_activeForceFields.size(), false);
  if (!local) {
    for (const int64_t fi : IndexRange(int64_t(m_activeForceFields.size()))) {
      const bke::GameParticleForceFieldData &ff = m_activeForceFields[fi];
      if (int(ff.dir_type.w + 0.5f) != bke::GAME_PFIELD_TURBULENCE || ff.params.x > 0.0f) {
        continue;
      }
      KX_ParticleCurlNoiseParams cp;
      cp.center[0] = ff.pos_strength.x;
      cp.center[1] = ff.pos_strength.y;
      cp.center[2] = ff.pos_strength.z;
      cp.scale = 1.0f / std::max(0.05f, ff.params.w);
      cp.time_off = time_off;
      cp.amount = ff.pos_strength.w * dt;
      cp.max_dist = ff.params.y;
      curl_passes.append(cp);
      field_done[fi] = true;
    }
  }
  if (!curl_passes.is_empty()) {
    constexpr int chunk_size = 1024; /* Multiple of 4 for the SIMD kernel. */
    const int chunk_num = (n + chunk_size - 1) / chunk_size;
    threading::parallel_for(IndexRange(chunk_num), 1, [&](const IndexRange chunks) {
      for (const int64_t c : chunks) {
        const int begin = int(c) * chunk_size;
        const int end = std::min(n, begin + chunk_size);
        for (const KX_ParticleCurlNoiseParams &cp : curl_passes) {
          KX_ParticleCurlNoiseAdd(m_soa, begin, end, cp);
        }
      }
    });
  }
  const bool use_scalar_fields = std::find(field_done.begin(), field_done.end(), false) !=
                                 field_done.end();
  if (!(use_scalar_fields || use_vf || use_morph || local)) {
    return;
  }

  /* One pass per particle (scene force fields, vector field, morph target), split across
   * threads. Each particle only touches its own SoA entries. */
  threading::parallel_for(IndexRange(n), 2048, [&](const IndexRange range) {
    for (const int64_t i : range) {
      float3 p(m_soa.px[i], m_soa.py[i], m_soa.pz[i]);
      float3 v(m_soa.vx[i], m_soa.vy[i], m_soa.vz[i]);

      const float3 p_emitter = p;
      if (local) {
        p = math::transform_point(emitter_to_world, p);
        v = emitter_rot * v;
      }

      if (use_scalar_fields) {
        float3 acc(0.0f);
        float extra_drag = 0.0f;
        for (const int64_t fi : IndexRange(int64_t(m_activeForceFields.size()))) {
          if (field_done[fi]) {
            continue;
          }
          const bke::GameParticleForceFieldData &ff = m_activeForceFields[fi];
          const float3 rel = p - ff.pos_strength.xyz();
          const float dist = math::length(rel);
          const float falloff = eval_force_falloff(dist, ff.params.x, ff.params.z, ff.params.y);
          if (falloff <= 1e-6f) {
            continue;
          }
          const float str = ff.pos_strength.w * falloff;
          const int ftype = int(ff.dir_type.w + 0.5f);
          if (ftype == bke::GAME_PFIELD_WIND) {
            acc += ff.dir_type.xyz() * str;
          }
          else if (ftype == bke::GAME_PFIELD_FORCE) {
            const float3 radial = (dist > 1e-4f) ? (rel / dist) : float3(0.0f, 0.0f, 1.0f);
            acc += radial * str;
          }
          else if (ftype == bke::GAME_PFIELD_VORTEX) {
            const float3 axis = ff.dir_type.xyz();
            const float3 radial_v = rel - axis * math::dot(rel, axis);
            const float r = math::length(radial_v);
            if (r > 1e-4f) {
              const float3 tang = math::normalize(math::cross(axis, radial_v));
              const float3 inflow = (-radial_v / r) * ff.params.w;
              acc += (tang + inflow) * str;
            }
          }
          else if (ftype == bke::GAME_PFIELD_TURBULENCE) {
            const float sc = 1.0f / std::max(0.05f, ff.params.w);
            acc += eval_curl_noise(rel, sc, time_off) * str;
          }
          else if (ftype == bke::GAME_PFIELD_DRAG) {
            extra_drag += std::max(0.0f, str);
          }
        }
        v += acc * dt;
        if (extra_drag > 1e-6f) {
          v *= expf(-extra_drag * dt);
        }
      }

      if (use_vf) {
        /* Vector field lives in emitter space for local-space emitters. */
        float3 f_vel = SampleVectorField(local ? p_emitter : p, vf_center) * m_vfStrength;
        if (local) {
          f_vel = emitter_rot * f_vel;
        }
        v = vf_tight ? (v * (1.0f - vf_blend) + f_vel * vf_blend) : (v + f_vel * dt);
      }

      if (use_morph) {
        /* Stable per-particle id (flags bits 1..31): the array index changes on compaction. */
        uint32_t h = (m_soa.flags[i] >> 1u) * 747796405u + 2891336453u;
        h = ((h >> ((h >> 28u) + 4u)) ^ h) * 277803737u;
        h = (h >> 22u) ^ h;
        const float3 target_ws = math::transform_point(m_morphTargetMatrix,
                                                       m_morphTable[h & morph_mask].xyz());
        v += ((target_ws - p) * m_morphStrength - v * m_morphDamping) * dt;
      }

      if (local) {
        m_soa.px[i] = p.x;
        m_soa.py[i] = p.y;
        m_soa.pz[i] = p.z;
      }
      m_soa.vx[i] = v.x;
      m_soa.vy[i] = v.y;
      m_soa.vz[i] = v.z;
    }
  });
}

void KX_ParticleEmitter::CollideCPU()
{
  const int n = m_soa.count;
  const bool has_sdf = !m_sdfGrid.empty();
  if (n <= 0 || (m_activeColliders.empty() && !has_sdf)) {
    return;
  }
  /* Particles are independent: split them in fixed chunks across threads. Collision sub-emitter
   * events are gathered per chunk and appended in chunk order, so the result does not depend on
   * the thread scheduling. */
  const bool want_events = (m_subEmitterTrigger & PART_GAME_SUBEMIT_COLLISION) != 0 &&
                           m_subEmitterOb != nullptr;
  constexpr int64_t chunk_size = 1024;
  const int64_t chunk_num = (n + chunk_size - 1) / chunk_size;
  std::vector<std::vector<SubEmitEvent>> chunk_events(want_events ? size_t(chunk_num) : 0);
  threading::parallel_for(IndexRange(chunk_num), 1, [&](const IndexRange chunks) {
    for (const int64_t c : chunks) {
      const int64_t start = c * chunk_size;
      const IndexRange range(start, std::min<int64_t>(chunk_size, n - start));
      std::vector<SubEmitEvent> *events = want_events ? &chunk_events[size_t(c)] : nullptr;
      CollideScene3D(m_activeColliders, range, events);
      CollideSDF3D(range, events);
    }
  });
  for (const std::vector<SubEmitEvent> &events : chunk_events) {
    for (const SubEmitEvent &ev : events) {
      if (!CanPushSubEmitEvent()) {
        return;
      }
      m_subEmitEvents.push_back(ev);
    }
  }
}

void KX_ParticleEmitter::IntegrateCPU(const KX_ParticleSimKernels &kernels,
                                      const KX_ParticleIntegrateParams &params)
{
  const int n = m_soa.count;
  constexpr int chunk_size = 4096; /* Multiple of 8 (AVX2 lanes). */
  if (n <= chunk_size) {
    kernels.integrate(m_soa, params);
    return;
  }
  /* Independent chunks; each one gets its own Brownian RNG stream. */
  const int chunk_num = (n + chunk_size - 1) / chunk_size;
  threading::parallel_for(IndexRange(chunk_num), 1, [&](const IndexRange chunks) {
    for (const int64_t c : chunks) {
      KX_ParticleIntegrateParams p = params;
      p.begin = int(c) * chunk_size;
      p.end = std::min(n, p.begin + chunk_size);
      p.rng_state = params.rng_state ^ (uint32_t(c + 1) * 0x9e3779b9u);
      kernels.integrate(m_soa, p);
    }
  });
}

bool KX_ParticleEmitter::CanPushSubEmitEvent()
{
  if (m_subEmitEvents.size() < SUB_EMIT_MAX_EVENTS) {
    return true;
  }
  if (!m_warnedSubEmitCap) {
    m_warnedSubEmitCap = true;
    CM_Warning("Game particles: '" << GetName() << "' produced more than " << SUB_EMIT_MAX_EVENTS
                                   << " sub-emitter events in one step, extra events are dropped.");
  }
  return false;
}

void KX_ParticleEmitter::TransformSoA(const float4x4 &mat)
{
  const float3x3 rot = float3x3(mat);
  for (int i = 0; i < m_soa.count; i++) {
    const float3 p = math::transform_point(mat, float3(m_soa.px[i], m_soa.py[i], m_soa.pz[i]));
    const float3 v = rot * float3(m_soa.vx[i], m_soa.vy[i], m_soa.vz[i]);
    m_soa.px[i] = p.x;
    m_soa.py[i] = p.y;
    m_soa.pz[i] = p.z;
    m_soa.vx[i] = v.x;
    m_soa.vy[i] = v.y;
    m_soa.vz[i] = v.z;
  }
}

void KX_ParticleEmitter::CompactCPU(const KX_ParticleSimKernels &kernels)
{
  /* Removes dead particles. With trails, the per-particle trail ring buffers must move together
   * with the SoA data, and the ring head of each live particle advances to its new position. */
  if (m_trailSegments >= 2) {
    const int stride = m_trailSegments + 1;
    const float min_d2 = m_trailMinDistance * m_trailMinDistance;
    int write = 0;
    for (int i = 0; i < m_soa.count; i++) {
      if (m_soa.age[i] < m_soa.life[i]) {
        float4 *tr = m_cpuTrails.data() + size_t(i) * size_t(stride);
        const float3 cur_p(m_soa.px[i], m_soa.py[i], m_soa.pz[i]);
        int head = std::clamp(int(tr[0].w + 0.5f), 0, stride - 1);
        const int prev_idx = (head == 0) ? (stride - 1) : (head - 1);
        const float3 prev_p = tr[prev_idx].xyz();
        const float3 d = cur_p - prev_p;
        if (min_d2 <= 1e-10f || math::dot(d, d) >= min_d2) {
          head = (head + 1 == stride) ? 0 : (head + 1);
          tr[0].w = float(head);
        }
        const float age_norm = std::clamp(m_soa.age[i] / m_soa.life[i], 0.0f, 1.0f);
        tr[head] = float4(cur_p, (head == 0) ? 0.0f : age_norm);
        if (write != i) {
          m_soa.px[write] = m_soa.px[i];
          m_soa.py[write] = m_soa.py[i];
          m_soa.pz[write] = m_soa.pz[i];
          m_soa.vx[write] = m_soa.vx[i];
          m_soa.vy[write] = m_soa.vy[i];
          m_soa.vz[write] = m_soa.vz[i];
          m_soa.age[write] = m_soa.age[i];
          m_soa.life[write] = m_soa.life[i];
          m_soa.size[write] = m_soa.size[i];
          m_soa.flags[write] = m_soa.flags[i];
          std::memcpy(m_cpuTrails.data() + size_t(write) * size_t(stride),
                      tr,
                      size_t(stride) * sizeof(float4));
        }
        write++;
      }
    }
    m_soa.count = write;
  }
  else {
    kernels.compact(m_soa);
  }
}

void KX_ParticleEmitter::Step(float dt,
                              const float3 &scene_gravity,
                              const std::vector<KX_ParticleSceneForceField> &scene_fields,
                              const std::vector<bke::GameParticleColliderData> &scene_colliders,
                              bool culled,
                              PHY_IPhysicsEnvironment *phys_env)
{
  UpdateOwnerTransform(dt);
  m_simTime += dt;
  /* Collision sub-emitter events only fire above this normal speed, so particles resting on or
   * stuck to a surface (re-colliding with one step of gravity) don't emit every step. */
  m_minImpactSpeed = std::max(0.5f, 2.5f * math::length(scene_gravity * m_gravityWeight) * dt);
  m_activeColliders = scene_colliders;
  if (m_part != nullptr) {
    m_morphStrength = std::max(0.0f, m_part->game.morph_strength);
    m_morphDamping = std::max(0.0f, m_part->game.morph_damping);
    m_vfStrength = std::max(0.0f, m_part->game.vector_field_strength);
    m_vfTightness = std::max(0.0f, m_part->game.vector_field_tightness);
  }

  m_activeForceFields.clear();
  if (!scene_fields.empty() && fabsf(m_effectorAllWeight) > 1e-6f) {
    for (const KX_ParticleSceneForceField &sf : scene_fields) {
      if (int(m_activeForceFields.size()) >= bke::GAME_PARTICLE_FORCE_FIELD_MAX_COUNT) {
        break;
      }
      if (m_effectorGroup != nullptr && sf.source_ob != nullptr &&
          !BKE_collection_has_object_recursive(const_cast<Collection *>(m_effectorGroup),
                                               const_cast<Object *>(sf.source_ob)))
      {
        continue;
      }
      float w = 0.0f;
      switch (sf.pfield_type) {
        case PFIELD_WIND:
          w = m_windWeight;
          break;
        case PFIELD_FORCE:
          w = m_forceWeight;
          break;
        case PFIELD_VORTEX:
          w = m_vortexWeight;
          break;
        case PFIELD_TURBULENCE:
          w = m_turbulenceWeight;
          break;
        case PFIELD_DRAG:
          w = m_dragWeight;
          break;
        default:
          continue;
      }
      const float weighted_str = sf.data.pos_strength.w * m_effectorAllWeight * w;
      if (fabsf(weighted_str) <= 1e-6f) {
        continue;
      }
      bke::GameParticleForceFieldData entry = sf.data;
      entry.pos_strength.w = weighted_str;
      m_activeForceFields.push_back(entry);
    }
  }

  if (culled && (m_gameFlag & PART_GAME_SIMULATE_CULLED) == 0) {
    return;
  }

  /* 1. Optional one-time CPU prewarm on first step so emitter starts in steady state. */
  if (m_prewarm && !m_prewarmDone && m_mode == PART_GAME_MODE_CPU) {
    m_prewarmDone = true;
    const float pw_dur = (m_prewarmTime > 0.0f) ? m_prewarmTime : m_lifetimeSec;
    const int pw_steps = std::clamp(int(std::ceil(pw_dur * 30.0f)), 2, 120);
    const float pw_dt = pw_dur / float(pw_steps);
    const KX_ParticleSimKernels &kernels = KX_ParticleSimGetKernels();
    for (int s = 0; s < pw_steps; s++) {
      if (m_emission == PART_GAME_EMIT_CONTINUOUS) {
        m_spawnAccum += m_rate * pw_dt;
        const int sp = int(m_spawnAccum);
        m_spawnAccum -= float(sp);
        if (sp > 0) {
          SpawnCPUFromTable(sp);
        }
      }
      if (m_soa.count > 0) {
        /* Local-space particles are simulated in world space (see the main step below). */
        if (m_localSpace) {
          TransformSoA(m_worldMatrix);
        }
        KX_ParticleIntegrateParams p;
        p.gx = scene_gravity.x * m_gravityWeight;
        p.gy = scene_gravity.y * m_gravityWeight;
        p.gz = scene_gravity.z * m_gravityWeight;
        p.dt = pw_dt;
        p.drag_decay = expf(-m_dragFactor * pw_dt) * std::max(0.0f, 1.0f - m_damping * pw_dt);
        p.brownian_scale = m_brownianFactor * pw_dt;
        p.rng_state = NextRng();
        kernels.integrate(m_soa, p);
        if (m_collision == PART_GAME_COLLISION_SCENE_3D ||
            m_collision == PART_GAME_COLLISION_DEPTH_AND_3D)
        {
          CollideCPU();
        }
        if (m_localSpace) {
          TransformSoA(math::invert(m_worldMatrix));
        }
        CompactCPU(kernels);
      }
    }
  }

  /* 2. Compute spawn count for this sub-step (time rate + distance rate). */
  int to_spawn = 0;
  int dist_spawns = 0;
  if (m_active) {
    if (m_emission == PART_GAME_EMIT_CONTINUOUS) {
      m_spawnAccum += m_rate * dt;
      to_spawn = int(m_spawnAccum);
      m_spawnAccum -= float(to_spawn);
    }
    else if (m_emission == PART_GAME_EMIT_BURST_ON_START && !m_burstDone) {
      to_spawn = m_burstCount;
      m_burstDone = true;
    }
    if (m_rateOverDistance > 0.0f && !m_localSpace) {
      const float move_dist = math::length(m_lastStepDelta);
      if (move_dist > 1e-5f) {
        m_distAccum += move_dist * m_rateOverDistance;
        dist_spawns = int(m_distAccum);
        m_distAccum -= float(dist_spawns);
      }
    }
  }

  if (m_mode == PART_GAME_MODE_CPU) {
    if (to_spawn > 0) {
      SpawnCPUFromTable(to_spawn);
    }
    if (dist_spawns > 0) {
      for (int di = 0; di < dist_spawns; di++) {
        const float u = 1.0f - (float(di) + 0.5f) / float(dist_spawns);
        SpawnCPUFromTable(1, m_lastStepDelta * u);
      }
    }
    if (m_soa.count > 0) {
      /* Local-space particles are stored in emitter space. Forces, gravity, morph targets and all
       * colliders are world-space, so ApplyForcesCPU() moves them to world space and they are
       * converted back before compaction (trails are stored in emitter space too). */
      const float4x4 world_to_emitter = m_localSpace ? math::invert(m_worldMatrix) :
                                                       float4x4::identity();
      ApplyForcesCPU(dt, m_simTime * 0.6f);
      KX_ParticleIntegrateParams params;
      params.gx = scene_gravity.x * m_gravityWeight;
      params.gy = scene_gravity.y * m_gravityWeight;
      params.gz = scene_gravity.z * m_gravityWeight;
      params.dt = dt;
      /* Exact exponential drag decay stays stable at large dt (§5.1). */
      const float damp_factor = std::max(0.0f, 1.0f - m_damping * dt);
      params.drag_decay = expf(-m_dragFactor * dt) * damp_factor;
      /* Brownian is a random force like in Blender (and the GPU backend): dv = rand * f * dt. */
      params.brownian_scale = m_brownianFactor * std::max(0.0f, dt);
      params.rng_state = NextRng();

      const KX_ParticleSimKernels &kernels = KX_ParticleSimGetKernels();
      IntegrateCPU(kernels, params);
      if (m_collision == PART_GAME_COLLISION_BULLET && phys_env != nullptr && m_rayBudget > 0) {
        CollideBullet(phys_env, dt);
      }
      else if (m_collision == PART_GAME_COLLISION_SCENE_3D ||
               m_collision == PART_GAME_COLLISION_DEPTH_AND_3D)
      {
        CollideCPU();
      }
      if ((m_subEmitterTrigger & PART_GAME_SUBEMIT_DEATH) != 0 && m_subEmitterOb != nullptr) {
        for (int i = 0; i < m_soa.count; i++) {
          if (m_soa.age[i] >= m_soa.life[i]) {
            if (!CanPushSubEmitEvent()) {
              break;
            }
            m_subEmitEvents.push_back(
                SubEmitEvent{float3(m_soa.px[i], m_soa.py[i], m_soa.pz[i]),
                             float3(m_soa.vx[i], m_soa.vy[i], m_soa.vz[i]) *
                                 m_subEmitterInheritVel});
          }
        }
      }
      if (m_localSpace) {
        TransformSoA(world_to_emitter);
      }
      CompactCPU(kernels);
    }
  }
  else if (m_mode == PART_GAME_MODE_GPU) {
    m_gpuPendingSpawns += uint32_t(to_spawn + dist_spawns);
    m_gpuAccumDt += dt;
    m_lastGravity = scene_gravity * m_gravityWeight;
  }
  else if (m_mode == PART_GAME_MODE_MIXED) {
    if (to_spawn > 0) {
      Burst(to_spawn);
    }
    if (dist_spawns > 0) {
      const float3x3 rot3 = float3x3(m_worldMatrix);
      for (int di = 0; di < dist_spawns; di++) {
        const float u = 1.0f - (float(di) + 0.5f) / float(dist_spawns);
        float3 lp, ln, lt;
        SampleEmissionPoint(lp, ln, lt);
        const float3 wp = math::transform_point(m_worldMatrix, lp) + m_lastStepDelta * u;
        float3 wn = rot3 * ln;
        const float wn_len = math::length(wn);
        wn = (wn_len > 1e-6f) ? (wn / wn_len) : float3(0.0f, 0.0f, 1.0f);
        float3 wt = rot3 * lt;
        const float wt_len = math::length(wt);
        wt = (wt_len > 1e-6f) ? (wt / wt_len) : float3(1.0f, 0.0f, 0.0f);
        float3 vel = wn * m_normalFactor + wt * m_tangentFactor + m_ownerVelocity * m_objectFactor;
        if (m_factorRandom > 0.0f) {
          vel += float3(NextRandM11(), NextRandM11(), NextRandM11()) * m_factorRandom;
        }
        const float sz = std::max(1e-4f, m_size * (1.0f - m_sizeRandom * NextRand01()));
        const float life = std::max(1e-3f, m_lifetimeSec * (1.0f - m_lifetimeRandom * NextRand01()));
        bke::GameParticle rec;
        rec.pos_size = float4(wp, sz);
        rec.vel_age = float4(vel, life);
        m_mixedSpawnRing.push_back(rec);
      }
    }
    m_gpuAccumDt += dt;
    m_lastGravity = scene_gravity * m_gravityWeight;
  }
}

void KX_ParticleEmitter::PackAndSubmit(const float3 &cam_pos,
                                       const float3 &cam_fwd,
                                       bool sort_material)
{
  if (m_obOrig == nullptr || m_part == nullptr) {
    return;
  }

  bke::GameParticleObjectRuntime &rt = bke::game_particles_runtime_ensure(
      *const_cast<Object *>(m_obOrig));
  rt.active = true;
  bke::GameParticleEmitterState &req = rt.find_or_add(m_part, m_psysIndex);
  req.part = m_part;
  req.capacity = uint32_t(m_capacity);
  req.seed = m_seed;
  req.lifetime_frames = m_lifetimeFrames;
  req.mode = m_mode;
  req.billboard_align = m_billboardAlign;
  req.soft_fade = m_softFade;
  req.spherical_normals = m_sphericalNormals;
  req.size_over_life_start = m_sizeOverLifeStart;
  req.size_over_life_end = m_sizeOverLifeEnd;
  req.angular_velocity = m_angularVelocity;
  req.angular_velocity_random = m_angularVelocityRandom;
  req.wind = float3(0.0f);
  req.turbulence_strength = m_turbulenceStrength;
  req.turbulence_scale = m_turbulenceScale;
  req.sim_time = m_simTime;
  req.trail_segments = m_trailSegments;
  req.trail_width = m_trailWidth;
  req.trail_min_distance = m_trailMinDistance;
  req.trail_taper = m_trailTaper;
  req.sub_emitter_ob = m_subEmitterOb;
  req.sub_emitter_trigger = m_subEmitterTrigger;
  req.sub_emitter_count = m_subEmitterCount;
  req.sub_emitter_inherit_vel = m_subEmitterInheritVel;
  req.force_fields = m_activeForceFields;
  req.lifetime_sec = m_lifetimeSec;
  req.collision = m_collision;
  req.collision_response = m_collisionResponse;
  req.restitution = m_restitution;
  req.friction = m_friction;
  req.cast_shadow = (m_gameFlag & PART_GAME_CAST_SHADOW) != 0;
  req.bound_radius = m_boundRadius;
  req.local_space = m_localSpace;
  req.sort_back_to_front = sort_material;
  req.clear_requested = m_clearRequested;
  m_clearRequested = false;

  if (m_mode == PART_GAME_MODE_CPU) {
    const int n = m_soa.count;
    req.cpu_particles.resize(size_t(n));
    if (sort_material && n > 1) {
      /* Single-pass IEEE-754 monotonic float->uint16 key for -depth (farthest -> smallest key)
       * fed into a 2-pass 8-bit LSD radix sort without a separate min/max pre-pass. */
      uint32_t counts0[256] = {};
      uint32_t counts1[256] = {};
      /* View depth = dot(p_world - cam_pos, cam_fwd). Local-space particles store emitter-local
       * positions, so fold the emitter matrix into the axis/bias:
       * dot(M * p - cam_pos, fwd) = dot(p, M3^T * fwd) + dot(T - cam_pos, fwd). */
      float3 sort_axis = cam_fwd;
      float sort_bias = -math::dot(cam_pos, cam_fwd);
      if (m_localSpace) {
        sort_axis = float3(math::dot(float3(m_worldMatrix[0].xyz()), cam_fwd),
                           math::dot(float3(m_worldMatrix[1].xyz()), cam_fwd),
                           math::dot(float3(m_worldMatrix[2].xyz()), cam_fwd));
        sort_bias = math::dot(float3(m_worldMatrix[3].xyz()) - cam_pos, cam_fwd);
      }
      threading::parallel_for(IndexRange(n), 8192, [&](const IndexRange range) {
        for (const int64_t i : range) {
          const float neg_d = -(m_soa.px[i] * sort_axis.x + m_soa.py[i] * sort_axis.y +
                                m_soa.pz[i] * sort_axis.z + sort_bias);
          uint32_t u;
          std::memcpy(&u, &neg_d, sizeof(u));
          const uint32_t sortable = (u & 0x80000000u) ? ~u : (u ^ 0x80000000u);
          m_sortA[i] = SortEntry{uint16_t(sortable >> 16), uint32_t(i)};
        }
      });
      for (int i = 0; i < n; i++) {
        const uint16_t key = m_sortA[i].key;
        counts0[key & 0xFFu]++;
        counts1[(key >> 8) & 0xFFu]++;
      }

      /* Prefix sums for both passes. */
      uint32_t off0[256];
      uint32_t off1[256];
      uint32_t sum0 = 0;
      uint32_t sum1 = 0;
      for (int b = 0; b < 256; b++) {
        off0[b] = sum0;
        sum0 += counts0[b];
        off1[b] = sum1;
        sum1 += counts1[b];
      }

      /* Pass 0: low 8 bits (m_sortA -> m_sortB). */
      for (int i = 0; i < n; i++) {
        const SortEntry &e = m_sortA[i];
        m_sortB[off0[e.key & 0xFFu]++] = e;
      }
      /* Pass 1: high 8 bits (m_sortB -> m_sortA). */
      for (int i = 0; i < n; i++) {
        const SortEntry &e = m_sortB[i];
        m_sortA[off1[(e.key >> 8) & 0xFFu]++] = e;
      }

      /* Gather sorted particles directly into BKE runtime buffer. */
      const int trail_stride = (m_trailSegments >= 2) ? (m_trailSegments + 1) : 0;
      if (trail_stride > 0) {
        req.cpu_trails.resize(size_t(n) * size_t(trail_stride));
      }
      else {
        req.cpu_trails.clear();
      }
      threading::parallel_for(IndexRange(n), 4096, [&](const IndexRange range) {
        for (const int64_t i : range) {
          const uint32_t src = m_sortA[i].idx;
          req.cpu_particles[i].pos_size = float4(
              m_soa.px[src], m_soa.py[src], m_soa.pz[src], m_soa.size[src]);
          const float age_norm = std::clamp(m_soa.age[src] / m_soa.life[src], 0.0f, 1.0f);
          req.cpu_particles[i].vel_age = float4(
              m_soa.vx[src], m_soa.vy[src], m_soa.vz[src], age_norm);
          if (trail_stride > 0) {
            std::memcpy(req.cpu_trails.data() + size_t(i) * size_t(trail_stride),
                        m_cpuTrails.data() + size_t(src) * size_t(trail_stride),
                        size_t(trail_stride) * sizeof(float4));
          }
        }
      });
    }
    else {
      const int trail_stride = (m_trailSegments >= 2) ? (m_trailSegments + 1) : 0;
      threading::parallel_for(IndexRange(n), 4096, [&](const IndexRange range) {
        for (const int64_t i : range) {
          req.cpu_particles[i].pos_size = float4(
              m_soa.px[i], m_soa.py[i], m_soa.pz[i], m_soa.size[i]);
          const float age_norm = std::clamp(m_soa.age[i] / m_soa.life[i], 0.0f, 1.0f);
          req.cpu_particles[i].vel_age = float4(
              m_soa.vx[i], m_soa.vy[i], m_soa.vz[i], age_norm);
        }
      });
      if (trail_stride > 0) {
        const size_t total = size_t(n) * size_t(trail_stride);
        req.cpu_trails.resize(total);
        if (total > 0) {
          std::memcpy(req.cpu_trails.data(), m_cpuTrails.data(), total * sizeof(float4));
        }
      }
      else {
        req.cpu_trails.clear();
      }
    }
    req.count = uint32_t(n);
  }
  else {
    req.gpu_spawn_count = m_gpuPendingSpawns;
    req.gpu_dt = m_gpuAccumDt;
    req.emitter_to_world = m_worldMatrix;
    req.emitter_velocity = m_ownerVelocity;
    if (req.emit_table.empty() && !m_emitTable.empty()) {
      const size_t n_vec4 = m_emitTable.size() * 3;
      req.emit_table.resize(n_vec4);
      std::memcpy(req.emit_table.data(), m_emitTable.data(), n_vec4 * sizeof(float4));
      req.emit_table_count = uint32_t(m_emitTable.size());
    }
    /* Transfer pending spawn records directly into the BKE runtime state (zero copy).
     * Mixed: all spawns. GPU: explicit bursts only (table spawns use gpu_spawn_count). */
    req.mixed_spawns.swap(m_mixedSpawnRing);
    m_mixedSpawnRing.clear();
    req.drag = m_dragFactor;
    req.gravity = m_lastGravity;
    req.brownian = m_brownianFactor;
    req.damping = m_damping;
    req.normal_factor = m_normalFactor;
    req.object_factor = m_objectFactor;
    req.factor_random = m_factorRandom;
    req.tangent_factor = m_tangentFactor;
    req.particle_size = m_size;
    req.size_random = m_sizeRandom;
    req.lifetime_sec = m_lifetimeSec;
    req.lifetime_random = m_lifetimeRandom;
    req.emission_shape = m_emissionShape;
    req.shape_emit_from_shell = m_shapeEmitFromShell;
    req.shape_radius = m_shapeRadius;
    req.shape_inner_radius = m_shapeInnerRadius;
    req.shape_angle = m_shapeAngle;
    req.shape_length = m_shapeLength;
    req.shape_box_size = m_shapeBoxSize;
    req.colliders = m_activeColliders;
    if (req.morph_table.empty() && !m_morphTable.empty()) {
      req.morph_table = m_morphTable;
      req.morph_table_count = uint32_t(m_morphTable.size());
    }
    req.morph_target_to_world = m_morphTargetMatrix;
    req.morph_strength = m_morphStrength;
    req.morph_damping = m_morphDamping;
    if (req.vf_grid.empty() && !m_vfGrid.empty()) {
      req.vf_grid = m_vfGrid;
      req.vf_res = m_vfRes;
    }
    req.vf_center = m_localSpace ? float3(0.0f) : GetWorldCenter();
    req.vf_bounds = m_vfBounds;
    req.vf_strength = m_vfStrength;
    req.vf_tightness = m_vfTightness;
    const bool use_sdf = !m_sdfGrid.empty() && m_sdfRes.x > 0 &&
                         (m_collision == PART_GAME_COLLISION_SCENE_3D ||
                          m_collision == PART_GAME_COLLISION_DEPTH_AND_3D);
    req.sdf_enabled = use_sdf;
    if (use_sdf) {
      if (req.sdf_grid.empty()) {
        req.sdf_grid = m_sdfGrid;
        req.sdf_res = m_sdfRes;
        req.sdf_bmin = m_sdfBmin;
        req.sdf_inv_size = m_sdfInvSize;
      }
      req.sdf_local_to_world = m_sdfLocalToWorld;
      req.sdf_world_to_local = math::invert(m_sdfLocalToWorld);
    }
    req.local_space = m_localSpace;
    req.emitter_prev_delta = (m_rateOverDistance > 0.0f && !m_localSpace) ? m_lastStepDelta :
                                                                            float3(0.0f);
    if (m_prewarm && !m_prewarmDone && m_mode == PART_GAME_MODE_GPU) {
      m_prewarmDone = true;
      const float pw_dur = (m_prewarmTime > 0.0f) ? m_prewarmTime : m_lifetimeSec;
      const int pw_steps = std::clamp((int(std::ceil(pw_dur * 24.0f)) + 1) & ~1, 2, 48);
      req.prewarm_steps = pw_steps;
      req.prewarm_dt = pw_dur / float(pw_steps);
      req.prewarm_spawns_per_step = std::max(1, int(m_rate * req.prewarm_dt));
    }
    else {
      req.prewarm_steps = 0;
      req.prewarm_dt = 0.0f;
      req.prewarm_spawns_per_step = 0;
    }
    m_gpuPendingSpawns = 0;
    m_gpuAccumDt = 0.0f;
  }

  req.submitted = true;
}

#ifdef WITH_PYTHON

PyTypeObject KX_ParticleEmitter::Type = {
    PyVarObject_HEAD_INIT(nullptr, 0) "KX_ParticleEmitter",
    sizeof(EXP_PyObjectPlus_Proxy),
    0,
    py_base_dealloc,
    0,
    0,
    0,
    0,
    py_base_repr,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    Methods,
    0,
    0,
    &EXP_Value::Type,
    0,
    0,
    0,
    0,
    0,
    0,
    py_base_new};

PyMethodDef KX_ParticleEmitter::Methods[] = {
    EXP_PYMETHODTABLE(KX_ParticleEmitter, burst),
    EXP_PYMETHODTABLE_NOARGS(KX_ParticleEmitter, clear),
    {nullptr, nullptr}};

PyAttributeDef KX_ParticleEmitter::Attributes[] = {
    EXP_PYATTRIBUTE_RW_FUNCTION("active", KX_ParticleEmitter, pyattr_get_active, pyattr_set_active),
    EXP_PYATTRIBUTE_RW_FUNCTION("rate", KX_ParticleEmitter, pyattr_get_rate, pyattr_set_rate),
    EXP_PYATTRIBUTE_RO_FUNCTION("mode", KX_ParticleEmitter, pyattr_get_mode),
    EXP_PYATTRIBUTE_RO_FUNCTION("count", KX_ParticleEmitter, pyattr_get_count),
    EXP_PYATTRIBUTE_NULL};

EXP_PYMETHODDEF_DOC_VARARGS(KX_ParticleEmitter,
                            burst,
                            "burst(count[, position, velocity])\n"
                            "Spawn particles immediately from the emission table or at an explicit position/velocity.\n")
{
  int count = 0;
  PyObject *py_pos = nullptr;
  PyObject *py_vel = nullptr;
  if (!PyArg_ParseTuple(args, "i|OO:burst", &count, &py_pos, &py_vel)) {
    return nullptr;
  }
  if (count <= 0) {
    Py_RETURN_NONE;
  }
  if (py_pos != nullptr) {
    MT_Vector3 pos(0.0f, 0.0f, 0.0f);
    MT_Vector3 vel(0.0f, 0.0f, 0.0f);
    if (!PyVecTo(py_pos, pos)) {
      return nullptr;
    }
    if (py_vel != nullptr && !PyVecTo(py_vel, vel)) {
      return nullptr;
    }
    BurstExplicit(count,
                  float3(float(pos[0]), float(pos[1]), float(pos[2])),
                  float3(float(vel[0]), float(vel[1]), float(vel[2])));
  }
  else {
    Burst(count);
  }
  Py_RETURN_NONE;
}

EXP_PYMETHODDEF_DOC_NOARGS(KX_ParticleEmitter,
                           clear,
                           "clear()\n"
                           "Kill all live particles in this emitter.\n")
{
  Clear();
  Py_RETURN_NONE;
}

PyObject *KX_ParticleEmitter::pyattr_get_active(EXP_PyObjectPlus *self_v,
                                                const EXP_PYATTRIBUTE_DEF * /*attrdef*/)
{
  KX_ParticleEmitter *self = static_cast<KX_ParticleEmitter *>(self_v);
  return PyBool_FromLong(self->IsActive());
}

int KX_ParticleEmitter::pyattr_set_active(EXP_PyObjectPlus *self_v,
                                          const EXP_PYATTRIBUTE_DEF * /*attrdef*/,
                                          PyObject *value)
{
  KX_ParticleEmitter *self = static_cast<KX_ParticleEmitter *>(self_v);
  const int val = PyObject_IsTrue(value);
  if (val == -1) {
    return PY_SET_ATTR_FAIL;
  }
  self->SetActive(val != 0);
  return PY_SET_ATTR_SUCCESS;
}

PyObject *KX_ParticleEmitter::pyattr_get_rate(EXP_PyObjectPlus *self_v,
                                              const EXP_PYATTRIBUTE_DEF * /*attrdef*/)
{
  KX_ParticleEmitter *self = static_cast<KX_ParticleEmitter *>(self_v);
  return PyFloat_FromDouble(self->GetRate());
}

int KX_ParticleEmitter::pyattr_set_rate(EXP_PyObjectPlus *self_v,
                                        const EXP_PYATTRIBUTE_DEF * /*attrdef*/,
                                        PyObject *value)
{
  KX_ParticleEmitter *self = static_cast<KX_ParticleEmitter *>(self_v);
  const double val = PyFloat_AsDouble(value);
  if (val == -1.0 && PyErr_Occurred()) {
    return PY_SET_ATTR_FAIL;
  }
  self->SetRate(float(val));
  return PY_SET_ATTR_SUCCESS;
}

PyObject *KX_ParticleEmitter::pyattr_get_mode(EXP_PyObjectPlus *self_v,
                                              const EXP_PYATTRIBUTE_DEF * /*attrdef*/)
{
  KX_ParticleEmitter *self = static_cast<KX_ParticleEmitter *>(self_v);
  switch (self->GetMode()) {
    case PART_GAME_MODE_GPU:
      return PyUnicode_FromString("GPU");
    case PART_GAME_MODE_MIXED:
      return PyUnicode_FromString("MIXED");
    case PART_GAME_MODE_CPU:
    default:
      return PyUnicode_FromString("CPU");
  }
}

PyObject *KX_ParticleEmitter::pyattr_get_count(EXP_PyObjectPlus *self_v,
                                               const EXP_PYATTRIBUTE_DEF * /*attrdef*/)
{
  KX_ParticleEmitter *self = static_cast<KX_ParticleEmitter *>(self_v);
  return PyLong_FromLong(self->GetCount());
}

#endif
