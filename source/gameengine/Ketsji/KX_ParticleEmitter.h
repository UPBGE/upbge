/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <cstdint>
#include <vector>

#include "BKE_game_particles.hh"
#include "BLI_index_range.hh"
#include "BLI_math_matrix_types.hh"
#include "BLI_math_vector_types.hh"
#include "EXP_Value.h"
#include "KX_ParticleSim.h"

namespace blender {
struct Collection;
struct Mesh;
struct Object;
struct ParticleSettings;
}

/* Scene Force Field collected once per step by KX_ParticleManager. */
struct KX_ParticleSceneForceField {
  blender::bke::GameParticleForceFieldData data;
  const blender::Object *source_ob = nullptr;
  int pfield_type = 0; /* ePFieldType */
};

class KX_GameObject;
class PHY_IPhysicsEnvironment;
class KX_Scene;

/* Baked surface/volume spawn point: 3 x float4 = 48 bytes (matches §4.2). */
struct KX_ParticleEmitPoint {
  blender::float4 pos;     /* xyz object-space position, w unused */
  blender::float4 normal;  /* xyz object-space normal, w unused */
  blender::float4 tangent; /* xyz object-space tangent, w unused */
};

static_assert(sizeof(KX_ParticleEmitPoint) == 48, "KX_ParticleEmitPoint must be 48 bytes");

class KX_ParticleEmitter : public EXP_Value {
  Py_Header

 private:
  KX_GameObject *m_owner;
  const blender::Object *m_obOrig;
  const blender::ParticleSettings *m_part;
  /* Index of the particle system on the object (runtime/render key together with m_part). */
  int m_psysIndex;

  /* Runtime settings copied at conversion (zero DNA chase per frame). */
  short m_mode;
  short m_emission;
  short m_billboardAlign;
  short m_collision;
  short m_collisionResponse;
  short m_gameFlag;
  int m_capacity;
  uint32_t m_seed;
  int m_rayBudget;
  int m_collisionMask;
  float m_cullDistance;
  float m_restitution;
  float m_friction;
  float m_softFade;
  float m_sphericalNormals;
  float m_sizeOverLifeStart;
  float m_sizeOverLifeEnd;
  float m_angularVelocity;
  float m_angularVelocityRandom;
  float m_effectorAllWeight;
  float m_windWeight;
  float m_forceWeight;
  float m_vortexWeight;
  float m_turbulenceWeight;
  float m_dragWeight;
  const blender::Collection *m_effectorGroup;
  float m_turbulenceStrength;
  float m_turbulenceScale;
  int m_trailSegments;
  float m_trailWidth;
  float m_trailMinDistance;
  float m_trailTaper;
  const blender::Object *m_subEmitterOb;
  short m_subEmitterTrigger;
  short m_subEmitterCount;
  float m_subEmitterInheritVel;
  short m_emissionShape;
  short m_shapeEmitFromShell;
  float m_shapeRadius;
  float m_shapeInnerRadius;
  float m_shapeAngle;
  float m_shapeLength;
  blender::float3 m_shapeBoxSize;
  bool m_localSpace;
  bool m_prewarm;
  bool m_prewarmDone;
  float m_prewarmTime;
  float m_rateOverDistance;
  float m_distAccum;
  blender::float3 m_lastStepDelta;
  const blender::Object *m_morphTargetOb;
  float m_morphStrength;
  float m_morphDamping;
  blender::float4x4 m_morphTargetMatrix;
  std::vector<blender::float4> m_morphTable;
  short m_vfType;
  short m_vfResParam;
  float m_vfStrength;
  float m_vfTightness;
  blender::float3 m_vfBounds;
  blender::int3 m_vfRes;
  std::vector<blender::float4> m_vfGrid;
  const blender::Object *m_sdfColliderOb;
  int m_sdfResParam;
  blender::int3 m_sdfRes;
  blender::float3 m_sdfBmin;
  blender::float3 m_sdfInvSize;
  blender::float4x4 m_sdfLocalToWorld;
  std::vector<blender::float4> m_sdfGrid;
  float m_simTime;

  float m_rate;
  float m_lifetimeSec;
  float m_lifetimeRandom;
  float m_lifetimeFrames;
  float m_normalFactor;
  float m_objectFactor;
  float m_factorRandom;
  float m_tangentFactor;
  float m_size;
  float m_sizeRandom;
  float m_dragFactor;
  float m_brownianFactor;
  float m_damping;
  float m_gravityWeight;
  int m_burstCount;
  float m_boundRadius;

  bool m_active;
  bool m_burstDone;
  bool m_clearRequested;
  float m_spawnAccum;
  uint32_t m_rngState;

  /* Owner world transform and velocity tracked across sub-steps. */
  blender::float4x4 m_worldMatrix;
  blender::float3 m_prevOwnerPos;
  blender::float3 m_ownerVelocity;
  bool m_hasPrevPos;

  /* Baked power-of-2 emission table (up to 4096 entries). */
  std::vector<KX_ParticleEmitPoint> m_emitTable;

  /* CPU backend state and persistent staging buffer (zero per-frame allocs). */
  struct SortEntry {
    uint16_t key;
    uint32_t idx;
  };
  KX_ParticleSoA m_soa;
  std::vector<blender::float4> m_cpuTrails;
  std::vector<SortEntry> m_sortA;
  std::vector<SortEntry> m_sortB;

 public:
  struct SubEmitEvent {
    blender::float3 pos;
    blender::float3 vel;
  };

 private:
  std::vector<SubEmitEvent> m_subEmitEvents;

  /* GPU / Mixed accumulated state across logic sub-steps. */
  uint32_t m_gpuPendingSpawns;
  float m_gpuAccumDt;
  blender::float3 m_lastGravity = blender::float3(0.0f, 0.0f, -9.81f);
  std::vector<blender::bke::GameParticleForceFieldData> m_activeForceFields;
  std::vector<blender::bke::GameParticleColliderData> m_activeColliders;
  std::vector<blender::bke::GameParticle> m_mixedSpawnRing;

  /* Bullet collision round-robin cursor (used in Phase 7). */
  int m_rayCursor;
  /* Minimum incoming normal speed counted as a collision impact (set every Step). */
  float m_minImpactSpeed = 0.5f;
  /* CPU sub-emitter events kept per step (the GPU path has the same limit in its shaders). */
  static constexpr size_t SUB_EMIT_MAX_EVENTS = 256;
  bool m_warnedSubEmitCap = false;
  /* Running id stored in KX_ParticleSoA::flags bits 1..31 of each spawned CPU particle. */
  uint32_t m_spawnId = 0;
  uint32_t NextSpawnId()
  {
    return (m_spawnId++ & 0x7FFFFFFFu) << 1u;
  }

  uint32_t NextRng();
  float NextRand01();
  float NextRandM11();
  void UpdateOwnerMatrix();
  void UpdateOwnerTransform(float dt);
  void SampleEmissionPoint(blender::float3 &out_pos,
                           blender::float3 &out_nor,
                           blender::float3 &out_tan);
  void SpawnCPUFromTable(int count, const blender::float3 &pos_offset = blender::float3(0.0f));
  void SpawnCPUExplicit(int count, const blender::float3 &pos, const blender::float3 &vel);
  void CollideBullet(PHY_IPhysicsEnvironment *phys_env, float dt);
  /** Analytic 3D colliders + SDF collider for all CPU particles, multi-threaded. */
  void CollideCPU();
  /* Per-range collision workers used by CollideCPU(); `events` collects collision sub-emitter
   * events (nullptr when not needed). */
  void CollideScene3D(const std::vector<blender::bke::GameParticleColliderData> &colliders,
                      blender::IndexRange range,
                      std::vector<SubEmitEvent> *events);
  void CollideSDF3D(blender::IndexRange range, std::vector<SubEmitEvent> *events);
  void CompactCPU(const KX_ParticleSimKernels &kernels);
  /** Emitter turbulence, scene force fields, vector field and morph target for every CPU
   * particle, in parallel. Local-space particles are left in world space (see Step()). */
  void ApplyForcesCPU(float dt, float time_off);
  /** Multi-threaded KX_ParticleSimKernels::integrate over the live CPU particles. */
  void IntegrateCPU(const KX_ParticleSimKernels &kernels, const KX_ParticleIntegrateParams &params);
  /** True if another sub-emitter event fits this step, warns once when the limit is hit. */
  bool CanPushSubEmitEvent();
  /** Transforms live CPU particle positions (as points) and velocities (as directions). */
  void TransformSoA(const blender::float4x4 &mat);

 public:
  KX_ParticleEmitter(KX_GameObject *owner,
                     const blender::Object *ob_orig,
                     const blender::ParticleSettings *part,
                     int psys_index,
                     const blender::Mesh *eval_mesh,
                     float scene_fps);
  virtual ~KX_ParticleEmitter();

  /**
   * Create an independent emitter for a replicated game object (addObject / dupli groups).
   * Baked tables are shared by copy, runtime state starts empty. The returned emitter holds
   * one reference owned by the caller.
   */
  KX_ParticleEmitter *GetReplicaFor(KX_GameObject *owner, const blender::Object *ob_orig);

  virtual std::string GetName() override;

  void BakeEmissionTable(const blender::Mesh *eval_mesh);
  void BakeMorphTable();
  void BuildVectorField();
  void BakeSDFGrid();
  blender::float3 SampleVectorField(const blender::float3 &pos_ws,
                                    const blender::float3 &center) const;
  const blender::Object *GetMorphTargetObject() const { return m_morphTargetOb; }
  const blender::Object *GetSDFColliderObject() const { return m_sdfColliderOb; }
  void SetSDFColliderMatrix(const blender::float4x4 &mat) { m_sdfLocalToWorld = mat; }
  void SetMorphTargetMatrix(const blender::float4x4 &mat) { m_morphTargetMatrix = mat; }
  void Step(float dt,
            const blender::float3 &scene_gravity,
            const std::vector<KX_ParticleSceneForceField> &scene_fields,
            const std::vector<blender::bke::GameParticleColliderData> &scene_colliders,
            bool culled,
            PHY_IPhysicsEnvironment *phys_env = nullptr);
  void PackAndSubmit(const blender::float3 &cam_pos,
                     const blender::float3 &cam_fwd,
                     bool sort_material);

  /* Accessors */
  KX_GameObject *GetOwner() const { return m_owner; }
  /**
   * Called when the owner game object is removed. Python may still hold a reference to this
   * emitter, so it must stop touching the (soon freed) owner.
   */
  void DetachOwner()
  {
    m_owner = nullptr;
    m_active = false;
  }
  const blender::Object *GetOrigObject() const { return m_obOrig; }
  const blender::ParticleSettings *GetParticleSettings() const { return m_part; }
  short GetMode() const { return m_mode; }
  short GetGameFlag() const { return m_gameFlag; }
  float GetCullDistance() const { return m_cullDistance; }
  float GetBoundRadius() const { return m_boundRadius; }
  const blender::float3 GetWorldCenter() const;
  bool IsActive() const { return m_active; }
  void SetActive(bool active) { m_active = active; }
  float GetRate() const { return m_rate; }
  void SetRate(float rate) { m_rate = rate > 0.0f ? rate : 0.0f; }
  int GetCount() const;

  void Burst(int count);
  void BurstExplicit(int count, const blender::float3 &pos, const blender::float3 &vel);
  void Clear();

  const blender::Object *GetSubEmitterObject() const { return m_subEmitterOb; }
  short GetSubEmitterCount() const { return m_subEmitterCount; }
  std::vector<SubEmitEvent> &GetSubEmitEvents() { return m_subEmitEvents; }

#ifdef WITH_PYTHON
  EXP_PYMETHOD_DOC_VARARGS(KX_ParticleEmitter, burst);
  EXP_PYMETHOD_DOC_NOARGS(KX_ParticleEmitter, clear);

  static PyObject *pyattr_get_active(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef);
  static int pyattr_set_active(EXP_PyObjectPlus *self_v,
                               const EXP_PYATTRIBUTE_DEF *attrdef,
                               PyObject *value);
  static PyObject *pyattr_get_rate(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef);
  static int pyattr_set_rate(EXP_PyObjectPlus *self_v,
                             const EXP_PYATTRIBUTE_DEF *attrdef,
                             PyObject *value);
  static PyObject *pyattr_get_mode(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef);
  static PyObject *pyattr_get_count(EXP_PyObjectPlus *self_v, const EXP_PYATTRIBUTE_DEF *attrdef);
#endif
};
