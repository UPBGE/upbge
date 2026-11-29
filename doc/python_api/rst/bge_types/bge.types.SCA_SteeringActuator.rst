SCA_SteeringActuator(SCA_IActuator)
===================================

.. currentmodule:: bge.types

base class --- :class:`~bge.types.SCA_IActuator`

.. class:: SCA_SteeringActuator

   Steering Actuator for navigation.

   .. attribute:: behavior

      The steering behavior to use. One of :ref:`these constants <logic-steering-actuator>`.

      :type: integer

   .. attribute:: velocity

      Velocity magnitude

      :type: float

   .. attribute:: acceleration

      Max acceleration

      :type: float

   .. attribute:: turnspeed

      Max turn speed

      :type: float

   .. attribute:: distance

      Relax distance

      :type: float

   .. attribute:: target

      Target object

      :type: :class:`~bge.types.KX_GameObject`

   .. attribute:: navmesh

      Navigation mesh

      :type: :class:`~bge.types.KX_GameObject`

   .. attribute:: selfterminated

      Terminate when target is reached

      :type: boolean

   .. attribute:: enableVisualization

      Enable debug visualization

      :type: boolean

   .. attribute:: lockZVelocity

      Disable simulation of linear motion along z axis

      :type: boolean

   .. attribute:: pathUpdatePeriod

      Path update period

      :type: int

   .. attribute:: pathLerpFactor

      Interpolation to smooth steering when changing paths or between different directions of the same path

      :type: float

   .. attribute:: path

      Path point list.

      :type: list of :class:`mathutils.Vector`

   .. attribute:: pathPartial

      Whether the last computed path stops before the target (target unreachable). (read-only)

      :type: boolean

   .. attribute:: includeFlags

      Polygon flags this actuator may traverse, 0 uses the navigation mesh filter.

      :type: int

   .. attribute:: excludeFlags

      Polygon flags this actuator must avoid, 0 uses the navigation mesh filter.

      :type: int

   .. attribute:: wallAvoidance

      Push away from navigation mesh walls closer than this distance, 0 disables it.

      :type: float

   .. attribute:: offMeshLink

      Index of the off-mesh link being crossed (see
      :meth:`~bge.types.KX_NavMeshObject.getOffMeshLinks`), -1 when none: use it to play a
      jump or climb animation. Links are crossed in a straight line. (read-only)

      :type: int

   .. attribute:: agentRadius

      Crowd mode: radius of the crowd agent.

      :type: float

   .. attribute:: separation

      Crowd mode: how strongly the agent keeps apart from its neighbors, 0 disables it.

      :type: float

   .. attribute:: avoidanceQuality

      Crowd mode: obstacle avoidance quality, 0 (few velocity samples, cheap) to 3 (default).

      :type: int

   .. attribute:: anticipateTurns

      Crowd mode: start turning before the path corners (default True).

      :type: bool

   .. attribute:: optimizeTopology

      Crowd mode: shorten the path corridor now and then (default True).

      :type: bool

   .. attribute:: optimizeVisibility

      Crowd mode: take the visible shortcuts of the path (default True, always off on a
      navigation mesh with area costs: the shortcuts ignore them).

      :type: bool

   .. attribute:: obstacleAvoidance

      Crowd mode: avoid the other agents (default True).

      :type: bool

   .. attribute:: targetVelocity

      Crowd mode: a world velocity that drives the agent instead of its target (a player or
      script controlled agent that the others avoid), None to follow the target again.

      :type: :class:`mathutils.Vector` or None

   .. attribute:: collisionQueryRange

      Crowd mode: distance of the neighbours and walls the agent avoids, 0: 12 agent radii.

      :type: float

   .. attribute:: pathOptimizationRange

      Crowd mode: distance of the visibility path shortcuts, 0: 30 agent radii.

      :type: float

   With :attr:`enableVisualization` a crowd agent draws its corridor corners (yellow), the walls
   it avoids (red), its neighbours (blue), its velocity (green) and desired velocity (white).

   In crowd mode (:data:`~bge.logic.KX_STEERING_CROWD`) the object is an agent of the Detour
   crowd of its navigation mesh: agents of the same navigation mesh avoid each other, follow
   corridors and cross off-mesh links. The agent registers when the actuator is activated and
   leaves the crowd when it is deactivated. ``velocity`` and ``acceleration`` are the agent
   limits, ``distance`` the arrival distance and ``pathUpdatePeriod`` the minimum delay before
   following a moving target again. Agents filtered by ``includeFlags``/``excludeFlags`` share
   up to 16 different filters per navigation mesh.

   .. attribute:: navState

      Navigation state: ``'idle'`` (inactive), ``'moving'``, ``'arrived'``, ``'unreachable'``
      (no path, or the end of a partial path) or ``'stuck'``. (read-only)

      When it changes the actuator sends a message to its own object with the subject
      ``nav_<state>`` (``nav_moving``, ``nav_arrived``, ``nav_unreachable``, ``nav_stuck``), and
      ``nav_link_enter`` / ``nav_link_exit`` with the off-mesh link index as body: a Message
      sensor reacts to them without any script.

      :type: string

   .. attribute:: stuckTime

      Seconds without progress (neither moving nor getting closer to the target) after which the
      agent is stuck, 0 disables the detection (default 1.5). A stuck path following agent makes
      the polygons ahead of it expensive for a while and plans again (another route when the
      target is in another polygon), a crowd agent plans its corridor again. A crowd agent
      waiting behind close neighbors is congested, not stuck.

      :type: float

   .. attribute:: stuck

      Whether the agent is stuck. (read-only)

      :type: boolean

   .. attribute:: stuckCount

      Number of times the agent got stuck. (read-only)

      :type: int

   .. attribute:: formationOffset

      Formation slot of the agent in the frame of its target, the leader (x right, y forward):
      the agent goes to the leader position plus the slot turned by the leader orientation. The
      slot is kept on the navigation mesh by sliding from the leader to it, so a formation
      squeezes through narrow corridors and opens again after them. A null vector (or None)
      follows the target itself. See :meth:`~bge.types.KX_NavMeshObject.formationSlots`.

      :type: :class:`mathutils.Vector`
