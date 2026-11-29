/*
 * Add steering behaviors
 *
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
 * The Original Code is Copyright (C) 2001-2002 by NaN Holding BV.
 * All rights reserved.
 *
 * The Original Code is: all of this file.
 *
 * Contributor(s): none yet.
 *
 * ***** END GPL LICENSE BLOCK *****
 */

#include "SCA_SteeringActuator.h"

#include "BLI_math_rotation.hh"

#include "EXP_ListValue.h"
#include "EXP_ListWrapper.h"
#include "KX_Globals.h"
#include "KX_NavMeshObject.h"
#include "KX_NetworkMessageScene.h"
#include "KX_Scene.h"
#include "KX_ObstacleSimulation.h"
#include "KX_PyMath.h"
#include "Recast.h"

#include <algorithm>

#include "DNA_actuator_types.h"
#include <cfloat>
#include <memory>

using namespace blender;

/* Query filter making some polygons expensive (where the agent got stuck). */
class SCA_PenaltyFilter : public dtQueryFilter {
 public:
  SCA_PenaltyFilter(const dtQueryFilter &base,
                    const std::vector<std::pair<unsigned long long, double>> &penalties)
      : dtQueryFilter(base), m_penalties(penalties)
  {
  }
  float getCost(const float *pa,
                const float *pb,
                const dtPolyRef prevRef,
                const dtMeshTile *prevTile,
                const dtPoly *prevPoly,
                const dtPolyRef curRef,
                const dtMeshTile *curTile,
                const dtPoly *curPoly,
                const dtPolyRef nextRef,
                const dtMeshTile *nextTile,
                const dtPoly *nextPoly) const override
  {
    float cost = dtQueryFilter::getCost(
        pa, pb, prevRef, prevTile, prevPoly, curRef, curTile, curPoly, nextRef, nextTile, nextPoly);
    for (const auto &pen : m_penalties) {
      if (pen.first == (unsigned long long)curRef)
        return cost * 50.0f;
    }
    return cost;
  }

 private:
  const std::vector<std::pair<unsigned long long, double>> &m_penalties;
};


/* ------------------------------------------------------------------------- */
/* Native functions                                                          */
/* ------------------------------------------------------------------------- */

SCA_SteeringActuator::SCA_SteeringActuator(SCA_IObject *gameobj,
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
                                           int crowdFlags)
    : SCA_IActuator(gameobj, KX_ACT_STEERING),
      m_target(target),
      m_mode(mode),
      m_distance(distance),
      m_velocity(velocity),
      m_acceleration(acceleration),
      m_turnspeed(turnspeed),
      m_simulation(simulation),
      m_updateTime(0),
      m_obstacle(nullptr),
      m_isActive(false),
      m_isSelfTerminated(isSelfTerminated),
      m_enableVisualization(enableVisualization),
      m_facingMode(facingmode),
      m_normalUp(normalup),
      m_pathLen(0),
      m_pathUpdatePeriod(pathUpdatePeriod),
      m_pathPartial(false),
      m_surfaceOffset(0.0f),
      m_offMeshLink(-1),
      m_navState(NAV_IDLE),
      m_eventLink(-1),
      m_linkWaypoint(-1),
      m_linkT(0.0f),
      m_selectedRadius(-1.0f),
      m_formationOffset(0.0f, 0.0f, 0.0f),
      m_stuckTime(1.5f),
      m_stuck(false),
      m_stuckCount(0),
      m_progressDist(0.0f),
      m_progressClock(-1.0),
      m_includeFlags(includeFlags),
      m_excludeFlags(excludeFlags),
      m_wallAvoidance(wallAvoidance),
      m_agentRadius(agentRadius),
      m_separation(separation),
      m_crowdFlags(crowdFlags),
      m_useTargetVelocity(false),
      m_targetVelocity(0.0f, 0.0f, 0.0f),
      m_collisionQueryRange(0.0f),
      m_pathOptimizationRange(0.0f),
      m_crowdAgent(-1),
      m_crowdGeneration(0),
      m_crowdHasTarget(false),
      m_lockzvel(lockzvel),
      m_wayPointIdx(-1),
      m_steerVec(MT_Vector3(0, 0, 0)),
      m_pathLerpFactor(pathLerpFactor),
      m_lastSteerDir(MT_Vector3(0, 0, 0)),
      m_oldDir(MT_Vector3(0, 0, 0)),
      m_pathBlendTime(0.0f)
{
  m_navmesh = static_cast<KX_NavMeshObject *>(navmesh);
  if (m_navmesh)
    m_navmesh->RegisterActuator(this);
  if (m_target)
    m_target->RegisterActuator(this);

  if (m_simulation)
    m_obstacle = m_simulation->GetObstacle((KX_GameObject *)gameobj);
  KX_GameObject *parent = ((KX_GameObject *)gameobj)->GetParent();
  if (m_facingMode > 0 && parent) {
    m_parentlocalmat = parent->GetSGNode()->GetLocalOrientation();
  }
  else
    m_parentlocalmat.setIdentity();
}

SCA_SteeringActuator::~SCA_SteeringActuator()
{
  RemoveCrowdAgent();
  if (m_navmesh)
    m_navmesh->UnregisterActuator(this);
  if (m_target)
    m_target->UnregisterActuator(this);
}

EXP_Value *SCA_SteeringActuator::GetReplica()
{
  SCA_SteeringActuator *replica = new SCA_SteeringActuator(*this);
  // replication just copy the m_base pointer => common random generator
  replica->ProcessReplica();
  return replica;
}

void SCA_SteeringActuator::ProcessReplica()
{
  /* the replica registers its own crowd agent */
  m_crowdAgent = -1;
  m_crowdHasTarget = false;
  if (m_target)
    m_target->RegisterActuator(this);
  if (m_navmesh)
    m_navmesh->RegisterActuator(this);
  SCA_IActuator::ProcessReplica();
}

void SCA_SteeringActuator::ReParent(SCA_IObject *parent)
{
  SCA_IActuator::ReParent(parent);
  if (m_simulation)
    m_obstacle = m_simulation->GetObstacle((KX_GameObject *)m_gameobj);
}

bool SCA_SteeringActuator::UnlinkObject(SCA_IObject *clientobj)
{
  if (clientobj == m_target) {
    m_target = nullptr;
    return true;
  }
  else if (clientobj == m_navmesh) {
    /* its crowd goes with it */
    m_navmesh = nullptr;
    m_crowdAgent = -1;
    m_crowdHasTarget = false;
    return true;
  }
  return false;
}

void SCA_SteeringActuator::Relink(std::map<SCA_IObject *, SCA_IObject *> &obj_map)
{
  KX_GameObject *obj = static_cast<KX_GameObject *>(obj_map[m_target]);
  if (obj) {
    if (m_target)
      m_target->UnregisterActuator(this);
    m_target = obj;
    m_target->RegisterActuator(this);
  }

  KX_NavMeshObject *navobj = static_cast<KX_NavMeshObject *>(obj_map[m_navmesh]);
  if (navobj) {
    if (m_navmesh)
      m_navmesh->UnregisterActuator(this);
    m_navmesh = navobj;
    m_navmesh->RegisterActuator(this);
  }
}

MT_Vector3 SCA_SteeringActuator::CalculateCurrentBlendDirection(const MT_Vector3& newTargetDir)
{
    MT_Vector3 currentBlendDir = m_lastSteerDir.safe_normalized();

    if (m_pathBlendTime > 0.0f && !m_oldDir.fuzzyZero()) {
        float blendFactor = 1.0f - (m_pathBlendTime / m_pathLerpFactor);
        blendFactor = MT_clamp(blendFactor, 0.0f, 1.0f);

        MT_Vector3 oldDirNorm = m_oldDir.normalized();
        MT_Vector3 newDirNorm = newTargetDir.normalized();

        MT_Scalar dot = oldDirNorm.dot(newDirNorm);
        dot = MT_clamp(dot, -1.0f, 1.0f);

        MT_Scalar angle = acos(dot);
        if (angle > 0.001f) {
            MT_Scalar sinAngle = sin(angle);
            MT_Scalar invSinAngle = 1.0f / sinAngle;
            MT_Scalar srcWeight = sin((1.0f - blendFactor) * angle) * invSinAngle;
            MT_Scalar dstWeight = sin(blendFactor * angle) * invSinAngle;

            currentBlendDir = (srcWeight * oldDirNorm + dstWeight * newDirNorm).safe_normalized();
        }
        else {
            currentBlendDir = newDirNorm;
        }
    }

    return currentBlendDir;
}

void SCA_SteeringActuator::StartNewBlend(const MT_Vector3& newTargetDir)
{
    /* Nothing to blend from on the first path after an activation: blending
     * from the null last direction started every agent towards +X (what
     * safe_normalized() returns for a null vector) and could walk it into a
     * wall before it turned to its path. */
    if (m_lastSteerDir.fuzzyZero() && (m_pathBlendTime <= 0.0f || m_oldDir.fuzzyZero())) {
        m_oldDir = MT_Vector3(0.0f, 0.0f, 0.0f);
        m_pathBlendTime = 0.0f;
        return;
    }
    MT_Vector3 currentBlendDir = CalculateCurrentBlendDirection(newTargetDir);
    m_oldDir = currentBlendDir;
    m_pathBlendTime = m_pathLerpFactor;
}

bool SCA_SteeringActuator::Update(double curtime)
{
  double delta = curtime - m_updateTime;
  m_updateTime = curtime;

  if (m_posevent && !m_isActive) {
    delta = 0.0;
    m_pathUpdateTime = -1.0;
    m_updateTime = curtime;
    m_isActive = true;
    // Reset the blending when activate
    m_pathBlendTime = 0.0f;
    m_progressClock = -1.0;
    m_stuck = false;
    m_lastSteerDir = MT_Vector3(0, 0, 0);
  }
  bool bNegativeEvent = IsNegativeEvent();
  if (bNegativeEvent) {
    m_isActive = false;
    /* an inactive actuator leaves the crowd */
    RemoveCrowdAgent();
    SetNavState(NAV_IDLE);
    UpdateLinkEvent(-1);
    m_pathBlendTime = 0.0f;  // Reset blending in negative event
  }

  RemoveAllEvents();

  if (!delta)
    return true;

  if (bNegativeEvent || !m_target)
    return false;  // do nothing on negative events

  KX_GameObject *obj = (KX_GameObject *)GetParent();
  /* navmesh group: the navmesh for this agent size */
  if (m_navmesh && m_agentRadius != m_selectedRadius)
    SelectNavmesh();
  const MT_Vector3 &mypos = obj->NodeGetWorldPosition();
  /* formation: the target is a slot relative to the leader, kept on the
   * navmesh by sliding from the leader to it (narrow corridors squeeze it) */
  MT_Vector3 targpos = m_target->NodeGetWorldPosition();
  if (!m_formationOffset.fuzzyZero()) {
    const MT_Vector3 leader = targpos;
    targpos = leader + m_target->NodeGetWorldOrientation() * m_formationOffset;
    MT_Vector3 onMesh;
    if (m_navmesh && m_navmesh->MoveAlongSurface(leader, targpos, nullptr, onMesh)) {
      onMesh.z() = targpos.z();
      targpos = onMesh;
    }
  }
  MT_Vector3 vectotarg = targpos - mypos;
  MT_Vector3 vectotarg2d = vectotarg;
  vectotarg2d.z() = 0.0f;
  m_steerVec = MT_Vector3(0.0f, 0.0f, 0.0f);
  bool apply_steerforce = false;
  bool terminate = true;
  bool crowdMode = false;

  switch (m_mode) {
    case KX_STEERING_SEEK:
      if (vectotarg2d.length2() > m_distance * m_distance) {
        terminate = false;
        m_steerVec = vectotarg;
        m_steerVec.normalize();
        apply_steerforce = true;
      }
      break;
    case KX_STEERING_FLEE:
      if (vectotarg2d.length2() < m_distance * m_distance) {
        terminate = false;
        m_steerVec = -vectotarg;
        m_steerVec.normalize();
        apply_steerforce = true;
      }
      break;
    case KX_STEERING_PATHFOLLOWING:
      if (m_navmesh && vectotarg.length2() > m_distance * m_distance) {
        terminate = false;

        static const MT_Scalar WAYPOINT_RADIUS(0.25f);
        /* non dynamic objects follow the navmesh surface: straight path
         * corners carry no height profile in between (ramp to platform,
         * stairs), so the object moves in the xz plane and its height is
         * taken from the navmesh under it */
        const bool followSurface = !obj->IsDynamic();

        /* never replan in the middle of an off-mesh link (mid-air for a jump) */
        if (m_pathUpdateTime < 0 ||
            (m_pathUpdatePeriod >= 0 && m_offMeshLink < 0 &&
             curtime - m_pathUpdateTime > ((double)m_pathUpdatePeriod / 1000.0))) {
          m_pathUpdateTime = curtime;
          bool partial = false;
          /* 0 = inherit the navmesh filter */
          dtQueryFilter actfilter;
          const dtQueryFilter *base = GetQueryFilter(actfilter);
          /* polygons that got the agent stuck cost more for a while */
          m_penalties.erase(std::remove_if(m_penalties.begin(),
                                           m_penalties.end(),
                                           [&](const std::pair<unsigned long long, double> &pen) {
                                             return pen.second < curtime;
                                           }),
                            m_penalties.end());
          std::unique_ptr<SCA_PenaltyFilter> penaltyFilter;
          if (!m_penalties.empty()) {
            penaltyFilter.reset(new SCA_PenaltyFilter(*base, m_penalties));
            base = penaltyFilter.get();
          }
          m_pathLen = m_navmesh->FindPath(
              mypos, targpos, m_path, MAX_PATH_LENGTH, base, 0, &partial, m_pathLinks);
          m_pathPartial = partial;
          /* height of the object origin above the navmesh, kept while the
           * object follows the surface. Never below it: the navmesh lies up to a
           * few voxels over the ground, unevenly, an origin at the feet would sink
           * where it lies lower (UPBGE 0.36 put the origin on the navmesh) */
          MT_Vector3 surface;
          m_surfaceOffset = 0.0f;
          if (followSurface &&
              m_navmesh->FindNearestPoint(mypos, MT_Vector3(0.5f, 0.5f, 2.0f), base, surface)) {
            m_surfaceOffset = std::max(float(mypos.z() - surface.z()), 0.0f);
          }
          m_wayPointIdx = m_pathLen > 1 ? 1 : -1;

          /* Always do blending from current direction of unfinished blend (this way
           * we can link a blend with another when we have new differents paths */
          if (m_wayPointIdx > 0 && m_pathLerpFactor > 0.0f) {
            MT_Vector3 firstCorner(&m_path[3 * m_wayPointIdx]);
            MT_Vector3 newDir = (firstCorner - mypos).safe_normalized();

            StartNewBlend(newDir);
          }
        }

        if (m_wayPointIdx > 0) {
          /* the segment towards waypoint i is an off-mesh link when waypoint
           * i - 1 starts one: it is crossed in a straight 3D line (jump,
           * ladder) keeping the origin height, without surface following */
          auto linkTarget = [&](MT_Vector3 &waypoint) {
            waypoint.setValue(&m_path[3 * m_wayPointIdx]);
            m_offMeshLink = m_pathLinks[m_wayPointIdx - 1];
            if (m_offMeshLink >= 0 && followSurface)
              waypoint.z() += m_surfaceOffset;
          };
          MT_Vector3 waypoint;
          linkTarget(waypoint);
          if (m_offMeshLink >= 0 && !obj->IsDynamic() &&
              m_offMeshLink < m_navmesh->GetOffMeshLinkCount())
          {
            /* along the link: a jump arc at the link speed, position driven */
            const KX_NavMeshObject::OffMeshLink &link = m_navmesh->GetOffMeshLink(m_offMeshLink);
            if (m_linkWaypoint != m_wayPointIdx) {
              m_linkWaypoint = m_wayPointIdx;
              m_linkFrom = mypos;
              m_linkTo = waypoint;
              m_linkT = 0.0f;
            }
            const float len = (m_linkTo - m_linkFrom).length();
            m_linkT = len > 1e-4f ? std::min(1.0f, m_linkT + float(m_velocity * link.speed * delta / len)) : 1.0f;
            MT_Vector3 pos = m_linkFrom + (m_linkTo - m_linkFrom) * m_linkT;
            pos.z() += 4.0f * link.arc * m_navmesh->GetWorldScale() * m_linkT * (1.0f - m_linkT);
            m_steerVec = (m_linkTo - m_linkFrom).safe_normalized();
            HandleActorFace(m_steerVec);
            obj->ApplyMovement(pos - obj->NodeGetWorldPosition(), false);
            if (m_linkT >= 1.0f) {
              m_linkWaypoint = -1;
              m_wayPointIdx++;
              if (m_wayPointIdx >= m_pathLen) {
                m_wayPointIdx = -1;
                m_offMeshLink = -1;
                terminate = true;
              }
              else {
                m_offMeshLink = m_pathLinks[m_wayPointIdx - 1];
              }
            }
            break;
          }
          m_linkWaypoint = -1;
          /* waypoints are reached in the xy plane (dynamic objects too: their
           * origin is above the navmesh), in 3D along off-mesh links */
          const bool flat = m_offMeshLink < 0;
          MT_Vector3 towaypoint = waypoint - mypos;
          if (flat)
            towaypoint.z() = 0.0f;
          if (towaypoint.length2() < WAYPOINT_RADIUS * WAYPOINT_RADIUS) {
            m_wayPointIdx++;
            if (m_wayPointIdx >= m_pathLen) {
              m_wayPointIdx = -1;
              m_offMeshLink = -1;
              if (!m_pathPartial && vectotarg2d.length2() > m_distance * m_distance) {
                /* the end of a path to where the target was: it moved since (a leader,
                 * a formation slot), plan again next frame instead of stopping until the
                 * next update period */
                m_pathUpdateTime = -1.0;
              }
              else {
                terminate = true;
              }
            }
            else {
              linkTarget(waypoint);
              MT_Vector3 newWaypointDir = (waypoint - mypos).safe_normalized();

              StartNewBlend(newWaypointDir);
            }
          }

          m_steerVec = waypoint - mypos;
          if (followSurface && m_offMeshLink < 0)
            m_steerVec.z() = 0.0f;
          apply_steerforce = true;

          if (m_enableVisualization) {
            // debug draw
            static const MT_Vector4 PATH_COLOR(1.0f, 0.0f, 0.0f, 1.0f);
            m_navmesh->DrawPath(m_path, m_pathLen, PATH_COLOR);
            m_navmesh->DrawNavMesh(KX_NavMeshObject::NavMeshRenderMode::RM_WALLS);
          }
        }
        else {
          /* no path to follow: none found, or the end of a partial path */
          terminate = true;
        }
      }
      break;
    case KX_STEERING_CROWD:
      if (m_navmesh && m_navmesh->GetNavMesh()) {
        terminate = false;
        crowdMode = true;
        UpdateCrowdAgent(curtime, obj, mypos, targpos, terminate);
      }
      break;
  }
  (void)crowdMode;

  /* navigation state and its messages */
  if (terminate) {
    MT_Vector3 left = targpos - obj->NodeGetWorldPosition();
    left.z() = 0.0f;
    const bool arrived = m_mode == KX_STEERING_FLEE ||
                         left.length() <= m_distance * 1.05f + 0.05f;
    SetNavState(arrived ? NAV_ARRIVED : NAV_UNREACHABLE);
  }
  else {
    if (m_mode != KX_STEERING_FLEE && m_offMeshLink < 0)
      CheckStuck(curtime, obj->NodeGetWorldPosition(), targpos);
    SetNavState(m_stuck ? NAV_STUCK : NAV_MOVING);
  }
  UpdateLinkEvent(m_offMeshLink);

  if (apply_steerforce) {
    // Apply direction smoothing if active.
    if (m_pathLerpFactor > 0.0f && m_pathBlendTime > 0.0f && !m_oldDir.fuzzyZero()) {
      float blendFactor = 1.0f - (m_pathBlendTime / m_pathLerpFactor);
      blendFactor = MT_clamp(blendFactor, 0.0f, 1.0f);

      // Normalize both directions
      MT_Vector3 currentDir = m_steerVec;
      if (!currentDir.fuzzyZero())
        currentDir.normalize();

      MT_Vector3 oldDirNorm = m_oldDir;
      if (!oldDirNorm.fuzzyZero())
        oldDirNorm.normalize();

      // Interpolate using slerp for smooth rotation
      if (!oldDirNorm.fuzzyZero() && !currentDir.fuzzyZero()) {
        MT_Scalar dot = oldDirNorm.dot(currentDir);
        dot = MT_clamp(dot, -1.0f, 1.0f);

        MT_Scalar angle = acos(dot);
        if (angle > 0.001f) {  // Avoid division by zero
          MT_Scalar sinAngle = sin(angle);
          MT_Scalar invSinAngle = 1.0f / sinAngle;
          MT_Scalar srcWeight = sin((1.0f - blendFactor) * angle) * invSinAngle;
          MT_Scalar dstWeight = sin(blendFactor * angle) * invSinAngle;

          m_steerVec = (srcWeight * oldDirNorm + dstWeight * currentDir) * m_steerVec.length();
        }
      }

      // Update blending time
      m_pathBlendTime -= (float)delta;
      if (m_pathBlendTime < 0.0f)
        m_pathBlendTime = 0.0f;
    }

    // Save current direction for the next frame
    m_lastSteerDir = m_steerVec;

    bool isdyna = obj->IsDynamic();
    if (isdyna)
      m_steerVec.z() = 0;
    if (!m_steerVec.fuzzyZero())
      m_steerVec.normalize();
    float speed = m_velocity;
    if (m_mode == KX_STEERING_PATHFOLLOWING && !m_formationOffset.fuzzyZero()) {
      /* a formation follower slows down near its slot: it matches the leader pace
       * (trailing the slot a little) instead of reaching it, stopping and starting again */
      static const float FORMATION_GAIN = 4.0f; /* speed per meter to the slot, 1/s */
      speed = std::min(speed, float(vectotarg2d.length()) * FORMATION_GAIN);
    }
    MT_Vector3 newvel = speed * m_steerVec;

    // adjust velocity to avoid obstacles
    if (m_simulation && m_obstacle /*&& !newvel.fuzzyZero()*/) {
      if (m_enableVisualization)
        KX_RasterizerDrawDebugLine(mypos, mypos + newvel, MT_Vector4(1.0f, 0.0f, 0.0f, 1.0f));
      m_simulation->AdjustObstacleVelocity(m_obstacle,
                                           m_mode != KX_STEERING_PATHFOLLOWING ? m_navmesh :
                                                                                 nullptr,
                                           newvel,
                                           m_acceleration * (float)delta,
                                           m_turnspeed / (180.0f * (float)(M_PI * delta)));
      if (m_enableVisualization)
        KX_RasterizerDrawDebugLine(mypos, mypos + newvel, MT_Vector4(0.0f, 1.0f, 0.0f, 1.0f));
    }

    // push away from navmesh walls within the avoidance distance
    if (m_wallAvoidance > 0.f && m_navmesh && !newvel.fuzzyZero()) {
      float dist, hitPos[3], hitNormal[3];
      bool wallFound = false;
      dtQueryFilter actfilter;
      const dtQueryFilter *base = GetQueryFilter(actfilter);
      if (m_navmesh->FindDistanceToWall(
              mypos, m_wallAvoidance, base, &dist, hitPos, hitNormal, &wallFound) &&
          wallFound && dist < m_wallAvoidance && dist > 0.f) {
        MT_Vector3 normal(hitNormal[0], hitNormal[1], hitNormal[2]);
        newvel += normal * m_velocity * (1.f - dist / m_wallAvoidance);
        const float speed2 = newvel.length2();
        if (speed2 > m_velocity * m_velocity)
          newvel *= m_velocity / sqrtf(speed2);
        if (m_enableVisualization)
          KX_RasterizerDrawDebugLine(mypos, mypos + newvel, MT_Vector4(1.0f, 1.0f, 0.0f, 1.0f));
      }
    }

    HandleActorFace(newvel);
    if (isdyna) {
      // temporary solution: set 2D steering velocity directly to obj
      // correct way is to apply physical force
      MT_Vector3 curvel = obj->GetLinearVelocity();

      if (m_lockzvel)
        newvel.z() = 0.0f;
      else
        newvel.z() = curvel.z();

      obj->setLinearVelocity(newvel, false);
    }
    else {
      MT_Vector3 movement = delta * newvel;
      if (m_mode == KX_STEERING_PATHFOLLOWING && m_navmesh && m_offMeshLink < 0) {
        /* stay at the same height above the navmesh surface */
        const MT_Vector3 next = mypos + movement;
        MT_Vector3 surface;
        dtQueryFilter actfilter;
        if (m_navmesh->FindNearestPoint(next - MT_Vector3(0.0f, 0.0f, m_surfaceOffset),
                                        MT_Vector3(0.5f, 0.5f, 2.0f),
                                        GetQueryFilter(actfilter),
                                        surface))
        {
          movement.z() = surface.z() + m_surfaceOffset - mypos.z();
        }
      }
      obj->ApplyMovement(movement, false);
    }
  }
  else {
    if (m_simulation && m_obstacle) {
      m_obstacle->dvel[0] = 0.f;
      m_obstacle->dvel[1] = 0.f;
    }
    /* a dynamic object stops when it no longer steers (arrived, no path),
     * instead of sliding on with its last steering velocity */
    if (terminate && !crowdMode && obj->IsDynamic()) {
      MT_Vector3 vel = obj->GetLinearVelocity();
      vel.x() = 0.0f;
      vel.y() = 0.0f;
      obj->setLinearVelocity(vel, false);
    }
    // Reset blending when no force is applied
    m_pathBlendTime = 0.0f;
    m_lastSteerDir = MT_Vector3(0, 0, 0);
  }

  if (terminate && m_isSelfTerminated)
    return false;

  return true;
}

const MT_Vector3 &SCA_SteeringActuator::GetSteeringVec()
{
  static MT_Vector3 ZERO_VECTOR(0, 0, 0);
  if (m_isActive)
    return m_steerVec;
  else
    return ZERO_VECTOR;
}

inline float vdot2(const float *a, const float *b)
{
  return a[0] * b[0] + a[2] * b[2];
}
static bool barDistSqPointToTri(const float *p, const float *a, const float *b, const float *c)
{
  float v0[3], v1[3], v2[3];
  rcVsub(v0, c, a);
  rcVsub(v1, b, a);
  rcVsub(v2, p, a);

  const float dot00 = vdot2(v0, v0);
  const float dot01 = vdot2(v0, v1);
  const float dot02 = vdot2(v0, v2);
  const float dot11 = vdot2(v1, v1);
  const float dot12 = vdot2(v1, v2);

  // Compute barycentric coordinates
  float invDenom = 1.0f / (dot00 * dot11 - dot01 * dot01);
  float u = (dot11 * dot02 - dot01 * dot12) * invDenom;
  float v = (dot00 * dot12 - dot01 * dot02) * invDenom;

  float ud = u < 0.f ? -u : (u > 1.f ? u - 1.f : 0.f);
  float vd = v < 0.f ? -v : (v > 1.f ? v - 1.f : 0.f);
  return ud * ud + vd * vd;
}

inline void flipAxes(float *vec)
{
  std::swap(vec[1], vec[2]);
}

static bool getNavmeshNormal(dtNavMeshQuery *query,
                             dtNavMesh *navmesh,
                             const dtQueryFilter *filter,
                             const MT_Vector3 &pos,
                             MT_Vector3 &normal)
{
  static const float polyPickExt[3] = {2, 4, 2};
  float spos[3];
  pos.getValue(spos);
  flipAxes(spos);
  dtPolyRef sPolyRef = 0;
  query->findNearestPoly(spos, polyPickExt, filter, &sPolyRef, nullptr);
  if (sPolyRef == 0)
    return false;
  const dtMeshTile *tile = nullptr;
  const dtPoly *p = nullptr;
  if (dtStatusFailed(navmesh->getTileAndPolyByRef(sPolyRef, &tile, &p)))
    return false;
  const int polyIdx = (int)(p - tile->polys);
  const dtPolyDetail *pd = &tile->detailMeshes[polyIdx];

  float distMin = FLT_MAX;
  int idxMin = -1;
  for (int i = 0; i < pd->triCount; ++i) {
    const unsigned char *t = &tile->detailTris[(pd->triBase + i) * 4];
    const float *v[3];
    for (int j = 0; j < 3; ++j) {
      if (t[j] < p->vertCount)
        v[j] = &tile->verts[p->verts[t[j]] * 3];
      else
        v[j] = &tile->detailVerts[(pd->vertBase + (t[j] - p->vertCount)) * 3];
    }
    float dist = barDistSqPointToTri(spos, v[0], v[1], v[2]);
    if (dist < distMin) {
      distMin = dist;
      idxMin = i;
    }
  }

  if (idxMin >= 0) {
    const unsigned char *t = &tile->detailTris[(pd->triBase + idxMin) * 4];
    const float *v[3];
    for (int j = 0; j < 3; ++j) {
      if (t[j] < p->vertCount)
        v[j] = &tile->verts[p->verts[t[j]] * 3];
      else
        v[j] = &tile->detailVerts[(pd->vertBase + (t[j] - p->vertCount)) * 3];
    }
    MT_Vector3 tri[3];
    for (size_t j = 0; j < 3; j++)
      tri[j].setValue(v[j][0], v[j][2], v[j][1]);
    MT_Vector3 a, b;
    a = tri[1] - tri[0];
    b = tri[2] - tri[0];
    normal = b.cross(a).safe_normalized();
    return true;
  }

  return false;
}

/* ------------------------------------------------------------------------- */
/* Crowd mode: the object is a detour crowd agent of the navmesh             */
/* ------------------------------------------------------------------------- */

void SCA_SteeringActuator::GetCrowdParams(dtCrowdAgentParams &params)
{
  const float scale = m_navmesh->GetWorldScale();
  const float radius = m_agentRadius / scale;
  memset(&params, 0, sizeof(params));
  params.radius = radius;
  params.height = radius * 4.0f;
  params.maxAcceleration = m_acceleration / scale;
  params.maxSpeed = m_velocity / scale;
  params.collisionQueryRange = m_collisionQueryRange > 0.0f ? m_collisionQueryRange / scale :
                                                               radius * 12.0f;
  params.pathOptimizationRange = m_pathOptimizationRange > 0.0f ? m_pathOptimizationRange / scale :
                                                                   radius * 30.0f;
  params.separationWeight = m_separation;
  params.updateFlags = 0;
  if (!(m_crowdFlags & ACT_STEERING_CROWD_NO_ANTICIPATE))
    params.updateFlags |= DT_CROWD_ANTICIPATE_TURNS;
  if (!(m_crowdFlags & ACT_STEERING_CROWD_NO_TOPOLOGY))
    params.updateFlags |= DT_CROWD_OPTIMIZE_TOPO;
  if (!(m_crowdFlags & ACT_STEERING_CROWD_NO_AVOIDANCE))
    params.updateFlags |= DT_CROWD_OBSTACLE_AVOIDANCE;
  /* the visibility shortcut raycasts ignore area costs (cost zones, mud...) */
  if (!(m_crowdFlags & ACT_STEERING_CROWD_NO_VISIBILITY) && !m_navmesh->HasAreaCosts())
    params.updateFlags |= DT_CROWD_OPTIMIZE_VIS;
  if (m_separation > 0.0f)
    params.updateFlags |= DT_CROWD_SEPARATION;
  params.obstacleAvoidanceType = (unsigned char)(
      3 - ((m_crowdFlags & ACT_STEERING_CROWD_QUALITY_MASK) >> ACT_STEERING_CROWD_QUALITY_SHIFT));
  params.queryFilterType = (unsigned char)m_navmesh->GetCrowdFilter(m_includeFlags, m_excludeFlags);
  params.userData = this;
}

/* the crowd agent state (the recast demo crowd tool): corridor corners (yellow), walls it
 * avoids (red), neighbours (blue), velocity (green) and desired velocity (white) */
void SCA_SteeringActuator::DrawCrowdDebug(const dtCrowdAgent *ag)
{
  const MT_Vector3 pos = m_navmesh->DetourToWorld(ag->npos);
  const MT_Vector3 up(0.0f, 0.0f, 0.1f);
  MT_Vector3 prev = pos;
  for (int i = 0; i < ag->ncorners; i++) {
    const MT_Vector3 corner = m_navmesh->DetourToWorld(&ag->cornerVerts[i * 3]);
    KX_RasterizerDrawDebugLine(prev + up, corner + up, MT_Vector4(1.0f, 0.8f, 0.0f, 1.0f));
    prev = corner;
  }
  for (int i = 0; i < ag->boundary.getSegmentCount(); i++) {
    const float *s = ag->boundary.getSegment(i);
    KX_RasterizerDrawDebugLine(m_navmesh->DetourToWorld(s) + up,
                               m_navmesh->DetourToWorld(s + 3) + up,
                               MT_Vector4(1.0f, 0.1f, 0.1f, 1.0f));
  }
  dtCrowd *crowd = m_navmesh->GetCrowd();
  for (int i = 0; crowd && i < ag->nneis; i++) {
    const dtCrowdAgent *nei = crowd->getAgent(ag->neis[i].idx);
    if (nei && nei->active) {
      KX_RasterizerDrawDebugLine(
          pos + up, m_navmesh->DetourToWorld(nei->npos) + up, MT_Vector4(0.3f, 0.5f, 1.0f, 1.0f));
    }
  }
  KX_RasterizerDrawDebugLine(
      pos + up * 2.0f, pos + up * 2.0f + m_navmesh->DetourVecToWorld(ag->vel), MT_Vector4(0.1f, 1.0f, 0.1f, 1.0f));
  KX_RasterizerDrawDebugLine(
      pos + up * 3.0f, pos + up * 3.0f + m_navmesh->DetourVecToWorld(ag->dvel), MT_Vector4(1.0f, 1.0f, 1.0f, 1.0f));
}

void SCA_SteeringActuator::RemoveCrowdAgent()
{
  if (m_crowdAgent >= 0 && m_navmesh)
    m_navmesh->RemoveCrowdAgent(m_crowdAgent, m_crowdGeneration);
  m_crowdAgent = -1;
  m_crowdHasTarget = false;
}

void SCA_SteeringActuator::UpdateCrowdAgent(double curtime,
                                            KX_GameObject *obj,
                                            const MT_Vector3 &mypos,
                                            const MT_Vector3 &targpos,
                                            bool &terminate)
{
  /* a new crowd (navmesh rebuilt, larger agent added) drops every agent */
  if (m_crowdAgent >= 0 && m_crowdGeneration != m_navmesh->GetCrowdGeneration()) {
    m_crowdAgent = -1;
    m_crowdHasTarget = false;
  }
  dtCrowdAgentParams params;
  if (m_crowdAgent < 0) {
    /* the origin keeps its height above the navmesh */
    MT_Vector3 surface;
    m_surfaceOffset = 0.0f;
    if (m_navmesh->FindNearestPoint(mypos, MT_Vector3(0.5f, 0.5f, 2.0f), nullptr, surface))
      m_surfaceOffset = std::max(float(mypos.z() - surface.z()), 0.0f); /* never below it */
    GetCrowdParams(params);
    m_crowdAgent = m_navmesh->AddCrowdAgent(obj, params, m_surfaceOffset);
    m_crowdGeneration = m_navmesh->GetCrowdGeneration();
    m_crowdHasTarget = false;
    if (m_crowdAgent < 0)
      return;
  }
  dtCrowd *crowd = m_navmesh->GetCrowd();
  if (!crowd)
    return;

  /* parameters changed from python */
  GetCrowdParams(params);
  const dtCrowdAgent *ag = crowd->getAgent(m_crowdAgent);
  if (params.radius > ag->params.radius + 1e-6f || params.radius < ag->params.radius - 1e-6f ||
      params.maxSpeed != ag->params.maxSpeed || params.maxAcceleration != ag->params.maxAcceleration ||
      params.separationWeight != ag->params.separationWeight ||
      params.updateFlags != ag->params.updateFlags ||
      params.queryFilterType != ag->params.queryFilterType ||
      params.obstacleAvoidanceType != ag->params.obstacleAvoidanceType ||
      params.collisionQueryRange != ag->params.collisionQueryRange ||
      params.pathOptimizationRange != ag->params.pathOptimizationRange)
  {
    if (params.radius > crowd->getAgent(m_crowdAgent)->params.radius) {
      /* may need a crowd with a larger radius: register again */
      RemoveCrowdAgent();
      return;
    }
    crowd->updateAgentParameters(m_crowdAgent, &params);
  }

  MT_Vector3 tovect = targpos - mypos;
  const float tovectZ = fabsf(tovect.z());
  tovect.z() = 0.0f;
  /* on the target floor: under (or over) the target on another floor is not there, the
   * crowd first heads there when its quick partial path ends below the target */
  if (m_useTargetVelocity) {
    /* driven by a velocity (player, script): no target, the crowd avoids the others */
    m_crowdHasTarget = false;
    m_navmesh->RequestCrowdVelocity(m_crowdAgent, m_crowdGeneration, m_targetVelocity);
    terminate = false;
  }
  else if (tovect.length2() <= m_distance * m_distance && tovectZ <= std::max(m_distance, 2.0f)) {
    /* arrived: stop there */
    if (m_crowdHasTarget) {
      crowd->resetMoveTarget(m_crowdAgent);
      m_crowdHasTarget = false;
    }
    terminate = true;
  }
  else {
    const float moved = (targpos - m_crowdTarget).length();
    const bool periodElapsed = m_pathUpdatePeriod >= 0 &&
                               curtime - m_pathUpdateTime > ((double)m_pathUpdatePeriod / 1000.0);
    if (!m_crowdHasTarget || (moved > m_agentRadius * 0.5f && (m_pathUpdatePeriod < 0 || periodElapsed)))
    {
      m_crowdHasTarget = m_navmesh->RequestCrowdTarget(m_crowdAgent, m_crowdGeneration, targpos);
      m_crowdTarget = targpos;
      m_pathUpdateTime = curtime;
    }
  }

  m_navmesh->UpdateCrowd(curtime);
  ag = crowd->getAgent(m_crowdAgent);
  if (!ag || !ag->active)
    return;

  m_pathPartial = ag->partial;
  if (m_enableVisualization)
    DrawCrowdDebug(ag);
  m_offMeshLink = ag->state == DT_CROWDAGENT_STATE_OFFMESH ?
                      m_navmesh->FindNearestOffMeshLink(ag->npos) :
                      -1;
  MT_Vector3 newpos = m_navmesh->DetourToWorld(ag->npos);
  newpos.z() += m_surfaceOffset;
  if (m_offMeshLink >= 0 && m_offMeshLink < m_navmesh->GetOffMeshLinkCount()) {
    /* the crowd moves along the link in a straight line: add its arc */
    const KX_NavMeshObject::OffMeshLink &link = m_navmesh->GetOffMeshLink(m_offMeshLink);
    const MT_Vector3 a = m_navmesh->TransformToWorldCoords(link.start);
    const MT_Vector3 b = m_navmesh->TransformToWorldCoords(link.end);
    MT_Vector3 ab = b - a;
    ab.z() = 0.0f;
    MT_Vector3 ap = newpos - a;
    ap.z() = 0.0f;
    const float len2 = ab.length2();
    if (len2 > 1e-8f) {
      float t = std::clamp(float(ap.dot(ab) / len2), 0.0f, 1.0f);
      /* a link may be crossed from its end */
      newpos.z() += 4.0f * link.arc * m_navmesh->GetWorldScale() * t * (1.0f - t);
    }
  }
  MT_Vector3 velocity = m_navmesh->DetourVecToWorld(ag->vel);
  m_steerVec = velocity.fuzzyZero() ? MT_Vector3(0.0f, 0.0f, 0.0f) : velocity.normalized();

  if (obj->IsDynamic()) {
    /* physics moves the object, the crowd follows it (see UpdateCrowd) */
    const MT_Vector3 curvel = obj->GetLinearVelocity();
    velocity.z() = m_lockzvel ? 0.0f : curvel.z();
    obj->setLinearVelocity(velocity, false);
  }
  else {
    obj->ApplyMovement(newpos - mypos, false);
  }
  if (!velocity.fuzzyZero()) {
    MT_Vector3 facing = velocity;
    facing.z() = 0.0f;
    if (!facing.fuzzyZero())
      HandleActorFace(facing);
  }

  if (m_enableVisualization) {
    const MT_Vector4 color = ag->partial ? MT_Vector4(1.0f, 0.4f, 0.0f, 1.0f) :
                                           MT_Vector4(0.2f, 1.0f, 0.4f, 1.0f);
    const MT_Vector3 center = newpos - MT_Vector3(0.0f, 0.0f, m_surfaceOffset - 0.05f);
    MT_Vector3 prev = center + MT_Vector3(m_agentRadius, 0.0f, 0.0f);
    for (int k = 1; k <= 16; k++) {
      const float a = 2.0f * float(M_PI) * k / 16;
      const MT_Vector3 cur = center + MT_Vector3(cosf(a), sinf(a), 0.0f) * m_agentRadius;
      KX_RasterizerDrawDebugLine(prev, cur, color);
      prev = cur;
    }
    KX_RasterizerDrawDebugLine(center, center + velocity, MT_Vector4(1.0f, 1.0f, 0.0f, 1.0f));
    if (m_crowdHasTarget)
      KX_RasterizerDrawDebugLine(center, m_crowdTarget, MT_Vector4(0.6f, 0.6f, 1.0f, 1.0f));
  }
}

/* ------------------------------------------------------------------------- */
/* Stuck detection and recovery                                              */
/* ------------------------------------------------------------------------- */

void SCA_SteeringActuator::SelectNavmesh()
{
  m_selectedRadius = m_agentRadius;
  const std::string group = m_navmesh->GetNavMeshGroup();
  if (group.empty())
    return;
  /* the smallest agent radius of the group that fits this agent, else the largest */
  KX_NavMeshObject *best = nullptr, *largest = nullptr;
  float bestRadius = FLT_MAX, largestRadius = -1.0f;
  EXP_ListValue<KX_GameObject> *objects = m_navmesh->GetScene()->GetObjectList();
  for (KX_GameObject *gameobj : objects) {
    KX_NavMeshObject *nav = dynamic_cast<KX_NavMeshObject *>(gameobj);
    if (!nav || nav->GetNavMeshGroup() != group)
      continue;
    const float radius = nav->GetAgentRadius();
    if (radius >= m_agentRadius - 1e-3f && radius < bestRadius) {
      best = nav;
      bestRadius = radius;
    }
    if (radius > largestRadius) {
      largest = nav;
      largestRadius = radius;
    }
  }
  if (!best)
    best = largest;
  if (best && best != m_navmesh) {
    RemoveCrowdAgent();
    m_navmesh->UnregisterActuator(this);
    m_navmesh = best;
    m_navmesh->RegisterActuator(this);
    m_pathUpdateTime = -1.0;
    m_wayPointIdx = -1;
  }
}

void SCA_SteeringActuator::CheckStuck(double curtime, const MT_Vector3 &mypos, const MT_Vector3 &targpos)
{
  MT_Vector3 totarget = targpos - mypos;
  totarget.z() = 0.0f;
  const float dist = totarget.length();
  if (m_stuckTime <= 0.0f || m_progressClock < 0.0) {
    m_progressClock = curtime;
    m_progressPos = mypos;
    m_progressDist = dist;
    m_stuck = false;
    return;
  }
  if (curtime - m_progressClock < m_stuckTime)
    return;
  /* a tenth of the distance it could cover: neither moved nor got closer */
  const float expected = std::max(0.1f, m_velocity * m_stuckTime * 0.1f);
  MT_Vector3 moved = mypos - m_progressPos;
  moved.z() = 0.0f;
  m_stuck = moved.length() < expected && m_progressDist - dist < expected;
  if (m_stuck && m_mode == KX_STEERING_CROWD && m_crowdAgent >= 0 && m_navmesh &&
      m_navmesh->GetCrowd())
  {
    /* waiting behind other agents is congestion, not being stuck: stepping
     * aside would only push into them */
    const dtCrowdAgent *ag = m_navmesh->GetCrowd()->getAgent(m_crowdAgent);
    const float near = ag->params.radius * 3.0f;
    for (int i = 0; ag && i < ag->nneis; i++) {
      if (ag->neis[i].dist < near * near) {
        m_stuck = false;
        break;
      }
    }
  }
  if (m_stuck) {
    m_stuckCount++;
    RecoverFromStuck(curtime, mypos, targpos);
  }
  m_progressClock = curtime;
  m_progressPos = mypos;
  m_progressDist = dist;
}

void SCA_SteeringActuator::RecoverFromStuck(double curtime,
                                            const MT_Vector3 &mypos,
                                            const MT_Vector3 &targpos)
{
  if (!m_navmesh)
    return;
  if (m_mode == KX_STEERING_PATHFOLLOWING && m_wayPointIdx > 0) {
    /* the polygons ahead (towards the next waypoint, the agent one included) cost more for a while,
     * then plan again: another route if there is one */
    const MT_Vector3 waypoint(&m_path[3 * m_wayPointIdx]);
    MT_Vector3 dir = waypoint - mypos;
    dir.z() = 0.0f;
    if (!dir.fuzzyZero()) {
      const float reach = std::max(3.0f, m_agentRadius * 6.0f);
      std::vector<dtPolyRef> refs;
      dtQueryFilter actfilter;
      m_navmesh->GetRayPolys(mypos, mypos + dir.normalized() * reach, GetQueryFilter(actfilter), refs);
      /* the agent polygon too: a corridor is often one polygon, going back out
       * of it then costs less than crossing it */
      for (size_t i = 0; i < refs.size(); i++)
        m_penalties.push_back(std::make_pair((unsigned long long)refs[i], curtime + 8.0));
    }
    m_pathUpdateTime = -1.0;
  }
  else if (m_mode == KX_STEERING_CROWD && m_crowdAgent >= 0) {
    /* plan the corridor again (a velocity sidestep would push into others) */
    m_crowdHasTarget = false;
  }
}

/* ------------------------------------------------------------------------- */
/* Navigation state and events                                               */
/* ------------------------------------------------------------------------- */

static const char *nav_state_names[] = {"idle", "moving", "arrived", "unreachable", "stuck"};

void SCA_SteeringActuator::SendNavMessage(const std::string &subject, const std::string &body)
{
  KX_GameObject *obj = static_cast<KX_GameObject *>(GetParent());
  KX_Scene *scene = obj->GetScene();
  if (scene && scene->GetNetworkMessageScene()) {
    /* to the object itself: a Message sensor with this subject reacts */
    scene->GetNetworkMessageScene()->SendMessage(obj->GetName(), obj, subject, body);
  }
}

void SCA_SteeringActuator::SetNavState(NavState state)
{
  if (state == m_navState)
    return;
  m_navState = state;
  if (state != NAV_IDLE)
    SendNavMessage(std::string("nav_") + nav_state_names[state], "");
}

void SCA_SteeringActuator::UpdateLinkEvent(int link)
{
  if (link == m_eventLink)
    return;
  if (m_eventLink >= 0)
    SendNavMessage("nav_link_exit", std::to_string(m_eventLink));
  if (link >= 0)
    SendNavMessage("nav_link_enter", std::to_string(link));
  m_eventLink = link;
}

const dtQueryFilter *SCA_SteeringActuator::GetQueryFilter(dtQueryFilter &r_filter) const
{
  const dtQueryFilter *base = m_navmesh->GetFilter();
  if (!m_includeFlags && !m_excludeFlags)
    return base;
  r_filter = *base;
  if (m_includeFlags)
    r_filter.setIncludeFlags((unsigned short)m_includeFlags);
  if (m_excludeFlags)
    r_filter.setExcludeFlags((unsigned short)m_excludeFlags);
  return &r_filter;
}

void SCA_SteeringActuator::HandleActorFace(MT_Vector3 &velocity)
{
  if (m_facingMode == 0 && (!m_navmesh || !m_normalUp))
    return;
  KX_GameObject *curobj = (KX_GameObject *)GetParent();
  MT_Vector3 dir = m_facingMode == 0 ? curobj->NodeGetLocalOrientation().getColumn(1) : velocity;
  if (dir.fuzzyZero())
    return;
  dir.normalize();
  MT_Vector3 up(0, 0, 1);
  MT_Vector3 left;
  MT_Matrix3x3 mat;

  if (m_navmesh && m_normalUp) {
    dtNavMesh *navmesh = m_navmesh->GetNavMesh();
    dtNavMeshQuery *query = m_navmesh->GetNavQuery();
    MT_Vector3 normal;
    MT_Vector3 trpos = m_navmesh->TransformToLocalCoords(curobj->NodeGetWorldPosition());
    if (query && getNavmeshNormal(query, navmesh, m_navmesh->GetFilter(), trpos, normal)) {

      left = (dir.cross(up)).safe_normalized();
      dir = (-left.cross(normal)).safe_normalized();
      up = normal;
    }
  }

  switch (m_facingMode) {
    case 1:  // TRACK X
    {
      left = dir.safe_normalized();
      dir = -(left.cross(up)).safe_normalized();
      break;
    };
    case 2:  // TRACK Y
    {
      left = (dir.cross(up)).safe_normalized();
      break;
    }

    case 3:  // track Z
    {
      left = up.safe_normalized();
      up = dir.safe_normalized();
      dir = left;
      left = (dir.cross(up)).safe_normalized();
      break;
    }

    case 4:  // TRACK -X
    {
      left = -dir.safe_normalized();
      dir = -(left.cross(up)).safe_normalized();
      break;
    };
    case 5:  // TRACK -Y
    {
      left = (-dir.cross(up)).safe_normalized();
      dir = -dir;
      break;
    }
    case 6:  // track -Z
    {
      left = up.safe_normalized();
      up = -dir.safe_normalized();
      dir = left;
      left = (dir.cross(up)).safe_normalized();
      break;
    }
  }

  mat.setValue(left[0], dir[0], up[0], left[1], dir[1], up[1], left[2], dir[2], up[2]);

  KX_GameObject *parentObject = curobj->GetParent();
  if (parentObject) {
    MT_Vector3 localpos;
    localpos = curobj->GetSGNode()->GetLocalPosition();
    MT_Matrix3x3 parentmatinv;
    parentmatinv = parentObject->NodeGetWorldOrientation().inverse();
    mat = parentmatinv * mat;
    mat = m_parentlocalmat * mat;
    curobj->NodeSetLocalOrientation(mat);
    curobj->NodeSetLocalPosition(localpos);
  }
  else {
    curobj->NodeSetLocalOrientation(mat);
  }
}

#ifdef WITH_PYTHON

/* ------------------------------------------------------------------------- */
/* Python functions                                                          */
/* ------------------------------------------------------------------------- */

/* Integration hooks ------------------------------------------------------- */
PyTypeObject SCA_SteeringActuator::Type = {
    PyVarObject_HEAD_INIT(nullptr, 0) "SCA_SteeringActuator",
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
    &SCA_IActuator::Type,
    0,
    0,
    0,
    0,
    0,
    0,
    py_base_new};

PyMethodDef SCA_SteeringActuator::Methods[] = {
    {nullptr, nullptr}  // Sentinel
};

PyAttributeDef SCA_SteeringActuator::Attributes[] = {
    EXP_PYATTRIBUTE_INT_RW("behavior",
                           KX_STEERING_NODEF + 1,
                           KX_STEERING_MAX - 1,
                           true,
                           SCA_SteeringActuator,
                           m_mode),
    EXP_PYATTRIBUTE_RW_FUNCTION(
        "target", SCA_SteeringActuator, pyattr_get_target, pyattr_set_target),
    EXP_PYATTRIBUTE_RW_FUNCTION(
        "navmesh", SCA_SteeringActuator, pyattr_get_navmesh, pyattr_set_navmesh),
    EXP_PYATTRIBUTE_BOOL_RO("pathPartial", SCA_SteeringActuator, m_pathPartial),
    EXP_PYATTRIBUTE_INT_RO("offMeshLink", SCA_SteeringActuator, m_offMeshLink),
    EXP_PYATTRIBUTE_RO_FUNCTION("navState", SCA_SteeringActuator, pyattr_get_navState),
    EXP_PYATTRIBUTE_FLOAT_RW("stuckTime", 0.0f, 60.0f, SCA_SteeringActuator, m_stuckTime),
    EXP_PYATTRIBUTE_RW_FUNCTION("formationOffset",
                                SCA_SteeringActuator,
                                pyattr_get_formationOffset,
                                pyattr_set_formationOffset),
    EXP_PYATTRIBUTE_BOOL_RO("stuck", SCA_SteeringActuator, m_stuck),
    EXP_PYATTRIBUTE_INT_RO("stuckCount", SCA_SteeringActuator, m_stuckCount),
    EXP_PYATTRIBUTE_INT_RW(
        "includeFlags", 0, 0xffff, false, SCA_SteeringActuator, m_includeFlags),
    EXP_PYATTRIBUTE_INT_RW(
        "excludeFlags", 0, 0xffff, false, SCA_SteeringActuator, m_excludeFlags),
    EXP_PYATTRIBUTE_FLOAT_RW(
        "wallAvoidance", 0.0f, 1000.0f, SCA_SteeringActuator, m_wallAvoidance),
    EXP_PYATTRIBUTE_FLOAT_RW("agentRadius", 0.05f, 100.0f, SCA_SteeringActuator, m_agentRadius),
    EXP_PYATTRIBUTE_FLOAT_RW("separation", 0.0f, 20.0f, SCA_SteeringActuator, m_separation),
    EXP_PYATTRIBUTE_RW_FUNCTION("avoidanceQuality",
                                SCA_SteeringActuator,
                                pyattr_get_avoidanceQuality,
                                pyattr_set_avoidanceQuality),
    EXP_PYATTRIBUTE_FLAG_NEGATIVE_RW(
        "anticipateTurns", SCA_SteeringActuator, m_crowdFlags, ACT_STEERING_CROWD_NO_ANTICIPATE),
    EXP_PYATTRIBUTE_FLAG_NEGATIVE_RW(
        "optimizeTopology", SCA_SteeringActuator, m_crowdFlags, ACT_STEERING_CROWD_NO_TOPOLOGY),
    EXP_PYATTRIBUTE_FLAG_NEGATIVE_RW(
        "optimizeVisibility", SCA_SteeringActuator, m_crowdFlags, ACT_STEERING_CROWD_NO_VISIBILITY),
    EXP_PYATTRIBUTE_FLAG_NEGATIVE_RW(
        "obstacleAvoidance", SCA_SteeringActuator, m_crowdFlags, ACT_STEERING_CROWD_NO_AVOIDANCE),
    EXP_PYATTRIBUTE_RW_FUNCTION("targetVelocity",
                                SCA_SteeringActuator,
                                pyattr_get_targetVelocity,
                                pyattr_set_targetVelocity),
    EXP_PYATTRIBUTE_FLOAT_RW(
        "collisionQueryRange", 0.0f, 1000.0f, SCA_SteeringActuator, m_collisionQueryRange),
    EXP_PYATTRIBUTE_FLOAT_RW(
        "pathOptimizationRange", 0.0f, 10000.0f, SCA_SteeringActuator, m_pathOptimizationRange),
    EXP_PYATTRIBUTE_FLOAT_RW("distance", 0.0f, 1000.0f, SCA_SteeringActuator, m_distance),
    EXP_PYATTRIBUTE_FLOAT_RW("velocity", 0.0f, 1000.0f, SCA_SteeringActuator, m_velocity),
    EXP_PYATTRIBUTE_FLOAT_RW("acceleration", 0.0f, 1000.0f, SCA_SteeringActuator, m_acceleration),
    EXP_PYATTRIBUTE_FLOAT_RW("turnspeed", 0.0f, 720.0f, SCA_SteeringActuator, m_turnspeed),
    EXP_PYATTRIBUTE_BOOL_RW("selfterminated", SCA_SteeringActuator, m_isSelfTerminated),
    EXP_PYATTRIBUTE_BOOL_RW("enableVisualization", SCA_SteeringActuator, m_enableVisualization),
    EXP_PYATTRIBUTE_RO_FUNCTION("steeringVec", SCA_SteeringActuator, pyattr_get_steeringVec),
    EXP_PYATTRIBUTE_SHORT_RW("facingMode", 0, 6, true, SCA_SteeringActuator, m_facingMode),
    EXP_PYATTRIBUTE_INT_RW(
        "pathUpdatePeriod", -1, 100000, true, SCA_SteeringActuator, m_pathUpdatePeriod),
    EXP_PYATTRIBUTE_BOOL_RW("lockZVelocity", SCA_SteeringActuator, m_lockzvel),
    EXP_PYATTRIBUTE_RO_FUNCTION("path", SCA_SteeringActuator, pyattr_get_path),
    EXP_PYATTRIBUTE_FLOAT_RW("pathLerpFactor", 0.0f, 10.0f, SCA_SteeringActuator, m_pathLerpFactor),
    EXP_PYATTRIBUTE_NULL  // Sentinel
};

PyObject *SCA_SteeringActuator::pyattr_get_target(EXP_PyObjectPlus *self,
                                                  const struct EXP_PYATTRIBUTE_DEF *attrdef)
{
  SCA_SteeringActuator *actuator = static_cast<SCA_SteeringActuator *>(self);
  if (!actuator->m_target)
    Py_RETURN_NONE;
  else
    return actuator->m_target->GetProxy();
}

int SCA_SteeringActuator::pyattr_set_target(EXP_PyObjectPlus *self,
                                            const struct EXP_PYATTRIBUTE_DEF *attrdef,
                                            PyObject *value)
{
  SCA_SteeringActuator *actuator = static_cast<SCA_SteeringActuator *>(self);
  KX_GameObject *gameobj;

  if (!ConvertPythonToGameObject(actuator->GetLogicManager(),
                                 value,
                                 &gameobj,
                                 true,
                                 "actuator.object = value: SCA_SteeringActuator"))
    return PY_SET_ATTR_FAIL;  // ConvertPythonToGameObject sets the error

  if (actuator->m_target != nullptr)
    actuator->m_target->UnregisterActuator(actuator);

  actuator->m_target = (KX_GameObject *)gameobj;

  if (actuator->m_target)
    actuator->m_target->RegisterActuator(actuator);

  return PY_SET_ATTR_SUCCESS;
}

PyObject *SCA_SteeringActuator::pyattr_get_navmesh(EXP_PyObjectPlus *self,
                                                   const struct EXP_PYATTRIBUTE_DEF *attrdef)
{
  SCA_SteeringActuator *actuator = static_cast<SCA_SteeringActuator *>(self);
  if (!actuator->m_navmesh)
    Py_RETURN_NONE;
  else
    return actuator->m_navmesh->GetProxy();
}

int SCA_SteeringActuator::pyattr_set_navmesh(EXP_PyObjectPlus *self,
                                             const struct EXP_PYATTRIBUTE_DEF *attrdef,
                                             PyObject *value)
{
  SCA_SteeringActuator *actuator = static_cast<SCA_SteeringActuator *>(self);
  KX_GameObject *gameobj;

  if (!ConvertPythonToGameObject(actuator->GetLogicManager(),
                                 value,
                                 &gameobj,
                                 true,
                                 "actuator.object = value: SCA_SteeringActuator"))
    return PY_SET_ATTR_FAIL;  // ConvertPythonToGameObject sets the error

  if (dynamic_cast<KX_NavMeshObject *>(gameobj) == nullptr) {
    PyErr_Format(PyExc_TypeError, "KX_NavMeshObject is expected");
    return PY_SET_ATTR_FAIL;
  }

  actuator->RemoveCrowdAgent();
  actuator->m_selectedRadius = -1.0f;
  if (actuator->m_navmesh != nullptr)
    actuator->m_navmesh->UnregisterActuator(actuator);

  actuator->m_navmesh = static_cast<KX_NavMeshObject *>(gameobj);

  if (actuator->m_navmesh)
    actuator->m_navmesh->RegisterActuator(actuator);

  return PY_SET_ATTR_SUCCESS;
}

PyObject *SCA_SteeringActuator::pyattr_get_avoidanceQuality(EXP_PyObjectPlus *self,
                                                            const struct EXP_PYATTRIBUTE_DEF *attrdef)
{
  SCA_SteeringActuator *actuator = static_cast<SCA_SteeringActuator *>(self);
  return PyLong_FromLong(
      3 - ((actuator->m_crowdFlags & ACT_STEERING_CROWD_QUALITY_MASK) >> ACT_STEERING_CROWD_QUALITY_SHIFT));
}

int SCA_SteeringActuator::pyattr_set_avoidanceQuality(EXP_PyObjectPlus *self,
                                                      const struct EXP_PYATTRIBUTE_DEF *attrdef,
                                                      PyObject *value)
{
  SCA_SteeringActuator *actuator = static_cast<SCA_SteeringActuator *>(self);
  const long quality = PyLong_AsLong(value);
  if ((quality == -1 && PyErr_Occurred()) || quality < 0 || quality > 3) {
    PyErr_SetString(PyExc_ValueError, "actuator.avoidanceQuality = int: 0 to 3");
    return PY_SET_ATTR_FAIL;
  }
  actuator->m_crowdFlags = (actuator->m_crowdFlags & ~ACT_STEERING_CROWD_QUALITY_MASK) |
                           (int(3 - quality) << ACT_STEERING_CROWD_QUALITY_SHIFT);
  return PY_SET_ATTR_SUCCESS;
}

PyObject *SCA_SteeringActuator::pyattr_get_targetVelocity(EXP_PyObjectPlus *self,
                                                          const struct EXP_PYATTRIBUTE_DEF *attrdef)
{
  SCA_SteeringActuator *actuator = static_cast<SCA_SteeringActuator *>(self);
  if (!actuator->m_useTargetVelocity)
    Py_RETURN_NONE;
  return PyObjectFrom(actuator->m_targetVelocity);
}

int SCA_SteeringActuator::pyattr_set_targetVelocity(EXP_PyObjectPlus *self,
                                                    const struct EXP_PYATTRIBUTE_DEF *attrdef,
                                                    PyObject *value)
{
  SCA_SteeringActuator *actuator = static_cast<SCA_SteeringActuator *>(self);
  if (value == Py_None) {
    actuator->m_useTargetVelocity = false;
    actuator->m_crowdHasTarget = false;
    return PY_SET_ATTR_SUCCESS;
  }
  MT_Vector3 velocity;
  if (!PyVecTo(value, velocity))
    return PY_SET_ATTR_FAIL;
  actuator->m_targetVelocity = velocity;
  actuator->m_useTargetVelocity = true;
  return PY_SET_ATTR_SUCCESS;
}

PyObject *SCA_SteeringActuator::pyattr_get_formationOffset(EXP_PyObjectPlus *self,
                                                           const struct EXP_PYATTRIBUTE_DEF *attrdef)
{
  SCA_SteeringActuator *actuator = static_cast<SCA_SteeringActuator *>(self);
  return PyObjectFrom(actuator->m_formationOffset);
}

int SCA_SteeringActuator::pyattr_set_formationOffset(EXP_PyObjectPlus *self,
                                                     const struct EXP_PYATTRIBUTE_DEF *attrdef,
                                                     PyObject *value)
{
  SCA_SteeringActuator *actuator = static_cast<SCA_SteeringActuator *>(self);
  MT_Vector3 offset(0.0f, 0.0f, 0.0f);
  if (value != Py_None && !PyVecTo(value, offset))
    return PY_SET_ATTR_FAIL;
  actuator->m_formationOffset = offset;
  return PY_SET_ATTR_SUCCESS;
}

PyObject *SCA_SteeringActuator::pyattr_get_navState(EXP_PyObjectPlus *self,
                                                    const struct EXP_PYATTRIBUTE_DEF *attrdef)
{
  SCA_SteeringActuator *actuator = static_cast<SCA_SteeringActuator *>(self);
  return PyUnicode_FromString(nav_state_names[actuator->m_navState]);
}

PyObject *SCA_SteeringActuator::pyattr_get_steeringVec(EXP_PyObjectPlus *self,
                                                       const struct EXP_PYATTRIBUTE_DEF *attrdef)
{
  SCA_SteeringActuator *actuator = static_cast<SCA_SteeringActuator *>(self);
  const MT_Vector3 &steeringVec = actuator->GetSteeringVec();
  return PyObjectFrom(steeringVec);
}

static int kx_steering_actuator_get_path_size_cb(void *self)
{
  return ((SCA_SteeringActuator *)self)->m_pathLen;
}

static PyObject *kx_steering_actuator_get_path_item_cb(void *self, int index)
{
  float *path = ((SCA_SteeringActuator *)self)->m_path;
  MT_Vector3 point(&path[3 * index]);
  return PyObjectFrom(point);
}

PyObject *SCA_SteeringActuator::pyattr_get_path(EXP_PyObjectPlus *self,
                                                const struct EXP_PYATTRIBUTE_DEF *attrdef)
{
  return (new EXP_ListWrapper(self,
                              ((SCA_SteeringActuator *)self)->GetProxy(),
                              nullptr,
                              kx_steering_actuator_get_path_size_cb,
                              kx_steering_actuator_get_path_item_cb,
                              nullptr,
                              nullptr))
      ->NewProxy(true);
}

#endif  // WITH_PYTHON

/* eof */
