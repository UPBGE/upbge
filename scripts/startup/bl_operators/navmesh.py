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


classes = (
    OBJECT_OT_navmesh_area_costs_add,
    OBJECT_OT_navmesh_area_costs_remove,
)
