/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "KX_ParticleManager.h"

#include <algorithm>
#include <unordered_map>

#include "BKE_game_particles.hh"
#include "BKE_material.hh"
#include "BKE_mesh.hh"
#include "BLI_math_vector.hh"
#include "DNA_material_types.h"
#include "DNA_mesh_types.h"
#include "DNA_object_force_types.h"
#include "DNA_object_types.h"
#include "DNA_particle_types.h"
#include "DNA_scene_types.h"

#include "CM_Message.h"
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
      em->DetachOwner();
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

  std::unordered_map<const Object *, KX_GameObject *> morph_targets;
  for (KX_ParticleEmitter *em : m_emitters) {
    if (const Object *mt_ob = em->GetMorphTargetObject()) {
      morph_targets.emplace(mt_ob, nullptr);
    }
    if (const Object *sdf_ob = em->GetSDFColliderObject()) {
      morph_targets.emplace(sdf_ob, nullptr);
    }
  }

  m_sceneFields.clear();
  m_sceneColliders.clear();
  if (m_scene) {
    if (EXP_ListValue<KX_GameObject> *obj_list = m_scene->GetObjectList()) {
      const int obj_count = obj_list->GetCount();
      for (int i = 0; i < obj_count; i++) {
        KX_GameObject *go = obj_list->GetValue(i);
        if (go == nullptr) {
          continue;
        }
        const Object *bob = go->GetBlenderObject();
        if (bob == nullptr) {
          continue;
        }
        if (!morph_targets.empty()) {
          auto mt_it = morph_targets.find(bob);
          if (mt_it != morph_targets.end() && mt_it->second == nullptr) {
            mt_it->second = go;
          }
        }
        if (bob->pd == nullptr) {
          continue;
        }

        /* Gather 3D analytical colliders (any object with Blender Collision physics enabled). */
        if (bob->pd->deflect != 0 &&
            int(m_sceneColliders.size()) >= bke::GAME_PARTICLE_COLLIDER_MAX_COUNT)
        {
          if (!m_warnedColliderCap) {
            m_warnedColliderCap = true;
            CM_Warning("Game particles: more than " << bke::GAME_PARTICLE_COLLIDER_MAX_COUNT
                                                    << " collision objects in the scene, '"
                                                    << (bob->id.name + 2)
                                                    << "' and the following ones are ignored.");
          }
        }
        else if (bob->pd->deflect != 0) {
          const MT_Vector3 pos = go->NodeGetWorldPosition();
          const MT_Matrix3x3 rot = go->NodeGetWorldOrientation();
          const MT_Vector3 scl = go->NodeGetWorldScaling();

          float3 rx{float(rot[0][0]), float(rot[1][0]), float(rot[2][0])};
          float3 ry{float(rot[0][1]), float(rot[1][1]), float(rot[2][1])};
          float3 rz{float(rot[0][2]), float(rot[1][2]), float(rot[2][2])};
          const float lx = math::length(rx);
          const float ly = math::length(ry);
          const float lz = math::length(rz);
          rx = (lx > 1e-6f) ? (rx / lx) : float3(1.0f, 0.0f, 0.0f);
          ry = (ly > 1e-6f) ? (ry / ly) : float3(0.0f, 1.0f, 0.0f);
          rz = (lz > 1e-6f) ? (rz / lz) : float3(0.0f, 0.0f, 1.0f);

          float3 local_center(0.0f);
          float3 local_half(1.0f);
          if (bob->type == OB_MESH && bob->data != nullptr) {
            const Mesh *me = reinterpret_cast<const Mesh *>(bob->data);
            if (const std::optional<Bounds<float3>> bounds = me->bounds_min_max()) {
              local_center = (bounds->min + bounds->max) * 0.5f;
              local_half = (bounds->max - bounds->min) * 0.5f;
            }
          }
          const float3 abs_scl(fabsf(float(scl[0])), fabsf(float(scl[1])), fabsf(float(scl[2])));
          const float3 half_ext = local_half * abs_scl;
          const float3 world_center = float3(float(pos[0]), float(pos[1]), float(pos[2])) +
                                      rx * (local_center.x * float(scl[0])) +
                                      ry * (local_center.y * float(scl[1])) +
                                      rz * (local_center.z * float(scl[2]));

          int col_type = bke::GAME_PCOL_BOX;
          float3 ext = half_ext;
          if (bob->boundtype == OB_BOUND_SPHERE) {
            col_type = bke::GAME_PCOL_SPHERE;
            const float rad = std::max({half_ext.x, half_ext.y, half_ext.z, 0.01f});
            ext = float3(rad, rad, rad);
          }
          else if (bob->boundtype == OB_BOUND_CYLINDER) {
            col_type = bke::GAME_PCOL_CYLINDER;
            const float rad = std::max({half_ext.x, half_ext.y, 0.01f});
            ext = float3(rad, rad, std::max(half_ext.z, 0.01f));
          }
          else if (half_ext.z < 0.02f && half_ext.x > 0.05f && half_ext.y > 0.05f) {
            col_type = bke::GAME_PCOL_PLANE;
            ext = float3(half_ext.x, half_ext.y, 0.35f);
          }
          else {
            ext = float3(std::max(half_ext.x, 0.01f),
                         std::max(half_ext.y, 0.01f),
                         std::max(half_ext.z, 0.01f));
          }

          bke::GameParticleColliderData cd;
          cd.inv_mat_x = float4(rx, -math::dot(rx, world_center));
          cd.inv_mat_y = float4(ry, -math::dot(ry, world_center));
          cd.inv_mat_z = float4(rz, -math::dot(rz, world_center));
          cd.extents_type = float4(ext, float(col_type));
          m_sceneColliders.push_back(cd);
        }

        if (bob->pd->f_strength == 0.0f) {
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
    /* Sync live world transform of optional Morph Target object in O(1) from the scene pass. */
    if (const Object *mt_ob = em->GetMorphTargetObject()) {
      auto mt_it = morph_targets.find(mt_ob);
      if (mt_it != morph_targets.end() && mt_it->second != nullptr) {
        KX_GameObject *go = mt_it->second;
        const MT_Vector3 p = go->NodeGetWorldPosition();
        const MT_Matrix3x3 r = go->NodeGetWorldOrientation();
        const MT_Vector3 s = go->NodeGetWorldScaling();
        float4x4 mat = float4x4::identity();
        for (int row = 0; row < 3; row++) {
          mat[0][row] = float(r[row][0] * s[0]);
          mat[1][row] = float(r[row][1] * s[1]);
          mat[2][row] = float(r[row][2] * s[2]);
          mat[3][row] = float(p[row]);
        }
        em->SetMorphTargetMatrix(mat);
      }
    }
    if (const Object *sdf_ob = em->GetSDFColliderObject()) {
      auto sdf_it = morph_targets.find(sdf_ob);
      if (sdf_it != morph_targets.end() && sdf_it->second != nullptr) {
        KX_GameObject *go = sdf_it->second;
        const MT_Vector3 p = go->NodeGetWorldPosition();
        const MT_Matrix3x3 r = go->NodeGetWorldOrientation();
        const MT_Vector3 s = go->NodeGetWorldScaling();
        float4x4 mat = float4x4::identity();
        for (int row = 0; row < 3; row++) {
          for (int col = 0; col < 3; col++) {
            mat[col][row] = float(r[row][col] * s[col]);
          }
          mat[3][row] = float(p[row]);
        }
        em->SetSDFColliderMatrix(mat);
      }
    }

    bool culled = false;
    if (cam && em->GetCullDistance() > 0.0f) {
      const float dist = math::distance(em->GetWorldCenter(), cam_pos);
      if (dist > em->GetCullDistance() + em->GetBoundRadius()) {
        culled = true;
      }
    }
    em->Step(dt, gravity, m_sceneFields, m_sceneColliders, culled, phys_env);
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
