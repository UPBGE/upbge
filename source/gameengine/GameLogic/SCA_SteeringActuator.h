/*
 * Add steering behaviors
 *
 * ***** BEGIN GPL LICENSE BLOCK *****
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.
 *
 * The Original Code is: all of this file.
 *
 * Contributor(s): none yet.
 *
 * ***** END GPL LICENSE BLOCK *****
 */

#pragma once

#include <string>
#include <vector>

#include "MT_Matrix3x3.h"
#include "SCA_IActuator.h"
#include "SCA_LogicManager.h"

class KX_GameObject;
class KX_NavMeshObject;
struct KX_Obstacle;
class KX_ObstacleSimulation;
class dtQueryFilter;
struct dtCrowdAgentParams;
const int MAX_PATH_LENGTH = 128;

class SCA_SteeringActuator : public SCA_IActuator {
  Py_Header

      /** Target object */
      KX_GameObject *m_target;
  KX_NavMeshObject *m_navmesh;
  int m_mode;
  float m_distance;
  float m_velocity;
  float m_acceleration;
  float m_turnspeed;
  KX_ObstacleSimulation *m_simulation;

  double m_updateTime;
  KX_Obstacle *m_obstacle;
  bool m_isActive;
  bool m_isSelfTerminated;
  bool m_enableVisualization;
  short m_facingMode;
  bool m_normalUp;
  float m_path[MAX_PATH_LENGTH * 3];
  int m_pathLen;
  int m_pathUpdatePeriod;
  bool m_pathPartial;
  float m_surfaceOffset; /* origin height above the navmesh for non dynamic objects */
  int m_offMeshLink;     /* off-mesh link being crossed, -1 when none */
  /* navigation state, a "nav_<state>" message goes to the object when it changes */
  enum NavState { NAV_IDLE, NAV_MOVING, NAV_ARRIVED, NAV_UNREACHABLE, NAV_STUCK };
  NavState m_navState;
  int m_eventLink; /* link of the last nav_link_enter message, -1 when none */
  /* off-mesh link traversal of a non dynamic path follower (arc, speed) */
  int m_linkWaypoint; /* waypoint the traversal heads to, -1 when none */
  MT_Vector3 m_linkFrom, m_linkTo;
  float m_linkT;
  /* agent radius the navmesh was selected for (navmesh groups), < 0: not yet */
  float m_selectedRadius;
  void SelectNavmesh();
  /* formation slot in the leader (target) frame, zero = the target itself */
  MT_Vector3 m_formationOffset;
  /* stuck detection: no progress during m_stuckTime seconds */
  float m_stuckTime; /* 0 disables it */
  bool m_stuck;
  int m_stuckCount;
  MT_Vector3 m_progressPos;
  float m_progressDist;
  double m_progressClock; /* < 0: start a new window */
  std::vector<std::pair<unsigned long long, double>> m_penalties; /* poly ref, expiry time */
  void CheckStuck(double curtime, const MT_Vector3 &mypos, const MT_Vector3 &targpos);
  void RecoverFromStuck(double curtime, const MT_Vector3 &mypos, const MT_Vector3 &targpos);
  void SendNavMessage(const std::string &subject, const std::string &body);
  void SetNavState(NavState state);
  void UpdateLinkEvent(int link);
  float m_agentRadius;   /* crowd mode */
  float m_separation;
  int m_crowdFlags;                /* ACT_STEERING_CROWD_* options */
  bool m_useTargetVelocity;        /* crowd: driven by m_targetVelocity, no target */
  MT_Vector3 m_targetVelocity;
  float m_collisionQueryRange;     /* crowd, <= 0: 12 radius */
  float m_pathOptimizationRange;   /* crowd, <= 0: 30 radius */
  void DrawCrowdDebug(const struct dtCrowdAgent *ag);
  int m_crowdAgent; /* index in the navmesh crowd, -1 when not registered */
  unsigned int m_crowdGeneration;
  bool m_crowdHasTarget;
  MT_Vector3 m_crowdTarget;
  int m_pathLinks[MAX_PATH_LENGTH]; /* off-mesh link starting at each path point, or -1 */
  int m_includeFlags; /* 0 = use the navmesh filter */
  int m_excludeFlags; /* 0 = use the navmesh filter */
  float m_wallAvoidance; /* push away from walls within this distance, 0 = off */
  double m_pathUpdateTime;
  bool m_lockzvel;
  int m_wayPointIdx;
  MT_Matrix3x3 m_parentlocalmat;
  MT_Vector3 m_steerVec;
  float m_pathLerpFactor;  /* 0..2 */
  MT_Vector3 m_lastSteerDir;  /* dir applied lastframe */
  MT_Vector3 m_oldDir;
  float m_pathBlendTime;  /* Blend left time in seconds */
  void HandleActorFace(MT_Vector3 &velocity);
  /** Navmesh filter with this actuator's flags (0 = inherit), r_filter is the storage. */
  const dtQueryFilter *GetQueryFilter(dtQueryFilter &r_filter) const;
  void GetCrowdParams(dtCrowdAgentParams &params);
  void RemoveCrowdAgent();
  void UpdateCrowdAgent(double curtime,
                        KX_GameObject *obj,
                        const MT_Vector3 &mypos,
                        const MT_Vector3 &targpos,
                        bool &terminate);

 public:
  enum KX_STEERINGACT_MODE {
    KX_STEERING_NODEF = 0,
    KX_STEERING_SEEK,
    KX_STEERING_FLEE,
    KX_STEERING_PATHFOLLOWING,
    KX_STEERING_CROWD,
    KX_STEERING_MAX
  };

  SCA_SteeringActuator(class SCA_IObject *gameobj,
                       int mode,
                       KX_GameObject *target,
                       KX_GameObject *navmesh,
                       float distance,
                       float velocity,
                       float acceleration,
                       float turnspeed,
                       bool isSelfTerminated,
                       int pathUpdatePeriod,
                       KX_ObstacleSimulation *simulation,
                       short facingmode,
                       bool normalup,
                       bool enableVisualization,
                       bool lockzvel,
                       float pathLerpFactor,
                       unsigned short includeFlags,
                       unsigned short excludeFlags,
                       float wallAvoidance,
                       float agentRadius,
                       float separation,
                       int crowdFlags = 0);
  virtual ~SCA_SteeringActuator();
  virtual bool Update(double curtime);

  virtual EXP_Value *GetReplica();
  virtual void ProcessReplica();
  virtual void ReParent(SCA_IObject *parent);
  virtual void Relink(std::map<SCA_IObject *, SCA_IObject *> &obj_map);
  virtual bool UnlinkObject(SCA_IObject *clientobj);
  const MT_Vector3 &GetSteeringVec();
  MT_Vector3 CalculateCurrentBlendDirection(const MT_Vector3& newTargetDir);
  void StartNewBlend(const MT_Vector3& newTargetDir);

#ifdef WITH_PYTHON

  /* --------------------------------------------------------------------- */
  /* Python interface ---------------------------------------------------- */
  /* --------------------------------------------------------------------- */

  /* These are used to get and set m_target */
  static PyObject *pyattr_get_target(EXP_PyObjectPlus *self,
                                     const struct EXP_PYATTRIBUTE_DEF *attrdef);
  static int pyattr_set_target(EXP_PyObjectPlus *self,
                               const struct EXP_PYATTRIBUTE_DEF *attrdef,
                               PyObject *value);
  static PyObject *pyattr_get_navmesh(EXP_PyObjectPlus *self,
                                      const struct EXP_PYATTRIBUTE_DEF *attrdef);
  static int pyattr_set_navmesh(EXP_PyObjectPlus *self,
                                const struct EXP_PYATTRIBUTE_DEF *attrdef,
                                PyObject *value);
  static PyObject *pyattr_get_avoidanceQuality(EXP_PyObjectPlus *self,
                                               const struct EXP_PYATTRIBUTE_DEF *attrdef);
  static int pyattr_set_avoidanceQuality(EXP_PyObjectPlus *self,
                                         const struct EXP_PYATTRIBUTE_DEF *attrdef,
                                         PyObject *value);
  static PyObject *pyattr_get_targetVelocity(EXP_PyObjectPlus *self,
                                             const struct EXP_PYATTRIBUTE_DEF *attrdef);
  static int pyattr_set_targetVelocity(EXP_PyObjectPlus *self,
                                       const struct EXP_PYATTRIBUTE_DEF *attrdef,
                                       PyObject *value);
  static PyObject *pyattr_get_formationOffset(EXP_PyObjectPlus *self,
                                             const struct EXP_PYATTRIBUTE_DEF *attrdef);
  static int pyattr_set_formationOffset(EXP_PyObjectPlus *self,
                                        const struct EXP_PYATTRIBUTE_DEF *attrdef,
                                        PyObject *value);
  static PyObject *pyattr_get_navState(EXP_PyObjectPlus *self,
                                      const struct EXP_PYATTRIBUTE_DEF *attrdef);
  static PyObject *pyattr_get_steeringVec(EXP_PyObjectPlus *self,
                                          const struct EXP_PYATTRIBUTE_DEF *attrdef);
  static PyObject *pyattr_get_path(EXP_PyObjectPlus *self,
                                   const struct EXP_PYATTRIBUTE_DEF *attrdef);

#endif /* WITH_PYTHON */

}; /* end of class SCA_SteeringActuator : public SCA_PropertyActuator */
