# SPDX-FileCopyrightText: 2026 UPBGE Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

from bpy.types import Panel


class PARTICLE_PT_game_settings(Panel):
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "particle"
    bl_label = "Game Engine"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_EEVEE_GAME',
        'BLENDER_WORKBENCH',
    }

    @classmethod
    def poll(cls, context):
        psys = context.particle_system
        if psys is None or psys.settings is None:
            return False
        return (
            psys.settings.type == 'EMITTER' and
            context.engine in cls.COMPAT_ENGINES
        )

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        psys = context.particle_system
        part = psys.settings
        game = part.game

        col = layout.column()
        col.prop(game, "mode")
        col.prop(game, "emission")
        col.prop(game, "billboard_align")
        col.prop(game, "capacity")
        col.prop(game, "seed")
        col.prop(game, "cull_distance")
        col.prop(game, "simulate_culled")

        layout.separator()

        col = layout.column()
        col.enabled = (game.mode == 'CPU')
        col.prop(game, "collision")
        sub = col.column()
        sub.active = (game.collision == 'BULLET')
        sub.prop(game, "collision_response")
        sub.prop(game, "ray_budget")
        sub.prop(game, "collision_mask")
        sub.prop(game, "restitution")
        sub.prop(game, "friction")

        ob = context.object
        slot_index = part.material - 1
        mat = None
        if ob is not None and 0 <= slot_index < len(ob.material_slots):
            mat = ob.material_slots[slot_index].material

        if mat is not None:
            layout.separator()
            layout.prop(mat, "game_particle_sort", text="Sort Back-to-Front")


classes = (
    PARTICLE_PT_game_settings,
)

if __name__ == "__main__":  # only for live edit.
    from bpy.utils import register_class
    for cls in classes:
        register_class(cls)
