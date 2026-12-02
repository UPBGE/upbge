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

  float3 scene_wind(0.0f);
  if (m_scene) {
    if (EXP_ListValue<KX_GameObject> *obj_list = m_scene->GetObjectList()) {
      const int obj_count = obj_list->GetCount();
      for (int i = 0; i < obj_count; i++) {
        KX_GameObject *go = obj_list->GetValue(i);
        if (go == nullptr) {
          continue;
        }
        const Object *bob = go->GetBlenderObject();
        if (bob && bob->pd && bob->pd->forcefield == PFIELD_WIND && bob->pd->f_strength != 0.0f) {
          const MT_Matrix3x3 rot = go->NodeGetWorldOrientation();
          const float3 dir_z{float(rot[0][2]), float(rot[1][2]), float(rot[2][2])};
          scene_wind += dir_z * bob->pd->f_strength;
        }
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
    em->Step(dt, gravity, scene_wind, culled, phys_env);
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
