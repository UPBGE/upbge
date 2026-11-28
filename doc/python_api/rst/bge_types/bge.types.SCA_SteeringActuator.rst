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
