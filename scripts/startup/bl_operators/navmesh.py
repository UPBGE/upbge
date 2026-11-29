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


classes = (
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


def register():
    global _overlay_handle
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
    global _overlay_handle
    if _overlay_handle is not None:
        bpy.types.SpaceView3D.draw_handler_remove(_overlay_handle, 'WINDOW')
        _overlay_handle = None
    for handlers in (bpy.app.handlers.depsgraph_update_post, bpy.app.handlers.load_post):
        if _overlay_invalidate in handlers:
            handlers.remove(_overlay_invalidate)
    del bpy.types.Scene.navmesh_overlay
