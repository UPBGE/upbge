# SPDX-FileCopyrightText: 2026 UPBGE Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

# Panels of the EEVEE Game render engine ('BLENDER_EEVEE_GAME'), which draws the viewport and the
# game engine. They hold only the settings that EEVEE-Game reads, and they stand in for the EEVEE
# panels of the same settings, which do not show with this engine. The panels shared by every
# engine (output, physics, game, material nodes...) list 'BLENDER_EEVEE_GAME' in their own
# COMPAT_ENGINES. Most settings are the EEVEE properties: EEVEE-Game reads the same scene data.

from bpy.types import Operator, Panel
from bpy.props import BoolProperty


class EEVEEGameButtonsPanel:
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    COMPAT_ENGINES = {'BLENDER_EEVEE_GAME'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)


class EEVEEGameRenderPanel(EEVEEGameButtonsPanel):
    bl_context = "render"


# -----------------------------------------------------------------------------
# Render properties: scene settings


class RENDER_PT_eevee_game_antialiasing(EEVEEGameRenderPanel, Panel):
    bl_label = "Anti-Aliasing"

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        props = context.scene.eevee

        col = layout.column()
        col.prop(props, "game_aa_method", text="Method")
        temporal = props.game_aa_method not in {'NONE', 'FXAA', 'SMAA'}
        sub = col.column()
        sub.active = temporal
        sub.prop(props, "game_upscale_quality", text="Quality")
        sub.prop(props, "game_upscale_sharpness")


class RENDER_PT_eevee_game_gi(EEVEEGameRenderPanel, Panel):
    # Diffuse indirect light: a method for the light beyond the screen (the baked light probes,
    # dynamic probes traced in a voxelization of the scene, or patch radiosity), with or without
    # the screen space bounce on top. Off, none at all.
    bl_label = "Global Illumination"
    bl_options = {'DEFAULT_CLOSED'}

    def draw_header(self, context):
        self.layout.prop(context.scene.eevee, "use_game_gi", text="")

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        props = context.scene.eevee

        layout.active = props.use_game_gi
        layout.prop(props, "game_gi_mode")


class EEVEEGameGISubPanel(EEVEEGameRenderPanel):
    bl_parent_id = "RENDER_PT_eevee_game_gi"
    # The method this subpanel sets up ('DDGI', 'RADIOSITY'), or None for the SSGI.
    gi_method = None

    @classmethod
    def poll(cls, context):
        if not super().poll(context):
            return False
        props = context.scene.eevee
        if cls.gi_method is None:
            return props.use_game_ssgi
        return props.game_gi_method == cls.gi_method

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.active = context.scene.eevee.use_game_gi
        self.draw_settings(context, layout, context.scene.eevee)


class RENDER_PT_eevee_game_gi_ddgi(EEVEEGameGISubPanel, Panel):
    bl_label = "DDGI"
    gi_method = 'DDGI'

    def draw_settings(self, context, layout, props):
        col = layout.column(align=True)
        col.prop(props, "game_gi_distance")
        col.prop(props, "game_gi_resolution")
        col.prop(props, "game_gi_ray_count")


class RENDER_PT_eevee_game_gi_radiosity(EEVEEGameGISubPanel, Panel):
    bl_label = "Radiosity"
    gi_method = 'RADIOSITY'

    def draw_settings(self, context, layout, props):
        col = layout.column(align=True)
        col.prop(props, "game_gi_patch_size")
        col.prop(props, "game_gi_probe_spacing")
        col = layout.column(align=True)
        col.prop(props, "game_gi_update_rate")
        col.prop(props, "game_gi_probe_refresh")
        col = layout.column()
        row = col.row(align=True)
        row.operator("scene.eevee_game_gi_bake", text="Bake Radiosity", icon='RENDER_STILL')
        row.operator("scene.eevee_game_gi_free", text="", icon='TRASH')
        info = context.scene.get("_eevee_game_gi_radiosity_info")
        col.label(text=info if info else "Not baked")


class RENDER_PT_eevee_game_gi_ssgi(EEVEEGameGISubPanel, Panel):
    # The screen space bounce reads only its rays and steps.
    bl_label = "SSGI"

    def draw_settings(self, context, layout, props):
        col = layout.column(align=True)
        col.prop(props, "fast_gi_ray_count", text="Rays")
        col.prop(props, "fast_gi_step_count", text="Steps")


class RENDER_PT_eevee_game_ao(EEVEEGameRenderPanel, Panel):
    # Screen space ambient occlusion, ground truth ambient occlusion (GTAO).
    bl_label = "Ambient Occlusion (GTAO)"
    bl_options = {'DEFAULT_CLOSED'}

    def draw_header(self, context):
        self.layout.prop(context.scene.eevee, "use_game_ao", text="")

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        props = context.scene.eevee

        layout.active = props.use_game_ao
        layout.prop(props, "game_ao_radius")


class RENDER_PT_eevee_game_ao_nodes(EEVEEGameRenderPanel, Panel):
    # The horizon scan of the Ambient Occlusion and Raycast shader nodes (EEVEE's values): read
    # by the materials that use those nodes, not by the screen space AO or GI.
    bl_label = "Material Nodes (AO / Raycast)"
    bl_parent_id = "RENDER_PT_eevee_game_ao"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        props = context.scene.eevee

        view_layer = context.view_layer
        col = layout.column(align=True)
        if view_layer is not None:
            col.prop(view_layer.eevee, "ambient_occlusion_distance", text="AO Distance")
        col.prop(props, "fast_gi_distance", text="Ray Distance")
        col = layout.column(align=True)
        col.prop(props, "fast_gi_quality", text="Precision")
        col.prop(props, "fast_gi_thickness_near", text="Thickness Near")
        col.prop(props, "fast_gi_thickness_far", text="Far")
        col.prop(props, "fast_gi_bias", text="Bias")


class RENDER_PT_eevee_game_reflections(EEVEEGameRenderPanel, Panel):
    # Specular indirect light: the sphere probes and the world, with or without the screen space
    # reflections on top. Off, none at all (refraction included).
    bl_label = "Reflections"
    bl_options = {'DEFAULT_CLOSED'}

    def draw_header(self, context):
        self.layout.prop(context.scene.eevee, "use_game_reflections", text="")

    def draw(self, context):
        pass


class RENDER_PT_eevee_game_reflections_ssr(EEVEEGameRenderPanel, Panel):
    # Screen space reflections, on top of the probes and the world.
    bl_label = "SSR"
    bl_parent_id = "RENDER_PT_eevee_game_reflections"

    def draw_header(self, context):
        props = context.scene.eevee
        self.layout.active = props.use_game_reflections
        self.layout.prop(props, "use_raytracing", text="")

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        props = context.scene.eevee
        options = props.ray_tracing_options

        layout.active = props.use_game_reflections and props.use_raytracing
        col = layout.column()
        col.prop(options, "trace_max_roughness", text="Max Roughness")
        col.prop(options, "screen_trace_quality", text="Precision")
        col.prop(options, "screen_trace_thickness", text="Thickness")


class RENDER_PT_eevee_game_volumes(EEVEEGameRenderPanel, Panel):
    bl_label = "Volumes"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.prop(context.scene.eevee, "volumetric_ray_depth", text="Max Depth")


class RENDER_PT_eevee_game_depth_of_field(EEVEEGameRenderPanel, Panel):
    # The camera turns it on and sets the focus (Camera properties, Depth of Field panel).
    bl_label = "Depth of Field"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.prop(context.scene.eevee, "bokeh_max_size", text="Max Size")


class RENDER_PT_eevee_game_bloom(EEVEEGameRenderPanel, Panel):
    bl_label = "Bloom"
    bl_options = {'DEFAULT_CLOSED'}

    def draw_header(self, context):
        self.layout.prop(context.scene.eevee, "use_bloom", text="")

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        props = context.scene.eevee

        layout.active = props.use_bloom
        col = layout.column()
        col.prop(props, "bloom_threshold")
        col.prop(props, "bloom_knee")
        col.prop(props, "bloom_radius")
        col.prop(props, "bloom_color")
        col.prop(props, "bloom_intensity")
        col.prop(props, "bloom_clamp")


class RENDER_PT_eevee_game_shadows(EEVEEGameRenderPanel, Panel):
    bl_label = "Shadows"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        props = context.scene.eevee

        # The filter of each shadow (Hard, Sampled, Variance, Raytraced) is a setting of the light
        # (the world sun's in the World properties); here what the lights share.
        col = layout.column()
        col.prop(props, "use_game_contact_shadows")
        sub = col.column(align=True)
        sub.active = props.use_game_contact_shadows
        sub.prop(props, "game_shadow_contact_distance")
        sub.prop(props, "game_shadow_contact_thickness")

        col = layout.column()
        col.prop(props, "game_shadow_filter_size", text="Filter Size (PCF)")
        col.prop(props, "game_shadow_variance_size", text="Variance Map Size (EVSM)")


class RENDER_PT_eevee_game_performance(EEVEEGameRenderPanel, Panel):
    bl_label = "Performance"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        props = context.scene.eevee

        col = layout.column()
        col.prop(props, "light_threshold")


class RENDER_PT_eevee_game_performance_batching(EEVEEGameRenderPanel, Panel):
    bl_label = "Static Batching"
    bl_parent_id = "RENDER_PT_eevee_game_performance"

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        props = context.scene.eevee

        col = layout.column()
        col.prop(props, "game_batch_cell_mode")
        if props.game_batch_cell_mode == 'MANUAL':
            col.prop(props, "game_batch_cell_size")

        row = layout.row(align=True)
        row.operator("render.eevee_game_batch_mark_static", text="Mark Static").mark = True
        row.operator("render.eevee_game_batch_mark_static", text="Clear").mark = False


def batch_skip_reason(ob, lod_sources):
    """Why the object cannot be marked for static batching, or None when it can."""
    if ob.type != 'MESH':
        return "not a mesh"
    if ob.hide_render:
        return "hidden in renders"
    if ob.instance_type != 'NONE' or ob.instance_collection is not None:
        return "instances"
    if len(ob.lod_levels) > 1:
        return "levels of detail"
    if ob in lod_sources:
        return "used as a level of detail"
    if ob.game.physics_type not in {'STATIC', 'NO_COLLISION'}:
        return "dynamic physics"
    if ob.rigid_body is not None:
        return "rigid body"
    if ob.parent is not None:
        return "has a parent"
    if ob.animation_data is not None and (ob.animation_data.action or ob.animation_data.drivers):
        return "animated"
    game = ob.game
    if game.sensors or game.controllers or game.actuators or game.components:
        return "has game logic"
    return None


class RENDER_OT_eevee_game_batch_mark_static(Operator):
    """Mark the static meshes of the scene for static batching, or clear the mark of all"""
    bl_idname = "render.eevee_game_batch_mark_static"
    bl_label = "Mark Static Objects for Batching"
    bl_options = {'REGISTER', 'UNDO'}

    mark: BoolProperty(
        name="Mark",
        description="Mark the static meshes, otherwise clear the mark of every object",
        default=True,
    )

    @classmethod
    def poll(cls, context):
        return context.scene is not None

    def execute(self, context):
        changed = 0
        skipped = {}
        lod_sources = {
            level.object for ob in context.blend_data.objects if len(ob.lod_levels) > 1 for level in ob.lod_levels
        }
        for ob in context.scene.objects:
            if ob.type != 'MESH':
                continue
            if not self.mark:
                if ob.game.use_static_batch:
                    ob.game.use_static_batch = False
                    changed += 1
                continue
            reason = batch_skip_reason(ob, lod_sources)
            if reason is not None:
                skipped[reason] = skipped.get(reason, 0) + 1
                continue
            if not ob.game.use_static_batch:
                ob.game.use_static_batch = True
                changed += 1
        if self.mark:
            detail = ", ".join(f"{n} {reason}" for reason, n in sorted(skipped.items()))
            self.report({'INFO'}, f"{changed} objects marked" + (f" (left out: {detail})" if detail else ""))
        else:
            self.report({'INFO'}, f"{changed} objects cleared")
        return {'FINISHED'}


# -----------------------------------------------------------------------------
# World properties: the sun taken out of the world, and the mist of the mist pass


class EEVEEGameWorldPanel(EEVEEGameButtonsPanel):
    bl_context = "world"

    @classmethod
    def poll(cls, context):
        return context.world is not None and super().poll(context)


class WORLD_PT_eevee_game_sun(EEVEEGameWorldPanel, Panel):
    bl_label = "Sun"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        world = context.world

        col = layout.column()
        col.prop(world, "sun_threshold", text="Threshold")
        col.prop(world, "sun_angle", text="Angle")
        col.prop(world, "use_sun_shadow", text="Shadow")
        sub = col.column()
        sub.active = world.use_sun_shadow
        sub.prop(world, "game_sun_shadow_filter", text="Filter")
        sub = sub.column()
        sub.active = world.use_sun_shadow and world.game_sun_shadow_filter != 'HARD'
        sub.prop(world, "game_sun_shadow_quality", text="Quality")
        sub.prop(world, "game_sun_shadow_softness", text="Softness")


class WORLD_PT_eevee_game_mist(EEVEEGameWorldPanel, Panel):
    bl_label = "Mist Pass"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        mist = context.world.mist_settings

        col = layout.column()
        col.prop(mist, "start")
        col.prop(mist, "depth")
        col.prop(mist, "falloff")


# -----------------------------------------------------------------------------
# Object properties. The camera and shadow visibility are in the Visibility panel.


class OBJECT_PT_eevee_game_batching(EEVEEGameButtonsPanel, Panel):
    bl_context = "object"
    bl_label = "Batching"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        return ob is not None and ob.type == 'MESH' and super().poll(context)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        layout.prop(context.object.game, "use_static_batch")


# -----------------------------------------------------------------------------
# Light properties


class DATA_PT_eevee_game_light(EEVEEGameButtonsPanel, Panel):
    bl_context = "data"
    bl_label = "Light"

    @classmethod
    def poll(cls, context):
        return context.light is not None and super().poll(context)

    def draw(self, context):
        layout = self.layout
        light = context.light

        layout.row().prop(light, "type", expand=True)
        layout.use_property_split = True
        layout.use_property_decorate = False

        col = layout.column()
        col.prop(light, "color")
        row = col.row(align=True, heading="Temperature")
        row.prop(light, "use_temperature", text="")
        sub = row.row(align=True)
        sub.active = light.use_temperature
        sub.prop(light, "temperature", text="")
        col.prop(light, "energy")
        col.prop(light, "exposure")

        col = layout.column()
        if light.type == 'SUN':
            col.prop(light, "angle")
        elif light.type == 'AREA':
            col.prop(light, "shape")
            sub = col.column(align=True)
            if light.shape in {'SQUARE', 'DISK'}:
                sub.prop(light, "size")
            else:
                sub.prop(light, "size", text="Size X")
                sub.prop(light, "size_y", text="Y")
        else:
            col.prop(light, "shadow_soft_size", text="Radius")
            if light.type == 'SPOT':
                col.prop(light, "spot_size", text="Spot Size")
                col.prop(light, "spot_blend", text="Blend")
                col.prop(light, "show_cone")


class DATA_PT_eevee_game_light_influence(EEVEEGameButtonsPanel, Panel):
    bl_context = "data"
    bl_parent_id = "DATA_PT_eevee_game_light"
    bl_label = "Influence"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return context.light is not None and super().poll(context)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        light = context.light

        col = layout.column(align=True)
        col.prop(light, "diffuse_factor", text="Diffuse")
        col.prop(light, "specular_factor", text="Specular")
        col.prop(light, "volume_factor", text="Volume")

        if light.type != 'SUN':
            row = layout.row(heading="Custom Distance")
            row.prop(light, "use_custom_distance", text="")
            sub = row.row()
            sub.active = light.use_custom_distance
            sub.prop(light, "cutoff_distance", text="")


class DATA_PT_eevee_game_light_shadow(EEVEEGameButtonsPanel, Panel):
    bl_context = "data"
    bl_parent_id = "DATA_PT_eevee_game_light"
    bl_label = "Shadow"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return context.light is not None and super().poll(context)

    def draw_header(self, context):
        self.layout.prop(context.light, "use_shadow", text="")

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        light = context.light

        layout.active = light.use_shadow
        col = layout.column()
        col.prop(light, "game_shadow_filter")
        sub = col.column()
        sub.active = light.game_shadow_filter != 'HARD'
        sub.prop(light, "game_shadow_quality")
        sub.prop(light, "game_shadow_softness")

        col = layout.column()
        if light.type == 'SUN':
            col.prop(light, "shadow_cascade_max_distance", text="Max Distance")
            col.prop(light, "shadow_cascade_exponent", text="Distribution")
        else:
            col.prop(light, "shadow_buffer_clip_start", text="Clip Start")
            col.prop(light, "shadow_buffer_bias", text="Bias")


# -----------------------------------------------------------------------------
# Camera properties


class DATA_PT_eevee_game_camera_dof(EEVEEGameButtonsPanel, Panel):
    bl_context = "data"
    bl_label = "Depth of Field"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return context.camera is not None and super().poll(context)

    def draw_header(self, context):
        self.layout.prop(context.camera.dof, "use_dof", text="")

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        cam = context.camera
        dof = cam.dof

        # Perspective cameras only.
        layout.active = dof.use_dof and cam.type == 'PERSP'
        col = layout.column()
        col.prop(dof, "focus_object", text="Focus on Object")
        if dof.focus_object and dof.focus_object.type == 'ARMATURE':
            col.prop_search(dof, "focus_subtarget", dof.focus_object.data, "bones", text="Focus on Bone")
        sub = col.column()
        sub.active = (dof.focus_object is None)
        sub.prop(dof, "focus_distance", text="Distance")
        col.prop(dof, "aperture_fstop")


# -----------------------------------------------------------------------------
# Material properties


class MATERIAL_PT_eevee_game_settings(EEVEEGameButtonsPanel, Panel):
    bl_context = "material"
    bl_label = "Settings"

    @classmethod
    def poll(cls, context):
        return context.material is not None and super().poll(context)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        mat = context.material

        layout.prop(mat, "surface_render_method", text="Render Method")

        col = layout.column(heading="Backface Culling")
        col.prop(mat, "use_backface_culling", text="Camera")
        col.prop(mat, "use_backface_culling_shadow", text="Shadow")

        col = layout.column(heading="Transparency")
        col.prop(mat, "use_transparency_overlap", text="Overlap")
        col.prop(mat, "use_transparent_shadow", text="Transparent Shadows")

        col = layout.column()
        col.prop(mat, "volume_intersection_method", text="Volume Intersection")
        col.prop(mat, "max_vertex_displacement", text="Max Displacement")


classes = (
    RENDER_PT_eevee_game_antialiasing,
    RENDER_PT_eevee_game_gi,
    RENDER_PT_eevee_game_gi_ddgi,
    RENDER_PT_eevee_game_gi_radiosity,
    RENDER_PT_eevee_game_gi_ssgi,
    RENDER_PT_eevee_game_ao,
    RENDER_PT_eevee_game_ao_nodes,
    RENDER_PT_eevee_game_reflections,
    RENDER_PT_eevee_game_reflections_ssr,
    RENDER_PT_eevee_game_volumes,
    RENDER_PT_eevee_game_depth_of_field,
    RENDER_PT_eevee_game_bloom,
    RENDER_PT_eevee_game_shadows,
    RENDER_PT_eevee_game_performance,
    RENDER_PT_eevee_game_performance_batching,
    RENDER_OT_eevee_game_batch_mark_static,
    WORLD_PT_eevee_game_sun,
    WORLD_PT_eevee_game_mist,
    OBJECT_PT_eevee_game_batching,
    DATA_PT_eevee_game_light,
    DATA_PT_eevee_game_light_influence,
    DATA_PT_eevee_game_light_shadow,
    DATA_PT_eevee_game_camera_dof,
    MATERIAL_PT_eevee_game_settings,
)


if __name__ == "__main__":  # only for live edit.
    from bpy.utils import register_class
    for cls in classes:
        register_class(cls)
