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
        'BLENDER_EEVEE_GAME',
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
        col.prop(game, "local_space")
        col.prop(game, "prewarm")
        if game.prewarm:
            col.prop(game, "prewarm_time")
        col.prop(game, "rate_over_distance")
        col.prop(game, "emission_shape")
        if game.emission_shape in {'SPHERE', 'CONE', 'RING'}:
            col.prop(game, "shape_radius")
        if game.emission_shape in {'SPHERE', 'RING'}:
            sub_ir = col.column()
            sub_ir.active = not game.shape_emit_from_shell
            sub_ir.prop(game, "shape_inner_radius")
        if game.emission_shape == 'CONE':
            col.prop(game, "shape_angle")
            col.prop(game, "shape_length")
        if game.emission_shape == 'BOX':
            col.prop(game, "shape_box_size")
        if game.emission_shape in {'SPHERE', 'CONE', 'RING', 'BOX'}:
            col.prop(game, "shape_emit_from_shell")
        col.prop(game, "billboard_align")
        col.prop(game, "soft_fade")
        col.prop(game, "spherical_normals")
        col.prop(game, "cast_shadow")
        col.separator()
        col.prop(game, "use_flipbook")
        if game.use_flipbook:
            row = col.row(align=True)
            row.prop(game, "flipbook_cols")
            row.prop(game, "flipbook_rows")
            col.prop(game, "flipbook_random_rotation")
            col.prop(game, "flipbook_random_phase")
            col.prop(game, "flipbook_radial_mask")
            col.separator()
            col.prop(game, "use_optical_flow")
            sub = col.column()
            sub.active = game.use_optical_flow
            sub.prop(game, "optical_flow_strength")
            col.separator()
            col.operator("particle.game_bake_optical_flow", icon='RENDER_ANIMATION')
            col.operator("particle.game_setup_flipbook_material", icon='NODETREE')

        ob = context.object
        slot_index = part.material - 1
        mat = None
        if ob is not None and 0 <= slot_index < len(ob.material_slots):
            mat = ob.material_slots[slot_index].material

        if mat is not None:
            col.separator()
            col.prop(mat, "game_particle_sort", text="Sort Back-to-Front")
            if mat.game_particle_sort:
                col.prop(context.scene.eevee, "game_particle_sort_slices", text="Global Sort Slices")
        col.prop(context.scene.eevee, "use_game_particle_half_res")
        col.separator()
        col.prop(game, "use_size_curve")
        if game.use_size_curve and game.size_curve is not None:
            col.template_curve_mapping(game, "size_curve")
        else:
            row = col.row(align=True)
            row.prop(game, "size_over_life_start", text="Size Scale Start")
            row.prop(game, "size_over_life_end", text="End")
        col.prop(game, "use_color_ramp")
        if game.use_color_ramp and game.color_ramp is not None:
            col.template_color_ramp(game, "color_ramp", expand=True)
        col.prop(game, "angular_velocity")
        col.prop(game, "angular_velocity_random")
        col.separator()
        col.prop(game, "turbulence_strength")
        sub_t = col.column()
        sub_t.active = (game.turbulence_strength > 0.0)
        sub_t.prop(game, "turbulence_scale")
        col.separator()
        col.prop(game, "trail_segments")
        sub_tr = col.column()
        sub_tr.active = (game.trail_segments >= 2)
        sub_tr.prop(game, "trail_width")
        sub_tr.prop(game, "trail_taper")
        sub_tr.prop(game, "trail_min_distance")
        col.separator()
        col.prop(game, "sub_emitter_trigger")
        sub_se = col.column()
        sub_se.active = (game.sub_emitter_trigger != 'NONE')
        sub_se.prop(game, "sub_emitter_object")
        sub_se.prop(game, "sub_emitter_count")
        sub_se.prop(game, "sub_emitter_inherit_velocity")
        col.separator()
        col.prop(game, "morph_target_object")
        sub_mp = col.column()
        sub_mp.active = (game.morph_target_object is not None)
        sub_mp.prop(game, "morph_strength")
        sub_mp.prop(game, "morph_damping")
        col.separator()
        col.prop(game, "vector_field_type")
        if game.vector_field_type != 'NONE':
            col.prop(game, "vector_field_strength")
            col.prop(game, "vector_field_tightness")
            col.prop(game, "vector_field_bounds")
            if game.vector_field_type == 'FGA_FILE':
                col.prop(game, "vector_field_filepath")
            else:
                col.prop(game, "vector_field_resolution")
        col.separator()
        col.prop(game, "capacity")
        col.prop(game, "seed")
        col.prop(game, "cull_distance")
        col.prop(game, "simulate_culled")

        layout.separator()

        col = layout.column()
        col.prop(game, "collision")
        sub = col.column()
        sub.active = (game.collision != 'NONE')
        sub.prop(game, "collision_response")
        if game.mode == 'CPU' and game.collision == 'BULLET':
            sub.prop(game, "ray_budget")
            sub.prop(game, "collision_mask")
        sub.prop(game, "restitution")
        sub.prop(game, "friction")
        if game.collision in {'SCENE_3D', 'DEPTH_AND_3D'}:
            sub.prop(game, "sdf_collider_object", text="SDF Mesh")
            if game.sdf_collider_object is not None:
                sub.prop(game, "sdf_resolution", text="SDF Resolution")


classes = (
    PARTICLE_PT_game_settings,
)

if __name__ == "__main__":  # only for live edit.
    from bpy.utils import register_class
    for cls in classes:
        register_class(cls)
