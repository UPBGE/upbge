/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <vector>

#include "KX_ParticleEmitter.h"

class KX_Camera;
class KX_GameObject;
class KX_Scene;

class KX_ParticleManager {
 private:
  KX_Scene *m_scene;
  std::vector<KX_ParticleEmitter *> m_emitters;
  std::vector<KX_ParticleSceneForceField> m_sceneFields;
  std::vector<blender::bke::GameParticleColliderData> m_sceneColliders;
  bool m_warnedColliderCap = false;

 public:
  explicit KX_ParticleManager(KX_Scene *scene);
  ~KX_ParticleManager();

  void AddEmitter(KX_ParticleEmitter *emitter);
  void RemoveEmittersForObject(KX_GameObject *owner);
  bool HasEmitters() const { return !m_emitters.empty(); }

  /* Step simulation per logic sub-step. */
  void Step(float dt);

  /* Pack live particles and submit visible emitters to eevee-game before render. */
  void Submit(KX_Camera *cam);
};
