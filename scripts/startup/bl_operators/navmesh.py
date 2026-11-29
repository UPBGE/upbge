# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

# Navigation mesh helpers of the game engine (UPBGE).

import bpy
from bpy.types import Operator
from mathutils import Vector

# Detour supports 64 area ids.
NAVMESH_MAX_AREAS = 64


def navmesh_used_areas(mesh):
    """Area ids used by the faces and the off-mesh links of a navigation mesh."""
    areas = {0}
    for name in (".recast_area", ".recast_link_area"):
        attr = mesh.attributes.get(name)
        if attr is None or attr.data_type != 'INT':
            continue
        values = [0] * len(attr.data)
        attr.data.foreach_get("value", values)
        areas.update(v for v in values if 0 <= v < NAVMESH_MAX_AREAS)
    return sorted(areas)


class OBJECT_OT_navmesh_area_costs_add(Operator):
    """Author the path cost of each area id of this navigation mesh"""
    bl_idname = "object.navmesh_area_costs_add"
    bl_label = "Add Area Costs"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        return ob is not None and ob.game.physics_type == 'NAVMESH'

    def execute(self, context):
        ob = context.object
        if "recast_area_costs" not in ob:
            ob["recast_area_costs"] = [1.0] * NAVMESH_MAX_AREAS
            ob.id_properties_ui("recast_area_costs").update(min=0.0, soft_max=100.0)
        return {'FINISHED'}


class OBJECT_OT_navmesh_area_costs_remove(Operator):
    """Use the default cost (1) for every area id of this navigation mesh"""
    bl_idname = "object.navmesh_area_costs_remove"
    bl_label = "Remove Area Costs"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        return ob is not None and "recast_area_costs" in ob

    def execute(self, context):
        del context.object["recast_area_costs"]
        return {'FINISHED'}


class OBJECT_OT_navmesh_volume_set(Operator):
    """Use the selected mesh objects as navmesh area volumes (baked with them selected, """ \
        """the walkable area inside their convex hull gets this area id, -1 cuts it)"""
    bl_idname = "object.navmesh_volume_set"
    bl_label = "Set Navmesh Area Volume"
    bl_options = {'REGISTER', 'UNDO'}

    area: bpy.props.IntProperty(
        name="Area",
        description="Area id of the walkable area inside the volume, -1 removes it from the navmesh",
        min=-1,
        max=NAVMESH_MAX_AREAS - 2,
        default=1,
    )

    @classmethod
    def poll(cls, context):
        ob = context.object
        return ob is not None and ob.type == 'MESH' and ob.game.physics_type != 'NAVMESH'

    def execute(self, context):
        obs = [ob for ob in context.selected_objects if ob.type == 'MESH'] or [context.object]
        for ob in obs:
            ob["recast_area_volume"] = self.area
            ob.id_properties_ui("recast_area_volume").update(min=-1, max=NAVMESH_MAX_AREAS - 2)
        return {'FINISHED'}


class OBJECT_OT_navmesh_volume_clear(Operator):
    """Bake the selected mesh objects as navmesh geometry again"""
    bl_idname = "object.navmesh_volume_clear"
    bl_label = "Clear Navmesh Area Volume"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        return ob is not None and "recast_area_volume" in ob

    def execute(self, context):
        for ob in context.selected_objects or [context.object]:
            if "recast_area_volume" in ob:
                del ob["recast_area_volume"]
        return {'FINISHED'}


class OBJECT_OT_navmesh_group_set(Operator):
    """Put the selected navigation meshes in a group: steering actuators using one of them """ \
        """pick the navmesh of the group baked for their agent radius"""
    bl_idname = "object.navmesh_group_set"
    bl_label = "Set Navmesh Group"
    bl_options = {'REGISTER', 'UNDO'}

    name: bpy.props.StringProperty(name="Group", default="default")

    @classmethod
    def poll(cls, context):
        ob = context.object
        return ob is not None and ob.game.physics_type == 'NAVMESH'

    def execute(self, context):
        for ob in context.selected_objects or [context.object]:
            if ob.game.physics_type == 'NAVMESH':
                ob["recast_navmesh_group"] = self.name
        return {'FINISHED'}


class OBJECT_OT_navmesh_data_clear(Operator):
    """Remove the navmesh data stored on the navigation mesh object (the game converts its mesh again)"""
    bl_idname = "object.navmesh_data_clear"
    bl_label = "Clear Stored Navmesh Data"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        return ob is not None and "recast_navmesh_data" in ob

    def execute(self, context):
        del context.object["recast_navmesh_data"]
        return {'FINISHED'}


# ---------------------------------------------------------------------------
# Validation of a navigation mesh, before running the game.

def validate_navmesh(ob, scene=None, select=False):
    """Problems of a navigation mesh object, as a dict of lists (see OBJECT_OT_navmesh_validate)."""
    from mathutils import geometry
    mesh = ob.data
    mesh.calc_loop_triangles()
    mw = ob.matrix_world
    report = {"islands": [], "unconnected_links": [], "dropped_polygons": [], "unindexed_faces": [],
              "empty_volumes": [], "info": []}
    npolys = len(mesh.polygons)
    if npolys == 0:
        if "recast_navmesh_data" in ob:
            report["info"].append("No faces: the game loads the stored navmesh data")
        else:
            report["info"].append("No faces and no stored data: nothing to navigate")
        return report

    recast = _face_values(mesh, ".recast_data", 0)
    # faces connected through shared edges
    parent = list(range(npolys))

    def find(i):
        while parent[i] != i:
            parent[i] = parent[parent[i]]
            i = parent[i]
        return i

    def union(a, b):
        a, b = find(a), find(b)
        if a != b:
            parent[a] = b
    edge_faces = {}
    for poly in mesh.polygons:
        for ek in poly.edge_keys:
            edge_faces.setdefault(ek, []).append(poly.index)
    for faces in edge_faces.values():
        for f in faces[1:]:
            union(faces[0], f)

    # off-mesh links connect the faces near their endpoints
    tris = [(tri.polygon_index, [mw @ mesh.vertices[v].co for v in tri.vertices]) for tri in mesh.loop_triangles]

    def nearest_face(p):
        best, best_d = None, 1e30
        for index, (a, b, c) in tris:
            q = geometry.closest_point_on_tri(p, a, b, c)
            d = (q - p).length
            if d < best_d:
                best, best_d = index, d
        return best, best_d
    radius_attr = mesh.attributes.get(".recast_link_radius")
    for e in mesh.edges:
        if e.key in edge_faces:
            continue
        radius = radius_attr.data[e.index].value if radius_attr else 0.0
        radius = radius if radius > 0.0 else 0.5
        ends = []
        for vi in e.vertices:
            p = mw @ mesh.vertices[vi].co
            face, d = nearest_face(p)
            ends.append((face, d, p))
        far = [p for face, d, p in ends if face is None or d > radius]
        if far:
            report["unconnected_links"].append(
                "Link {:d}: endpoint {} is {:.2f} from the navmesh (radius {:.2f})".format(
                    e.index, tuple(round(c, 2) for c in far[0]), max(d for _f, d, _p in ends), radius))
        elif ends[0][0] is not None and ends[1][0] is not None:
            union(ends[0][0], ends[1][0])

    components = {}
    for i in range(npolys):
        components.setdefault(find(i), []).append(i)
    if len(components) > 1:
        sizes = sorted((sum(mesh.polygons[f].area for f in faces), len(faces)) for faces in components.values())
        for area, count in sizes[:-1]:
            report["islands"].append(
                "Island of {:d} faces ({:.1f} m2) not connected to the main navmesh".format(count, area))

    # navigation polygons the engine drops: border loops over 6 corners
    groups = {}
    for poly in mesh.polygons:
        groups.setdefault(recast[poly.index], []).append(poly.index)
    bad_faces = set()
    for idx, faces in groups.items():
        if idx <= 0:
            report["unindexed_faces"].append("{:d} faces without a navigation polygon index".format(len(faces)))
            bad_faces.update(faces)
            continue
        count = {}
        for f in faces:
            for ek in mesh.polygons[f].edge_keys:
                count[ek] = count.get(ek, 0) + 1
        border = [ek for ek, n in count.items() if n == 1]
        nbrs = {}
        for a, b in border:
            nbrs.setdefault(a, []).append(b)
            nbrs.setdefault(b, []).append(a)
        if any(len(n) != 2 for n in nbrs.values()):
            report["dropped_polygons"].append("Polygon {:d}: its border is not a single loop".format(idx))
            bad_faces.update(faces)
            continue
        corners = 0
        for v, (a, b) in nbrs.items():
            pv, pa, pb = (mesh.vertices[i].co.xy for i in (v, a, b))
            if abs((pa - pv).cross(pb - pv)) > 1e-3 * max((pa - pv).length * (pb - pv).length, 1e-9):
                corners += 1
        if corners > 6:
            report["dropped_polygons"].append(
                "Polygon {:d}: {:d} corners, the game keeps 6 at most".format(idx, corners))
            bad_faces.update(faces)

    if scene is not None:
        centers = [mw @ p.center for p in mesh.polygons]
        for vol in scene.objects:
            if vol.type != 'MESH' or "recast_area_volume" not in vol or vol["recast_area_volume"] < 0:
                continue  # a cut volume removes the faces it covers
            pts = [(vol.matrix_world @ v.co).xy for v in vol.data.vertices]
            if len(pts) < 3:
                continue
            hull = [pts[i] for i in geometry.convex_hull_2d(pts)]
            zs = [(vol.matrix_world @ v.co).z for v in vol.data.vertices]
            inside = any(min(zs) - 1.0 <= c.z <= max(zs) + 1.0 and
                         geometry.intersect_point_tri_2d(c.xy, hull[0], hull[i], hull[i + 1])
                         for c in centers for i in range(1, len(hull) - 1))
            if not inside:
                report["empty_volumes"].append("Area volume {} covers no navmesh face".format(vol.name))

    if select:
        to_select = set(bad_faces)
        if len(components) > 1:
            main = max(components.values(), key=len)
            for faces in components.values():
                if faces is not main:
                    to_select.update(faces)
        for poly in mesh.polygons:
            poly.select = poly.index in to_select
    return report


class OBJECT_OT_navmesh_validate(Operator):
    """Check the active navigation mesh: islands, off-mesh links away from the navmesh, polygons """ \
        """the game drops, faces without index, area volumes covering nothing"""
    bl_idname = "object.navmesh_validate"
    bl_label = "Validate Navmesh"
    bl_options = {'REGISTER'}

    select: bpy.props.BoolProperty(
        name="Select Problems",
        description="Select the faces of the islands and of the dropped polygons",
        default=False,
    )

    @classmethod
    def poll(cls, context):
        ob = context.object
        return (ob is not None and ob.type == 'MESH' and ob.game.physics_type == 'NAVMESH' and
                ob.mode == 'OBJECT')

    def execute(self, context):
        ob = context.object
        report = validate_navmesh(ob, context.scene, self.select)
        keys = ("islands", "unconnected_links", "dropped_polygons", "unindexed_faces", "empty_volumes", "info")
        lines = [line for key in keys for line in report[key]]
        problems = sum(len(report[key]) for key in keys[:-1])
        ob["recast_validation"] = "\n".join(lines) if lines else "No problem found"
        for line in lines:
            self.report({'WARNING'} if problems else {'INFO'}, line)
        if not problems:
            self.report({'INFO'}, "Navmesh {}: no problem found".format(ob.name))
        return {'FINISHED'}


# ---------------------------------------------------------------------------
# Pruning: the faces the agents can't reach from a point (the recast demo prune tool).

def navmesh_reachable_faces(ob, seed):
    """Faces reachable from the face nearest to seed (world space), through shared edges and
    off-mesh links (one way links in their direction). None when the mesh has no faces."""
    from mathutils import geometry
    mesh = ob.data
    if not mesh.polygons:
        return None
    mesh.calc_loop_triangles()
    mw = ob.matrix_world
    tris = [(tri.polygon_index, [mw @ mesh.vertices[v].co for v in tri.vertices]) for tri in mesh.loop_triangles]

    def nearest_face(p):
        best, best_d = None, 1e30
        for index, (a, b, c) in tris:
            d = (geometry.closest_point_on_tri(p, a, b, c) - p).length
            if d < best_d:
                best, best_d = index, d
        return best, best_d

    neighbours = [set() for _ in mesh.polygons]
    edge_faces = {}
    for poly in mesh.polygons:
        for ek in poly.edge_keys:
            edge_faces.setdefault(ek, []).append(poly.index)
    for faces in edge_faces.values():
        for a in faces:
            neighbours[a].update(f for f in faces if f != a)
    oneway = mesh.attributes.get(".recast_link_oneway")
    radius_attr = mesh.attributes.get(".recast_link_radius")
    for e in mesh.edges:
        if e.key in edge_faces:
            continue
        radius = radius_attr.data[e.index].value if radius_attr else 0.0
        radius = radius if radius > 0.0 else 0.5
        (fa, da), (fb, db) = (nearest_face(mw @ mesh.vertices[v].co) for v in e.vertices)
        if fa is None or fb is None or da > radius or db > radius:
            continue
        way = oneway.data[e.index].value if oneway else 0
        if way in {0, 1}:
            neighbours[fa].add(fb)
        if way in {0, 2}:
            neighbours[fb].add(fa)
    start, _d = nearest_face(seed)
    reached = {start}
    todo = [start]
    while todo:
        for n in neighbours[todo.pop()]:
            if n not in reached:
                reached.add(n)
                todo.append(n)
    return reached


class OBJECT_OT_navmesh_prune(Operator):
    """Block the faces the agents can't reach from the 3D cursor (flags 0): islands, closed """         """rooms, roofs (undo with Set Polygon Flags)"""
    bl_idname = "object.navmesh_prune"
    bl_label = "Prune Unreachable"
    bl_options = {'REGISTER', 'UNDO'}

    flags: bpy.props.IntProperty(
        name="Flags",
        description="Flags of the unreachable faces (0 blocks every filter)",
        default=0, min=0, max=65535,
    )

    @classmethod
    def poll(cls, context):
        ob = context.object
        return (ob is not None and ob.type == 'MESH' and ob.game.physics_type == 'NAVMESH' and
                ob.mode == 'OBJECT' and len(ob.data.polygons) > 0)

    def execute(self, context):
        ob = context.object
        mesh = ob.data
        reached = navmesh_reachable_faces(ob, context.scene.cursor.location)
        attr = mesh.attributes.get(".recast_flags")
        if attr is None:
            attr = mesh.attributes.new(".recast_flags", 'INT', 'FACE')
            attr.data.foreach_set("value", [1] * len(mesh.polygons))
        pruned = 0
        for poly in mesh.polygons:
            if poly.index not in reached:
                attr.data[poly.index].value = self.flags
                pruned += 1
        mesh.update()
        self.report({'INFO'}, "{:d} of {:d} faces can't be reached from the 3D cursor".format(
            pruned, len(mesh.polygons)))
        return {'FINISHED'}


# ---------------------------------------------------------------------------
# Named polygon flags: the flag fields as toggles named by the scene flag names.

def navmesh_named_flags(scene):
    """(bit index, name) of the named flags of the scene."""
    return [(i, name) for i, name in enumerate(navmesh_flag_names(scene)) if name]


def draw_flag_toggles(layout, scene, value, setup, columns=4):
    """A toggle per named flag, pressed when the bit is set in value: setup(op) fills the target
    of the object.navmesh_flag_toggle operator."""
    flow = layout.grid_flow(columns=columns, even_columns=True, align=True)
    for bit, name in navmesh_named_flags(scene):
        op = flow.operator("object.navmesh_flag_toggle", text=name, depress=bool(value & (1 << bit)))
        setup(op)
        op.bit = bit
    others = ~sum(1 << bit for bit, _name in navmesh_named_flags(scene)) & 0xffff
    unnamed = value & others
    # every unnamed flag set is the "all flags" of an include filter: nothing to tell
    if unnamed and unnamed != others:
        layout.label(text="Unnamed flags set: {:d}".format(unnamed), icon='INFO')


class OBJECT_OT_navmesh_flag_toggle(Operator):
    """Toggle a named polygon flag"""
    bl_idname = "object.navmesh_flag_toggle"
    bl_label = "Toggle Navmesh Flag"
    bl_options = {'REGISTER', 'UNDO', 'INTERNAL'}

    target: bpy.props.EnumProperty(
        items=(
            ('LINK', "Link", "Flags of an off-mesh link (edge index)"),
            ('PROP', "Property", "An int custom property of the active object"),
        ),
    )
    index: bpy.props.IntProperty(name="Edge Index", default=-1)
    prop: bpy.props.StringProperty(name="Property")
    default: bpy.props.IntProperty(name="Default", description="Value of a missing property", default=0)
    bit: bpy.props.IntProperty(name="Bit", min=0, max=15)

    @classmethod
    def poll(cls, context):
        ob = context.object
        return ob is not None and ob.type == 'MESH'

    def execute(self, context):
        ob = context.object
        mask = 1 << self.bit
        if self.target == 'LINK':
            mesh = ob.data
            if ob.mode != 'OBJECT' or not (0 <= self.index < len(mesh.edges)):
                return {'CANCELLED'}
            attr = mesh.attributes.get(".recast_link_flags")
            if attr is None:
                attr = mesh.attributes.new(".recast_link_flags", 'INT', 'EDGE')
                attr.data.foreach_set("value", [1] * len(mesh.edges))
            attr.data[self.index].value ^= mask
            mesh.update()
        else:
            ob[self.prop] = int(ob.get(self.prop, self.default)) ^ mask
        return {'FINISHED'}


def _area_items(self, context):
    # dynamic enum items must stay referenced while they are used
    scene = context.scene if context else None
    names = navmesh_area_names(scene) if scene is not None and hasattr(scene, "navmesh_area_names") else []
    count = max(len(names), 1) + 4
    items = [(str(i), "{:d} {:s}".format(i, names[i]) if i < len(names) and names[i] else "Area {:d}".format(i),
              "Area id {:d}".format(i), i) for i in range(count)]
    _area_items.cache = items
    return items


class MESH_OT_navmesh_face_flags(Operator):
    """Set the polygon flags (by name) and the area of the selected navmesh faces"""
    bl_idname = "mesh.navmesh_face_flags"
    bl_label = "Set Flags & Area"
    bl_options = {'REGISTER', 'UNDO'}

    set_flags: bpy.props.BoolProperty(name="Set Flags", default=True)
    flags: bpy.props.BoolVectorProperty(name="Flags", size=16, default=(True,) + (False,) * 15)
    set_area: bpy.props.BoolProperty(name="Set Area", default=False)
    area: bpy.props.EnumProperty(name="Area", items=_area_items)

    @classmethod
    def poll(cls, context):
        ob = context.object
        return (ob is not None and ob.type == 'MESH' and ob.mode == 'EDIT' and
                ob.game.physics_type == 'NAVMESH')

    def invoke(self, context, _event):
        return context.window_manager.invoke_props_dialog(self)

    def draw(self, context):
        layout = self.layout
        scene = context.scene
        layout.prop(self, "set_flags")
        col = layout.column()
        col.active = self.set_flags
        flow = col.grid_flow(columns=4, even_columns=True, align=True)
        for bit, name in navmesh_named_flags(scene):
            flow.prop(self, "flags", index=bit, text=name, toggle=True)
        if not any(self.flags):
            col.label(text="No flag: blocked for every agent", icon='INFO')
        layout.prop(self, "set_area")
        row = layout.row()
        row.active = self.set_area
        row.prop(self, "area", text="")

    def execute(self, _context):
        mask = sum(1 << i for i, on in enumerate(self.flags) if on)
        return bpy.ops.mesh.navmesh_face_set(flags=mask if self.set_flags else -1,
                                             area=int(self.area) if self.set_area else -1)


classes = (
    OBJECT_OT_navmesh_flag_toggle,
    MESH_OT_navmesh_face_flags,
    OBJECT_OT_navmesh_prune,
    OBJECT_OT_navmesh_validate,
    OBJECT_OT_navmesh_data_clear,
    OBJECT_OT_navmesh_group_set,
    OBJECT_OT_navmesh_area_costs_add,
    OBJECT_OT_navmesh_area_costs_remove,
    OBJECT_OT_navmesh_volume_set,
    OBJECT_OT_navmesh_volume_clear,
)


# ---------------------------------------------------------------------------
# Viewport overlay: navigation mesh faces tinted by area id or flags, off-mesh
# links as arcs (Navigation Mesh panel > Overlay).

_overlay_handle = None
_overlay_cache = {}


def _value_color(value, alpha):
    """Same stable colors as KX_NavMeshObject.draw(RM_AREAS / RM_FLAGS)."""
    if value == 0:
        return (0.1, 0.8, 1.0, alpha)
    h = (value * 0.61803398875) % 1.0 * 6.0
    x = 1.0 - abs(h % 2.0 - 1.0)
    r, g, b = [(1, x, 0), (x, 1, 0), (0, 1, x), (0, x, 1), (x, 0, 1), (1, 0, x)][min(int(h), 5)]
    return (r, g, b, alpha)


def _face_values(mesh, name, default):
    attr = mesh.attributes.get(name)
    values = [default] * len(mesh.polygons)
    if attr is not None and attr.domain == 'FACE' and attr.data_type == 'INT':
        attr.data.foreach_get("value", values)
    return values


def _overlay_batches(ob, mode):
    import gpu
    from gpu_extras.batch import batch_for_shader
    key = (ob.name, mode)
    cached = _overlay_cache.get(key)
    if cached is not None:
        return cached
    mesh = ob.data
    mesh.calc_loop_triangles()
    mw = ob.matrix_world
    up = (mw.to_3x3() @ Vector((0.0, 0.0, 1.0))).normalized() * 0.03
    if mode == 'FLAGS':
        values = _face_values(mesh, ".recast_flags", 1)
        colors_of = (lambda v: (1.0, 0.1, 0.1, 0.45) if v == 0 else _value_color(v if v != 1 else 0, 0.45))
    else:
        values = _face_values(mesh, ".recast_area", 0)
        colors_of = (lambda v: _value_color(v, 0.45))
    positions, colors = [], []
    for tri in mesh.loop_triangles:
        color = colors_of(values[tri.polygon_index])
        for vi in tri.vertices:
            positions.append(mw @ mesh.vertices[vi].co + up)
            colors.append(color)
    shader = gpu.shader.from_builtin('SMOOTH_COLOR')
    faces = batch_for_shader(shader, 'TRIS', {"pos": positions, "color": colors})
    # off-mesh links: wire edges as arcs
    used = set()
    for poly in mesh.polygons:
        used.update(poly.edge_keys)
    arc = mesh.attributes.get(".recast_link_arc")
    lines = []
    for e in mesh.edges:
        if e.key in used:
            continue
        a = mw @ mesh.vertices[e.vertices[0]].co
        b = mw @ mesh.vertices[e.vertices[1]].co
        height = max(arc.data[e.index].value if arc else 0.0, 0.25 * (b - a).length + 0.2)
        prev = a
        for k in range(1, 13):
            t = k / 12
            cur = a.lerp(b, t)
            cur.z += 4.0 * height * t * (1.0 - t)
            lines += [prev, cur]
            prev = cur
    line_shader = gpu.shader.from_builtin('UNIFORM_COLOR')
    links = batch_for_shader(line_shader, 'LINES', {"pos": lines}) if lines else None
    result = (shader, faces, line_shader, links)
    _overlay_cache[key] = result
    return result


def _draw_overlay():
    import gpu
    context = bpy.context
    scene = context.scene
    mode = getattr(scene, "navmesh_overlay", 'NONE')
    if mode == 'NONE':
        return
    gpu.state.blend_set('ALPHA')
    gpu.state.depth_test_set('LESS_EQUAL')
    for ob in context.visible_objects:
        if ob.type != 'MESH' or ob.game.physics_type != 'NAVMESH' or ob.mode == 'EDIT':
            continue
        shader, faces, line_shader, links = _overlay_batches(ob, mode)
        faces.draw(shader)
        if links is not None:
            line_shader.uniform_float("color", (1.0, 0.9, 0.1, 1.0))
            gpu.state.line_width_set(2.0)
            links.draw(line_shader)
            gpu.state.line_width_set(1.0)
    gpu.state.depth_test_set('NONE')
    gpu.state.blend_set('NONE')


@bpy.app.handlers.persistent
def _overlay_invalidate(*_args):
    _overlay_cache.clear()


NAVMESH_FLAG_NAMES = "Walk,Swim,Door,Jump"
NAVMESH_AREA_NAMES = "Ground,Water,Road,Door,Grass,Jump"


def navmesh_flag_names(scene):
    """The 16 poly flag names of the scene (empty: unnamed)."""
    names = [n.strip() for n in scene.navmesh_flag_names.split(",")][:16]
    return names + [""] * (16 - len(names))


def navmesh_area_names(scene):
    """The area names of the scene, index = area id."""
    return [n.strip() for n in scene.navmesh_area_names.split(",")][:64]


def register():
    global _overlay_handle
    bpy.types.Scene.navmesh_flag_names = bpy.props.StringProperty(
        name="Flag Names",
        description="Names of the navigation polygon flags, comma separated, bit 0 first "
        "(used by the panels and KX_NavMeshObject.flagsFromNames)",
        default=NAVMESH_FLAG_NAMES,
    )
    bpy.types.Scene.navmesh_area_names = bpy.props.StringProperty(
        name="Area Names",
        description="Names of the navigation areas, comma separated, area 0 first "
        "(used by the panels and KX_NavMeshObject.areaFromName)",
        default=NAVMESH_AREA_NAMES,
    )
    bpy.types.Scene.navmesh_tile_size = bpy.props.IntProperty(
        name="Tile Size",
        description="Tile side in cells of Bake Tiled Data (255 at most: tile cache layers)",
        default=32, min=8, max=255,
    )
    bpy.types.Object.navmesh_obstacle = bpy.props.EnumProperty(
        name="Navmesh Obstacle",
        description="The object cuts the tiled navigation meshes (tile cache) in the game, "
        "following it when it moves",
        items=(
            ('NONE', "None", "Not a navmesh obstacle", 0),
            ('CYLINDER', "Cylinder", "A cylinder around the object bounds", 1),
            ('BOX', "Box", "The object bounds, rotated with the object around z", 2),
        ),
        default='NONE',
    )
    bpy.types.Scene.navmesh_overlay = bpy.props.EnumProperty(
        name="Navmesh Overlay",
        description="Tint the navigation meshes in the 3D viewport",
        items=(
            ('NONE', "None", "No overlay"),
            ('AREAS', "Areas", "Faces tinted by area id, off-mesh links as arcs"),
            ('FLAGS', "Flags", "Faces tinted by poly flags (blocked in red), off-mesh links as arcs"),
        ),
        default='NONE',
    )
    if _overlay_handle is None:
        _overlay_handle = bpy.types.SpaceView3D.draw_handler_add(_draw_overlay, (), 'WINDOW', 'POST_VIEW')
    if _overlay_invalidate not in bpy.app.handlers.depsgraph_update_post:
        bpy.app.handlers.depsgraph_update_post.append(_overlay_invalidate)
        bpy.app.handlers.load_post.append(_overlay_invalidate)


def unregister():
    for prop in ("navmesh_flag_names", "navmesh_area_names", "navmesh_tile_size"):
        if hasattr(bpy.types.Scene, prop):
            delattr(bpy.types.Scene, prop)
    if hasattr(bpy.types.Object, "navmesh_obstacle"):
        del bpy.types.Object.navmesh_obstacle
    global _overlay_handle
    if _overlay_handle is not None:
        bpy.types.SpaceView3D.draw_handler_remove(_overlay_handle, 'WINDOW')
        _overlay_handle = None
    for handlers in (bpy.app.handlers.depsgraph_update_post, bpy.app.handlers.load_post):
        if _overlay_invalidate in handlers:
            handlers.remove(_overlay_invalidate)
    del bpy.types.Scene.navmesh_overlay
