KX_NavMeshObject(KX_GameObject)
===============================

.. currentmodule:: bge.types

base class --- :class:`~bge.types.KX_GameObject`

.. class:: KX_NavMeshObject

   Python interface for using and controlling navigation meshes.

   Positions are world space vectors. Every query takes optional ``includeFlags`` and
   ``excludeFlags`` arguments (int within 0..65535, or None) that override the navigation
   mesh filter for that call only: a polygon is usable when
   ``flags & includeFlags != 0`` and ``flags & excludeFlags == 0``.

   :meth:`findPath`, :meth:`raycast` and :meth:`findPolysAroundCircle` also take python
   callbacks refining the filter for that call:

   * ``passFunction(center, area, flags)`` returns whether a polygon (center in world space)
     can be used.
   * ``costFunction(start, end, area, flags)`` returns the multiplier (>= 0) of the cost of
     moving from start to end over a polygon of that area, on top of the area cost.

   They are called many times per query (once per visited polygon or edge): keep them short.
   An exception raised by a callback stops the query and is raised by the method.

   The default query filter can be authored on the navigation mesh object: the Physics
   properties "Area Costs" box sets the ``recast_area_costs`` custom property (cost of each
   area id) and the ``recast_include_flags`` / ``recast_exclude_flags`` integer custom
   properties set the default flags. They are applied when the game starts; :meth:`rebuild`
   keeps the values changed at runtime.

   .. attribute:: includeFlags

      Polygon flags the default query filter accepts (0..65535, default all).

      :type: int

   .. attribute:: excludeFlags

      Polygon flags the default query filter rejects (0..65535, default 0).

      :type: int

   .. method:: findPath(start, goal, options=0, includeFlags=None, excludeFlags=None, info=False, passFunction=None, costFunction=None, anyAngle=False)

      Finds the path from start to goal points.

      :arg start: the start point
      :type start: 3D Vector
      :arg goal: the goal point
      :type goal: 3D Vector
      :arg options: 0, :data:`~bge.logic.PATH_AREA_CROSSINGS` or :data:`~bge.logic.PATH_ALL_CROSSINGS`
         (add a point where the path crosses an area change / every polygon edge)
      :type options: int
      :arg info: return a dict ``{'points', 'partial', 'offMeshLinks'}`` (None when there is no
         path), offMeshLinks holds for each point the off-mesh link starting there or -1
      :type info: bool
      :arg anyAngle: shortcut the polygon corridor with raycasts during the search (straighter
         paths on fine or regular navigation meshes, a bit slower)
      :type anyAngle: bool
      :return: a path as a list of points
      :rtype: list of points

   .. method:: requestPath(start, goal, includeFlags=None, excludeFlags=None, anyAngle=False)

      Starts a path search spread over several frames (many agents, long paths): advance it
      with :meth:`pollPath`. Pending requests are dropped when the navigation mesh is rebuilt.

      :return: the request id
      :rtype: int

   .. method:: pollPath(id, maxIterations=100)

      Advances a requested search by at most maxIterations nodes.

      :return: None while it searches, then a dict ``{'points', 'partial', 'offMeshLinks',
         'failed'}`` (failed when start or goal is not over the navigation mesh), the request is
         then forgotten
      :rtype: dict or None

   .. method:: cancelPath(id)

      :return: whether the request existed
      :rtype: bool

   .. method:: raycast(start, goal, includeFlags=None, excludeFlags=None, info=False, passFunction=None, useCosts=False)

      Raycast from start to goal points along the navigation mesh surface.

      :arg start: the start point
      :type start: 3D Vector
      :arg goal: the goal point
      :type goal: 3D Vector
      :arg info: return a dict ``{'t', 'clear', 'position', 'normal'}`` (None when start is
         not over the navigation mesh), plus ``'cost'`` (path cost of the ray with the area costs)
         when useCosts is True
      :type info: bool
      :return: the hit factor, 0..1 (1 means the ray reached the goal)
      :rtype: float

   .. method:: findNearestPoint(pos, halfExtents=(2, 2, 4), includeFlags=None, excludeFlags=None)

      Finds the closest point on the navigation mesh within a search box.

      :arg pos: the query point
      :type pos: 3D Vector
      :arg halfExtents: half size of the search box along the world x, y, z axes
      :type halfExtents: 3D Vector
      :return: the closest point or None
      :rtype: Vector

   .. method:: findDistanceToWall(pos, maxRadius=2.0, includeFlags=None, excludeFlags=None)

      Finds the distance to the nearest navigation mesh wall.

      :return: ``(distance, position, normal)``, ``(maxRadius, None, None)`` when no wall is
         within maxRadius, or None when pos is not over the navigation mesh
      :rtype: tuple

   .. attribute:: agentRadius

      Radius of the agents the navigation mesh was made for (world units): baked into the
      ``recast_agent_radius`` property by "Create Navigation Mesh", the build settings of
      :meth:`buildTiled`, else the scene navigation mesh settings. (read-only)

      :type: float

   .. attribute:: navmeshGroup

      Group of the navigation mesh (``recast_navmesh_group`` property, Physics properties > Set
      Navmesh Group), empty when none. Bake one navigation mesh per agent size and put them in
      a group: a steering actuator using any of them picks the one with the smallest agent
      radius that fits its :attr:`~bge.types.SCA_SteeringActuator.agentRadius` (the largest
      otherwise), when activated and when its agentRadius changes. (read-only)

      :type: string

   .. attribute:: tileCount

      Number of tiles of the navigation mesh (1 for an authored navigation mesh). A tiled
      navigation mesh has one tile per floor (layer) of each grid cell. (read-only)

      :type: int

   .. method:: buildTiled(objects, settings=None)

      Builds a tiled navigation mesh at runtime from the meshes of the given game objects,
      replacing the authored one: large worlds, procedural levels. Positions keep using world
      space, the navigation mesh object transform still applies.

      The off-mesh links are the wire edges of the navigation mesh object mesh (as for an
      authored navigation mesh), built in the tiles: a link connects to its own tile and the 8
      around it only, keep it shorter than a tile (``tileSize`` × ``cellSize``).

      The mesh objects of the scene with a ``recast_area_volume`` property (Physics properties,
      Area Volume) are area volumes, not geometry: the walkable area in their convex hull gets
      their area, or is cut (-1). :meth:`rebuildTiles` follows the volumes moved since.

      The tiles are kept in a DetourTileCache: every grid cell is rasterized once into one
      heightfield layer per floor, the obstacles are cut from the layers. Its polygons have no
      detail mesh (heights within ``cellHeight``) and ``tileSize`` is 255 cells at most.

      :arg objects: game objects or object names (every object with that name is used, added
         objects included)
      :type objects: list
      :arg settings: overrides of the scene navigation mesh settings: ``cellSize``,
         ``cellHeight``, ``agentHeight``, ``agentRadius``, ``agentClimb``, ``maxSlope``
         (degrees), ``regionMinSize``, ``regionMergeSize``, ``edgeMaxLen``, ``edgeMaxError``,
         ``vertsPerPoly``, ``detailSampleDist``, ``detailSampleMaxError``, ``tileSize``
         (cells per tile side, default 32, 255 at most) and the heightfield filters
         ``filterLowHanging``, ``filterLedges``, ``filterLowHeight`` (booleans, default from
         the scene Filtering settings)
      :type settings: dict
      :return: the number of tiles built
      :rtype: int

   .. method:: rebuildTiles(min, max)

      Builds again the tiles of a tiled navigation mesh overlapping the world box min..max from
      the current geometry of its objects (moved, added or removed objects): agents keep using
      the rest of the navigation mesh and replan through the new tiles.

      :return: the number of tiles rebuilt
      :rtype: int

   .. attribute:: obstacleCount

      Number of dynamic obstacles. (read-only)

      :type: int

   .. method:: addObstacle(position, radius, height=2.0)

      Cuts a cylinder (bottom center at position) out of a tiled navigation mesh
      (:meth:`buildTiled`, or tiled navigation mesh data: editor bake, :meth:`setNavMeshData`),
      grown by the agent radius. Only the floors it overlaps are cut, the
      layers of the tiles it touches are built again (about 0.1 ms per tile layer, nothing is
      rasterized). An obstacle touches 8 tile layers at most: keep it smaller than a tile.
      The obstacles stay through :meth:`rebuildTiles` and :meth:`rebuild`, 1024 at most.

      :return: the obstacle id, -1 when there are too many
      :rtype: int

   The mesh objects with a Navmesh Obstacle shape (Physics properties, ``navmesh_obstacle``:
   cylinder or box around their bounds) are obstacles of the navigation meshes with a tile cache
   of their scene without any script: added at the start (and when added to the scene), moved
   with the object (over half a cell or 2 degrees), removed with it.

   .. method:: addBoxObstacle(position, halfExtents, angle=0.0)

      Cuts a box (bottom center at position, half sizes x, y, z, rotated by angle radians around
      z) out of a tiled navigation mesh, grown by the agent radius (square corners).

      :return: the obstacle id
      :rtype: int

   .. method:: moveObstacle(id, position, angle=None)

      Moves an obstacle (doors, vehicles...): the tiles it leaves and enters are built again.

      :return: whether the obstacle exists
      :rtype: bool

   .. method:: removeObstacle(id)

      :return: whether the obstacle existed
      :rtype: bool

   .. method:: pathDistance(start, goal, includeFlags=None, excludeFlags=None, anyAngle=False)

      :return: the walking distance along the path from start to goal, None when goal can't
         be reached (no path or a partial one)
      :rtype: float or None

   .. method:: reachable(start, goal, maxDistance=None, includeFlags=None, excludeFlags=None)

      :return: whether goal can be reached from start, within maxDistance walking when given
      :rtype: bool

   .. method:: findPaths(pairs, options=0, includeFlags=None, excludeFlags=None, anyAngle=False)

      Paths of several ``(start, goal)`` pairs in one call.

      :return: a list of point lists, empty for pairs without a path
      :rtype: list

   .. method:: findPolysAroundShape(points, includeFlags=None, excludeFlags=None)

      Like :meth:`findPolysAroundCircle` with a convex world polygon (3 to 24 points) instead
      of a circle: the polygons reached by a graph search from its center and touching it.

      :return: dicts ``{'center', 'flags', 'area', 'cost'}``
      :rtype: list of dict

   .. method:: findSmoothPath(start, goal, stepSize=0.5, maxPoints=2048, includeFlags=None, excludeFlags=None)

      The path walked from start to goal in steps of stepSize along the navigation mesh surface
      (the recast demo "Pathfind Follow"), off-mesh links in one step: trajectory previews,
      curves, cameras.

      :return: world points, empty when goal can't be reached
      :rtype: list of :class:`mathutils.Vector`

   .. method:: findNearestTarget(start, targets, maxDistance=0.0, includeFlags=None, excludeFlags=None)

      The target nearest to start by walking, from one graph search for all of them (Dijkstra,
      ``getPathFromDijkstraSearch``): the closest health pack, exit or cover. The search covers
      the polygons within maxDistance (0: as far as the query node pool goes).

      :arg targets: world points
      :return: ``{'index', 'distance', 'points'}`` (the straight path to it) or None when no
         target is reached
      :rtype: dict or None

   .. attribute:: flagNames

      The names of the 16 polygon flags (Scene properties, Navigation Mesh: Flag Names; "Walk,
      Swim, Door, Jump" by default), empty for the unnamed ones. (read-only)

      :type: list of str

   .. attribute:: areaNames

      The names of the areas, index = area id (Scene properties: Area Names; "Ground, Water,
      Road, Door, Grass, Jump" by default). (read-only)

      :type: list of str

   .. method:: flagsFromNames(names)

      :return: the polygon flags mask of the flag names, for filters and setPolyFlags
      :rtype: int
      :raises ValueError: an unknown name

   .. method:: areaFromName(name)

      :return: the area id of an area name
      :rtype: int
      :raises ValueError: an unknown name

   .. method:: getStats()

      :return: ``{'tiles', 'polygons', 'vertices', 'offMeshLinks', 'layers', 'dataSize',
         'obstacles'}``: tiles of the navigation mesh, its polygons (off-mesh links apart) and
         vertices, tile cache layers, bytes of the tiles and layers, obstacles
      :rtype: dict

   .. method:: getObstacleState(id)

      :return: ``'pending'`` while the tiles of an obstacle change are not built (asyncRebuild),
         ``'built'``, None when there is no such obstacle
      :rtype: str or None

   .. method:: pruneUnreachable(seed, flags=0)

      The polygons agents can't reach from seed (through the polygon links, off-mesh links in
      their direction) get flags: 0 blocks them for every filter. The editor has the same tool
      on the navmesh faces (Prune Unreachable, from the 3D cursor). Tile builds reset the
      flags of their tiles.

      :arg seed: a world point on the navigation mesh
      :return: the number of polygons changed
      :rtype: int
      :raises ValueError: seed is not on the navigation mesh

   .. method:: getWallSegments(position, radius, includeFlags=None, excludeFlags=None)

      The walls of the navigation mesh around position (local neighbourhood of polygons):
      boundaries to steer away from or to place things along.

      :return: ``(start, end)`` tuples of world points, the segments within radius
      :rtype: list of tuple

   .. attribute:: crowdMaxAgents

      Number of agents of the Detour crowd, used when the crowd is created (first crowd agent,
      rebuild, larger agent radius). Default 256.

      :type: int

   .. attribute:: asyncRebuild

      Bake the tiles of :meth:`rebuildTiles` in a background thread and spread the obstacle
      changes over the next frames (about 1 ms of tile builds per frame): the calls return at
      once and the new tiles replace the old ones at the end of a later logic frame (in call
      order), the old tiles stay usable meanwhile. Default False: the tiles are built in the
      call.

      :type: bool

   .. attribute:: pendingTiles

      Number of tiles still baking in the background plus the obstacle changes not built
      yet. (read-only)

      :type: int

   .. method:: setStreaming(enable)

      Tile streaming for large worlds: True keeps a copy of every tile of the navigation mesh
      so that :meth:`updateStreaming` loads only the tiles near a position; False loads every
      tile back. While streaming, a path whose goal is on an unloaded tile heads (partial path)
      for the loaded polygon closest to it, the next tiles load on the way.

   .. method:: updateStreaming(center, radius)

      Loads the stored tiles within radius of center and unloads the others (an unloaded tile
      keeps its runtime flags and areas). Call it every few frames with the player position.

      :return: ``(loaded, unloaded)`` tile counts
      :rtype: tuple

   .. attribute:: streamedTileCount

      Number of tiles in the streaming store, 0 when not streaming. (read-only)

      :type: int

   .. method:: findCover(threat, center, radius, eyeHeight=1.5, minDistance=0.0, spacing=1.0, maxResults=8, includeFlags=None, excludeFlags=None)

      Cover search: points along the walls of the polygons reachable from center within
      radius (path cost), moved off the wall by the agent radius, where a physics ray from the
      threat eye (threat + eyeHeight) to the point eye is blocked by an object.

      :arg threat: the threat position, or a game object (its own collider is ignored)
      :arg spacing: distance between the points sampled along a wall
      :arg minDistance: minimum horizontal distance between a cover point and the threat
      :return: dicts ``{'position', 'normal', 'cost'}`` sorted by path cost from center, normal
         points away from the wall next to the point
      :rtype: list of dict

   .. method:: addCostZone(position, radius, cost, duration=0.0, height=4.0)

      Makes the polygons within radius of position (and within height of it vertically) cost
      ``cost`` for every query and agent of the navigation mesh, crowd agents included:
      danger areas, crowds, smoke, fire. The polygons get a reserved area id (48..63) with that
      area cost; where zones overlap the most expensive one wins. Up to 16 zones at once.

      :arg duration: seconds before the zone expires (checked when the navigation mesh is
         queried), 0 keeps it until :meth:`removeCostZone`
      :type duration: float
      :return: the zone id
      :rtype: int

   .. method:: removeCostZone(id)

      Removes a cost zone, its polygons get their area back.

      :return: whether the zone existed
      :rtype: bool

   .. method:: getCostZones()

      :return: the active zones as dicts ``{'id', 'position', 'radius', 'cost', 'remaining',
         'polygons'}`` (remaining seconds, -1 when permanent)
      :rtype: list of dict

   .. method:: formationSlots(shape, count, spacing=1.5)

      Formation slots for :attr:`~bge.types.SCA_SteeringActuator.formationOffset`, in the leader
      frame (x right, y forward)::

         for act, slot in zip(followers, navmesh.formationSlots('WEDGE', len(followers), 1.5)):
             act.formationOffset = slot

      :arg shape: ``'LINE'``, ``'COLUMN'``, ``'WEDGE'``, ``'CIRCLE'`` or ``'BOX'``
      :type shape: string
      :return: the slots
      :rtype: list of :class:`mathutils.Vector`

   .. method:: getNavMeshData()

      The navigation mesh data: every Detour tile with its off-mesh links and the flags and
      areas changed at runtime, to save a runtime built navigation mesh or a navigation mesh
      state. A tiled navigation mesh adds its tile cache layers, so the loaded one can have
      obstacles. The obstacles are not saved: the tiles they cut stay cut until an obstacle
      change builds them again (remove them first for a clean navigation mesh).

      :return: the data
      :rtype: bytes

   .. method:: setNavMeshData(data)

      Replaces the navigation mesh by data from :meth:`getNavMeshData`, without converting or
      baking anything. The loaded navigation mesh is not tiled anymore for :meth:`rebuildTiles`
      (it has no source objects), it takes obstacles when the data has tile cache layers (a
      tiled navigation mesh, or the editor "Bake Tiled Navmesh Data"). Crowd agents register
      again, pending path requests and the obstacles are dropped.

      A navigation mesh object with a ``recast_navmesh_data`` bytes custom property loads it
      when the game starts (and on :meth:`rebuild`) instead of converting its mesh::

         # in Blender, once the data was saved to a file from the game
         bpy.data.objects["Navmesh"]["recast_navmesh_data"] = open(path, "rb").read()

      :arg data: the data
      :type data: bytes
      :raises ValueError: invalid or truncated data

   .. method:: getOffMeshLinks()

      Off-mesh links connect two points of the navigation mesh that walking can't join
      (jumps, ladders, teleports). They are authored as wire edges of the navigation mesh
      (Physics properties > Add Off-Mesh Link in edit mode, with the two vertices selected).

      :return: a list of dicts ``{'start', 'end', 'radius', 'bidirectional', 'flags', 'area',
         'connected', 'arc', 'speed'}``, connected is False when an endpoint is farther than
         radius from the navigation mesh; arc is the jump arc height and speed the speed factor
         agents use along the link (authored, kept in the navigation mesh data)
      :rtype: list of dict

   .. method:: setOffMeshLinkFlags(index, flags)

      Sets the flags of an off-mesh link (0 closes it for every filter).

      :arg index: the link index in :meth:`getOffMeshLinks`
      :type index: int
      :return: whether the link exists in the navigation mesh
      :rtype: bool

   .. method:: findRandomPoint(includeFlags=None, excludeFlags=None)

      Returns a random point on the navigation mesh, polygons are weighted by area.

      :return: a point or None
      :rtype: Vector

   .. method:: findRandomPointAroundCircle(center, radius, includeFlags=None, excludeFlags=None)

      Returns a random point reachable from center. The radius limits the polygons visited
      by the search, the point is not strictly inside the circle.

      :arg center: the search center
      :type center: 3D Vector
      :arg radius: the search radius (> 0)
      :type radius: float
      :return: a point or None
      :rtype: Vector

   .. method:: findPolysAroundCircle(center, radius, includeFlags=None, excludeFlags=None, passFunction=None, costFunction=None)

      Returns the polygons reached by a search along the navigation graph from center,
      limited by radius (walls and filtered polygons stop it).

      :return: a list of dicts ``{'center', 'flags', 'area', 'cost'}``, cost is the path cost
         from center to the polygon (0 for the start polygon)
      :rtype: list of dict

   .. method:: moveAlongSurface(start, goal, includeFlags=None, excludeFlags=None)

      Moves from start towards goal constrained to the navigation mesh: the movement slides
      along walls instead of crossing them. Meant for small per frame displacements.

      :return: the reached position or None when start is not over the navigation mesh
      :rtype: Vector

   .. method:: seedRandom(seed)

      Seeds the random generator of the random point queries (shared by every navigation
      mesh) to get repeatable results.

      :arg seed: the seed
      :type seed: int

   .. method:: getPolyFlags(pos)

      :return: the flags of the polygon under pos, or None
      :rtype: int

   .. method:: setPolyFlags(pos, flags)

      Sets the flags of the polygon under pos (0 blocks every filter).

      :return: whether a polygon was found and updated
      :rtype: bool

   .. method:: getPolyArea(pos)

      :return: the area id (0..63) of the polygon under pos, or None
      :rtype: int

   .. method:: setPolyArea(pos, area)

      Sets the area id (0..63) of the polygon under pos.

      :return: whether a polygon was found and updated
      :rtype: bool

   .. method:: getAreaCost(area)

      :return: the path cost multiplier of an area id
      :rtype: float

   .. method:: setAreaCost(area, cost)

      Sets the path cost multiplier (>= 0) of an area id for the default filter.

   .. method:: draw(mode=RM_TRIS)

      Draws a debug mesh for the navigation mesh.

      :arg mode: the drawing mode (one of :ref:`these constants <navmesh-draw-mode>`)
      :type mode: int
      :return: None

   .. method:: rebuild()

      Rebuild the navigation mesh (runtime flags and areas are reset to the authored ones).

      :return: None
