/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "KX_ParticleManager.h"

#include <algorithm>

#include "BKE_game_particles.hh"
#include "BKE_material.hh"
#include "BLI_math_vector.hh"
#include "DNA_material_types.h"
#include "DNA_object_force_types.h"
#include "DNA_object_types.h"
#include "DNA_particle_types.h"
#include "DNA_scene_types.h"

#include "KX_Camera.h"
#include "KX_GameObject.h"
#include "KX_ParticleEmitter.h"
#include "KX_Scene.h"

using namespace blender;

KX_ParticleManager::KX_ParticleManager(KX_Scene *scene) : m_scene(scene) {}

KX_ParticleManager::~KX_ParticleManager()
{
  for (KX_ParticleEmitter *em : m_emitters) {
    if (const Object *ob_orig = em->GetOrigObject()) {
      bke::game_particles_runtime_free(*const_cast<Object *>(ob_orig));
    }
    em->Release();
  }
  m_emitters.clear();
}

void KX_ParticleManager::AddEmitter(KX_ParticleEmitter *emitter)
{
  if (emitter == nullptr) {
    return;
  }
  emitter->AddRef();
  m_emitters.push_back(emitter);
}

void KX_ParticleManager::RemoveEmittersForObject(KX_GameObject *owner)
{
  auto it = std::remove_if(m_emitters.begin(), m_emitters.end(), [&](KX_ParticleEmitter *em) {
    if (em->GetOwner() == owner) {
      if (const Object *ob_orig = em->GetOrigObject()) {
        bke::game_particles_runtime_free(*const_cast<Object *>(ob_orig));
      }
      em->Release();
      return true;
    }
    return false;
  });
  m_emitters.erase(it, m_emitters.end());
}

void KX_ParticleManager::Step(float dt)
{
  if (m_emitters.empty() || dt <= 0.0f) {
    return;
  }

  float3 gravity(0.0f, 0.0f, -9.81f);
  if (m_scene && m_scene->GetBlenderScene()) {
    const Scene *bscene = m_scene->GetBlenderScene();
    gravity = float3(bscene->physics_settings.gravity[0],
                     bscene->physics_settings.gravity[1],
                     bscene->physics_settings.gravity[2]);
  }

  m_sceneFields.clear();
  if (m_scene) {
    if (EXP_ListValue<KX_GameObject> *obj_list = m_scene->GetObjectList()) {
      const int obj_count = obj_list->GetCount();
      for (int i = 0; i < obj_count; i++) {
        KX_GameObject *go = obj_list->GetValue(i);
        if (go == nullptr) {
          continue;
        }
        const Object *bob = go->GetBlenderObject();
        if (bob == nullptr || bob->pd == nullptr || bob->pd->f_strength == 0.0f) {
          continue;
        }
        int gtype = bke::GAME_PFIELD_NONE;
        switch (bob->pd->forcefield) {
          case PFIELD_WIND:
            gtype = bke::GAME_PFIELD_WIND;
            break;
          case PFIELD_FORCE:
            gtype = bke::GAME_PFIELD_FORCE;
            break;
          case PFIELD_VORTEX:
            gtype = bke::GAME_PFIELD_VORTEX;
            break;
          case PFIELD_TURBULENCE:
            gtype = bke::GAME_PFIELD_TURBULENCE;
            break;
          case PFIELD_DRAG:
            gtype = bke::GAME_PFIELD_DRAG;
            break;
          default:
            continue;
        }
        const MT_Vector3 pos = go->NodeGetWorldPosition();
        const MT_Matrix3x3 rot = go->NodeGetWorldOrientation();
        float3 dir_z{float(rot[0][2]), float(rot[1][2]), float(rot[2][2])};
        const float dir_len = math::length(dir_z);
        dir_z = (dir_len > 1e-6f) ? (dir_z / dir_len) : float3(0.0f, 0.0f, 1.0f);

        const float max_dist = (bob->pd->flag & PFIELD_USEMAX) ? bob->pd->maxdist : 0.0f;
        const float min_dist = (bob->pd->flag & PFIELD_USEMIN) ? bob->pd->mindist : 0.0f;
        const float size_or_flow = (gtype == bke::GAME_PFIELD_TURBULENCE) ? bob->pd->f_size :
                                                                            bob->pd->f_flow;

        KX_ParticleSceneForceField sf;
        sf.data.pos_strength = float4(
            float(pos[0]), float(pos[1]), float(pos[2]), bob->pd->f_strength);
        sf.data.dir_type = float4(dir_z, float(gtype));
        sf.data.params = float4(bob->pd->f_power, max_dist, min_dist, size_or_flow);
        sf.source_ob = bob;
        sf.pfield_type = bob->pd->forcefield;
        m_sceneFields.push_back(sf);
      }
    }
  }

  KX_Camera *cam = m_scene ? m_scene->GetActiveCamera() : nullptr;
  float3 cam_pos(0.0f);
  if (cam) {
    const MT_Vector3 p = cam->NodeGetWorldPosition();
    cam_pos = float3(float(p[0]), float(p[1]), float(p[2]));
  }

  PHY_IPhysicsEnvironment *phys_env = m_scene ? m_scene->GetPhysicsEnvironment() : nullptr;

  for (KX_ParticleEmitter *em : m_emitters) {
    bool culled = false;
    if (cam && em->GetCullDistance() > 0.0f) {
      const float dist = math::distance(em->GetWorldCenter(), cam_pos);
      if (dist > em->GetCullDistance() + em->GetBoundRadius()) {
        culled = true;
      }
    }
    em->Step(dt, gravity, m_sceneFields, culled, phys_env);
  }

  /* Dispatch CPU sub-emitter death/collision bursts into target child emitter(s). */
  for (KX_ParticleEmitter *em : m_emitters) {
    auto &events = em->GetSubEmitEvents();
    if (events.empty()) {
      continue;
    }
    const Object *target_ob = em->GetSubEmitterObject();
    const int burst_n = int(em->GetSubEmitterCount());
    if (target_ob != nullptr && burst_n > 0) {
      for (KX_ParticleEmitter *child : m_emitters) {
        if (child == em || child->GetOrigObject() != target_ob) {
          continue;
        }
        for (const KX_ParticleEmitter::SubEmitEvent &ev : events) {
          child->BurstExplicit(burst_n, ev.pos, ev.vel);
        }
      }
    }
    events.clear();
  }
}

void KX_ParticleManager::Submit(KX_Camera *cam)
{
  if (m_emitters.empty()) {
    return;
  }

  float3 cam_pos(0.0f);
  float3 cam_fwd(0.0f, 0.0f, -1.0f);
  if (cam) {
    const MT_Vector3 p = cam->NodeGetWorldPosition();
    const MT_Matrix3x3 r = cam->NodeGetWorldOrientation();
    cam_pos = float3(float(p[0]), float(p[1]), float(p[2]));
    /* Camera views along local -Z. */
    cam_fwd = float3(-float(r[0][2]), -float(r[1][2]), -float(r[2][2]));
  }

  /* Mark existing per-object emitter snapshots as unsubmitted for this camera pass. */
  for (KX_ParticleEmitter *em : m_emitters) {
    if (const Object *ob_orig = em->GetOrigObject()) {
      bke::GameParticleObjectRuntime &rt = bke::game_particles_runtime_ensure(
          *const_cast<Object *>(ob_orig));
      rt.active = true;
      for (bke::GameParticleEmitterState &st : rt.emitters) {
        st.submitted = false;
      }
    }
  }

  for (KX_ParticleEmitter *em : m_emitters) {
    if (cam && em->GetCullDistance() > 0.0f) {
      const float dist = math::distance(em->GetWorldCenter(), cam_pos);
      if (dist > em->GetCullDistance() + em->GetBoundRadius()) {
        continue;
      }
    }

    bool sort_material = false;
    const Object *ob_orig = em->GetOrigObject();
    const ParticleSettings *part = em->GetParticleSettings();
    if (ob_orig && part) {
      const Material *mat = BKE_object_material_get(const_cast<Object *>(ob_orig), part->omat);
      if (mat && (mat->game.flag & GEMAT_PARTICLE_SORT)) {
        sort_material = true;
      }
    }

    em->PackAndSubmit(cam_pos, cam_fwd, sort_material);
  }
}
