# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

# Navigation mesh helpers of the game engine (UPBGE).

import bpy
from bpy.types import Operator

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
