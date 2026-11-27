# SPDX-FileCopyrightText: 2026 UPBGE Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

# Settings of the EEVEE-Game renderer, which draws the game engine. The scene's render engine
# stays EEVEE, so these panels show next to the EEVEE ones. They hold only the settings that
# EEVEE-Game reads, grouped by what they change. Most are the EEVEE properties themselves, shown
# here a second time: changing one here changes it in the EEVEE panels too.

from bpy.types import Panel


class EEVEEGameButtonsPanel:
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    COMPAT_ENGINES = {'BLENDER_EEVEE'}

    @classmethod
    def poll(cls, context):
        return (context.engine in cls.COMPAT_ENGINES)


class EEVEEGameRenderPanel(EEVEEGameButtonsPanel):
    bl_context = "render"
    bl_parent_id = "RENDER_PT_eevee_game"


# -----------------------------------------------------------------------------
# Render properties: scene and world settings


class RENDER_PT_eevee_game(EEVEEGameButtonsPanel, Panel):
    bl_label = "EEVEE-Game"
    bl_context = "render"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        props = context.scene.eevee

        col = layout.column()
        col.prop(props, "game_renderer", text="Renderer")
        col.prop(props, "game_batch_cell_size")
        col.prop(props, "light_threshold")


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
    # Screen space GI and ambient occlusion, always on. Their quality comes from EEVEE's
    # Fast GI settings.
    bl_label = "Global Illumination"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        props = context.scene.eevee

        col = layout.column(align=True)
        col.prop(props, "fast_gi_ray_count", text="Rays")
        col.prop(props, "fast_gi_step_count", text="Steps")
        col.prop(props, "fast_gi_quality", text="Precision")

        col = layout.column(align=True)
        col.prop(props, "fast_gi_distance", text="Distance")
        col.prop(props, "fast_gi_thickness_near", text="Thickness Near")
        col.prop(props, "fast_gi_thickness_far", text="Far")
        col.prop(props, "fast_gi_bias", text="Bias")

        view_layer = context.view_layer
        if view_layer is not None:
            layout.prop(view_layer.eevee, "ambient_occlusion_distance", text="Occlusion Distance")


class RENDER_PT_eevee_game_reflections(EEVEEGameRenderPanel, Panel):
    # Screen space reflections.
    bl_label = "Reflections"
    bl_options = {'DEFAULT_CLOSED'}

    def draw_header(self, context):
        self.layout.prop(context.scene.eevee, "use_raytracing", text="")

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        props = context.scene.eevee
        options = props.ray_tracing_options

        layout.active = props.use_raytracing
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
    # The camera turns it on and sets the focus (Camera properties, EEVEE-Game panel).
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


class RENDER_PT_eevee_game_world(EEVEEGameRenderPanel, Panel):
    # The scene world: the sun taken out of it, and the mist of the mist pass.
    bl_label = "World"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        world = context.scene.world
        if world is None:
            layout.label(text="The scene has no world")
            return

        layout.label(text="Sun")
        col = layout.column()
        col.prop(world, "sun_threshold", text="Threshold")
        col.prop(world, "sun_angle", text="Angle")
        col.prop(world, "use_sun_shadow", text="Shadow")

        layout.label(text="Mist Pass")
        mist = world.mist_settings
        col = layout.column()
        col.prop(mist, "start")
        col.prop(mist, "depth")
        col.prop(mist, "falloff")


# -----------------------------------------------------------------------------
# Object properties


class OBJECT_PT_eevee_game(EEVEEGameButtonsPanel, Panel):
    bl_context = "object"
    bl_label = "EEVEE-Game"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return context.object is not None and super().poll(context)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        ob = context.object

        col = layout.column(heading="Visibility")
        col.prop(ob, "visible_camera", text="Camera")
        col.prop(ob, "visible_shadow", text="Shadow")

        if ob.type == 'MESH':
            layout.prop(ob.game, "use_static_batch")


# -----------------------------------------------------------------------------
# Light properties


class DATA_PT_eevee_game_light(EEVEEGameButtonsPanel, Panel):
    bl_context = "data"
    bl_label = "EEVEE-Game"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        return context.light is not None and super().poll(context)

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        light = context.light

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


class DATA_PT_eevee_game_light_influence(EEVEEGameButtonsPanel, Panel):
    bl_context = "data"
    bl_parent_id = "DATA_PT_eevee_game_light"
    bl_label = "Influence"
    bl_options = {'DEFAULT_CLOSED'}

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

    def draw_header(self, context):
        self.layout.prop(context.light, "use_shadow", text="")

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        light = context.light

        layout.active = light.use_shadow
        col = layout.column()
        if light.type == 'SUN':
            col.prop(light, "shadow_cascade_max_distance", text="Max Distance")
            col.prop(light, "shadow_cascade_exponent", text="Distribution")
        else:
            col.prop(light, "shadow_buffer_clip_start", text="Clip Start")
            col.prop(light, "shadow_buffer_bias", text="Bias")


# -----------------------------------------------------------------------------
# Camera properties


class DATA_PT_eevee_game_camera(EEVEEGameButtonsPanel, Panel):
    bl_context = "data"
    bl_label = "EEVEE-Game Depth of Field"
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


class MATERIAL_PT_eevee_game(EEVEEGameButtonsPanel, Panel):
    bl_context = "material"
    bl_label = "EEVEE-Game"
    bl_options = {'DEFAULT_CLOSED'}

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
    RENDER_PT_eevee_game,
    RENDER_PT_eevee_game_antialiasing,
    RENDER_PT_eevee_game_gi,
    RENDER_PT_eevee_game_reflections,
    RENDER_PT_eevee_game_volumes,
    RENDER_PT_eevee_game_depth_of_field,
    RENDER_PT_eevee_game_bloom,
    RENDER_PT_eevee_game_world,
    OBJECT_PT_eevee_game,
    DATA_PT_eevee_game_light,
    DATA_PT_eevee_game_light_influence,
    DATA_PT_eevee_game_light_shadow,
    DATA_PT_eevee_game_camera,
    MATERIAL_PT_eevee_game,
)


if __name__ == "__main__":  # only for live edit.
    from bpy.utils import register_class
    for cls in classes:
        register_class(cls)
