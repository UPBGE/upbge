# ##### BEGIN GPL LICENSE BLOCK #####
#
#  This program is free software; you can redistribute it and/or
#  modify it under the terms of the GNU General Public License
#  as published by the Free Software Foundation; either version 2
#  of the License, or (at your option) any later version.
#
#  This program is distributed in the hope that it will be useful,
#  but WITHOUT ANY WARRANTY; without even the implied warranty of
#  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
#  GNU General Public License for more details.
#
#  You should have received a copy of the GNU General Public License
#  along with this program; if not, write to the Free Software Foundation,
#  Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.
#
# ##### END GPL LICENSE BLOCK #####

# <pep8 compliant>
import bpy
from bpy.types import Panel, Menu

import re


PascalCasePattern = r"((?<=[a-z])[A-Z]|(?<!\A)[A-Z](?=[a-z]))"

ReplacementPattern = r" \1"

def split_pascal_case(text):
    return re.sub(PascalCasePattern, ReplacementPattern, text)


class GameButtonsPanel:
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "game"
    bl_order = 1000


class GAME_PT_game_object(GameButtonsPanel, Panel):
    bl_label = "Game Object"

    @classmethod
    def poll(cls, context):
        ob = context.active_object
        return ob and ob.game

    def draw(self, context):
        layout = self.layout

        ob = context.active_object
        game = ob.game

        row = layout.row()

        if game.custom_object and game.custom_object.name:
            obj = game.custom_object

            box = layout.box()
            row = box.row()

            row.prop(obj, "show_expanded", text="", emboss=False)
            row.label(text=split_pascal_case(obj.name))

            row.operator("logic.custom_object_reload", text="", icon="RECOVER_LAST")
            row.operator("logic.custom_object_remove", text="", icon="X")

            if obj.show_expanded and len(obj.properties) > 0:
                box = box.box()
                for prop in obj.properties:
                    row = box.row()
                    row.label(text=split_pascal_case(prop.name))
                    col = row.column()
                    col.prop(prop, "value", text="")
        else:
            row.operator("logic.custom_object_register", icon="PLUS", text="Select")
            row.operator("logic.custom_object_create", icon="PLUS", text="Create")


class GAME_PT_game_components(GameButtonsPanel, Panel):
    bl_label = "Game Components"

    @classmethod
    def poll(cls, context):
        ob = context.active_object
        return ob and ob.game

    def draw(self, context):
        layout = self.layout

        ob = context.active_object
        game = ob.game

        row = layout.row()

        row.operator("logic.python_component_register", icon="PLUS", text="Add")
        row.operator("logic.python_component_create", icon="PLUS", text="Create")

        for i, c in enumerate(game.components):
            box = layout.box()
            row = box.row()

            row.prop(c, "show_expanded", text="", emboss=False)
            row.label(text=split_pascal_case(c.name))
            row.context_pointer_set("component", c)
            row.menu("GAME_MT_component_context_menu", icon="DOWNARROW_HLT", text="")

            row.operator("logic.python_component_remove", text="", icon="X").index = i

            if c.show_expanded and len(c.properties) > 0:
                box = box.box()
                for prop in c.properties:
                    row = box.row()
                    row.label(text=split_pascal_case(prop.name))
                    col = row.column()
                    col.prop(prop, "value", text="")


class GAME_MT_component_context_menu(Menu):
    bl_label = "Game Component"


    @classmethod
    def poll(cls, context):
        ob = context.active_object

        return ob and ob.game and ob.game.components

    def draw(self, context):
        layout = self.layout

        components = context.active_object.game.components
        # Use RNA identity instead of the (non-unique) name. This ensures we act on the exact instance.
        comp_ptr = context.component.as_pointer()
        index = next((i for i, comp in enumerate(components)
                    if comp.as_pointer() == comp_ptr), -1)

        layout.operator("logic.python_component_reload", icon="RECOVER_LAST").index = index
        layout.separator()
        layout.operator("logic.python_component_move_up", icon="TRIA_UP").index = index
        layout.operator("logic.python_component_move_down", icon="TRIA_DOWN").index = index


class GAME_PT_game_properties(GameButtonsPanel, Panel):
    bl_label = "Game Properties"

    @classmethod
    def poll(cls, context):
        ob = context.active_object
        return ob and ob.game

    def draw(self, context):
        layout = self.layout

        ob = context.active_object
        game = ob.game
        is_font = (ob.type == 'FONT')

        if is_font:
            prop_index = game.properties.find("Text")
            if prop_index != -1:
                layout.operator("object.game_property_remove", text="Remove Text Game Property",
                                icon='X').index = prop_index
                row = layout.row()
                sub = row.row()
                sub.enabled = 0
                prop = game.properties[prop_index]
                sub.prop(prop, "name", text="")
                row.prop(prop, "type", text="")
                # get the property from the body, not the game property
                # note, don't do this - it's too slow and body can potentially be a really long string.
                # ~ row.prop(ob.data, "body", text="")
                row.label(text="See Text Object")
            else:
                props = layout.operator("object.game_property_new", text="Add Text Game Property", icon='PLUS')
                props.name = "Text"
                props.type = 'STRING'

        props = layout.operator("object.game_property_new", text="Add Game Property", icon='PLUS')
        props.name = ""

        for i, prop in enumerate(game.properties):

            if is_font and i == prop_index:
                continue

            box = layout.box()
            row = box.row()
            row.prop(prop, "name", text="")
            row.prop(prop, "type", text="")
            row.prop(prop, "value", text="")
            row.prop(prop, "show_debug", text="", toggle=True, icon='INFO')
            sub = row.row(align=True)
            props = sub.operator("object.game_property_move", text="", icon='TRIA_UP')
            props.index = i
            props.direction = 'UP'
            props = sub.operator("object.game_property_move", text="", icon='TRIA_DOWN')
            props.index = i
            props.direction = 'DOWN'
            row.operator("object.game_property_remove", text="", icon='X', emboss=False).index = i


class PhysicsButtonsPanel:
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "physics"
    bl_order = 1000


class PHYSICS_PT_game_physics(PhysicsButtonsPanel, Panel):
    bl_label = "Game Physics"
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        ob = context.active_object
        rd = context.scene.render
        return ob and ob.game and (rd.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        layout = self.layout

        ob = context.active_object
        game = ob.game
        soft = ob.game.soft_body

        layout.prop(game, "physics_type")
        layout.separator()

        physics_type = game.physics_type

        if physics_type == 'CHARACTER':
            layout.prop(game, "use_actor")
            layout.prop(ob, "hide_render", text="Invisible")  # out of place but useful

            layout.separator()

            split = layout.split()

            col = split.column()
            col.prop(game, "step_height", slider=True)
            col.prop(game, "fall_speed")
            col.prop(game, "max_slope")
            col = split.column()
            col.prop(game, "jump_speed")
            col.prop(game, "jump_max")

        elif physics_type in {'DYNAMIC', 'RIGID_BODY'}:
            split = layout.split()

            col = split.column()
            col.prop(game, "use_actor")
            col.prop(game, "use_ghost")
            col.prop(ob, "hide_render", text="Invisible")  # out of place but useful

            col = split.column()
            col.prop(game, "use_physics_fh")
            col.prop(game, "use_rotate_from_normal")
            col.prop(game, "use_sleep")

            layout.separator()

            split = layout.split()

            col = split.column()
            col.label(text="Attributes:")
            col.prop(game, "mass")
            col.prop(game, "radius")
            col.prop(game, "form_factor", slider=True)
            col.prop(game, "elasticity", slider=True)

            col.label(text="Linear Velocity:")
            sub = col.column(align=True)
            sub.prop(game, "velocity_min", text="Minimum")
            sub.prop(game, "velocity_max", text="Maximum")

            col = split.column()
            col.label(text="Friction:")
            col.prop(game, "friction")
            col.prop(game, "rolling_friction")
            col.separator()

            sub = col.column()
            sub.prop(game, "use_anisotropic_friction")
            subsub = sub.column()
            subsub.active = game.use_anisotropic_friction
            subsub.prop(game, "friction_coefficients", text="", slider=True)

            split = layout.split()
            col = split.column()
            col.label(text="Angular velocity:")
            sub = col.column(align=True)
            sub.prop(game, "angular_velocity_min", text="Minimum")
            sub.prop(game, "angular_velocity_max", text="Maximum")

            col = split.column()
            col.label(text="Damping:")
            sub = col.column(align=True)
            sub.prop(game, "damping", text="Translation", slider=True)
            sub.prop(game, "rotation_damping", text="Rotation", slider=True)

            layout.separator()
            split = layout.split()

            col = split.column()
            col.prop(game, "use_ccd_rigid_body")
            sub = col.column()
            sub.active = game.use_ccd_rigid_body
            sub.prop(game, "ccd_motion_threshold")
            sub.prop(game, "ccd_swept_sphere_radius")

            layout.separator()
            col = layout.column()

            col.label(text="Lock Translation:")
            row = col.row()
            row.prop(game, "lock_location_x", text="X")
            row.prop(game, "lock_location_y", text="Y")
            row.prop(game, "lock_location_z", text="Z")

        if physics_type == 'RIGID_BODY':
            col = layout.column()

            col.label(text="Lock Rotation:")
            row = col.row()
            row.prop(game, "lock_rotation_x", text="X")
            row.prop(game, "lock_rotation_y", text="Y")
            row.prop(game, "lock_rotation_z", text="Z")

        elif physics_type == 'SOFT_BODY':
            col = layout.column()
            col.prop(game, "use_actor")
            #col.prop(game, "use_ghost") Seems not supported in bullet for SoftBodies
            col.prop(ob, "hide_render", text="Invisible")

            layout.separator()

            split = layout.split()

            col = split.column()
            col.label(text="General Attributes:")
            col.prop(game, "mass")
            # disabled in the code
            # col.prop(soft, "weld_threshold")
            col.prop(soft, "linear_stiffness", slider=True)
            col.prop(soft, "dynamic_friction", slider=True)
            col.prop(soft, "kdp", text="Damping", slider=True)
            col.prop(soft, "collision_margin", slider=True)
            col.prop(soft, "kvcf", text="Velocity Correction", slider=True)
            col.prop(soft, "use_bending_constraints", text="Bending Constraints")

            sub = col.column()
            sub.active = soft.use_bending_constraints
            sub.prop(soft, "bending_distance")

            col.prop(soft, "use_shape_match")

            sub = col.column()
            sub.active = soft.use_shape_match
            sub.prop(soft, "shape_threshold", slider=True)

            col.label(text="Solver Iterations:")
            col.prop(soft, "position_solver_iterations", text="Position Solver")
            col.prop(soft, "velocity_solver_iterations", text="Velocity Solver")
            col.prop(soft, "cluster_solver_iterations", text="Cluster Solver")
            col.prop(soft, "drift_solver_iterations", text="Drift Solver")

            col = split.column()
            col.label(text="Hardness:")
            col.prop(soft, "kchr", text="Rigid Contacts", slider=True)
            col.prop(soft, "kkhr", text="Kinetic Contacts", slider=True)
            col.prop(soft, "kshr", text="Soft Contacts", slider=True)
            col.prop(soft, "kahr", text="Anchors", slider=True)

            col.label(text="Cluster Collision:")
            col.prop(soft, "use_cluster_rigid_to_softbody")
            col.prop(soft, "use_cluster_soft_to_softbody")
            sub = col.column()
            sub.active = (soft.use_cluster_rigid_to_softbody or soft.use_cluster_soft_to_softbody)
            sub.prop(soft, "cluster_iterations", text="Iterations")
            sub.prop(soft, "ksrhr_cl", text="Rigid Hardness", slider=True)
            sub.prop(soft, "kskhr_cl", text="Kinetic Hardness", slider=True)
            sub.prop(soft, "ksshr_cl", text="Soft Hardness", slider=True)
            sub.prop(soft, "ksr_split_cl", text="Rigid Impulse Split", slider=True)
            sub.prop(soft, "ksk_split_cl", text="Kinetic Impulse Split", slider=True)
            sub.prop(soft, "kss_split_cl", text="Soft Impulse Split", slider=True)

            split = layout.split()

            col = split.column()
            col.label(text="Volume:")
            col.prop(soft, "kpr", text="Pressure Coefficient")
            col.prop(soft, "kvc", text="Volume Conservation")

            col = split.column()
            col.label(text="Aerodynamics:")
            col.prop(soft, "kdg", text="Drag Coefficient")
            col.prop(soft, "klf", text="Lift Coefficient")

        elif physics_type == 'STATIC':
            col = layout.column()
            col.prop(game, "use_actor")
            col.prop(game, "use_ghost")
            col.prop(ob, "hide_render", text="Invisible")

            layout.separator()

            split = layout.split()

            col = split.column()
            col.label(text="Attributes:")
            col.prop(game, "radius")
            col.prop(game, "elasticity", slider=True)
            col.label(text="Friction:")
            col.prop(game, "friction")
            col.prop(game, "rolling_friction")

            col = split.column()
            sub = col.column()
            sub.prop(game, "use_anisotropic_friction")
            subsub = sub.column()
            subsub.active = game.use_anisotropic_friction
            subsub.prop(game, "friction_coefficients", text="", slider=True)

        elif physics_type == 'SENSOR':
            col = layout.column()
            col.prop(game, "use_actor", text="Detect Actors")
            col.prop(ob, "hide_render", text="Invisible")

        elif physics_type in {'INVISIBLE', 'NO_COLLISION', 'OCCLUDER'}:
            layout.prop(ob, "hide_render", text="Invisible")

        if physics_type in {"STATIC", "DYNAMIC", "RIGID_BODY"}:
            row = layout.row()
            row.label(text="Force Field:")

            row = layout.row()
            row.prop(game, "fh_force")
            row.prop(game, "fh_damping", slider=True)

            row = layout.row()
            row.prop(game, "fh_distance")
            row.prop(game, "use_fh_normal")

# ---------------------------------------------------------------------------
# Navigation mesh object (Physics type Navigation Mesh)

class NavmeshButtonsPanel(PhysicsButtonsPanel):
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        return (context.scene.render.engine in cls.COMPAT_ENGINES and ob is not None and
                ob.type == 'MESH' and ob.game.physics_type == 'NAVMESH')


def _navmesh_flag_legend(layout, scene):
    """The named flags of the scene: 'Walk 1, Swim 2, ...'."""
    if not hasattr(scene, "navmesh_flag_names"):
        return
    from bl_operators.navmesh import navmesh_flag_names
    names = ["{:s} {:d}".format(n, 1 << i) for i, n in enumerate(navmesh_flag_names(scene)) if n]
    if names:
        layout.label(text="Flags: " + ", ".join(names), icon='INFO')


def _navmesh_area_name(scene, area):
    if hasattr(scene, "navmesh_area_names"):
        from bl_operators.navmesh import navmesh_area_names
        names = navmesh_area_names(scene)
        if area < len(names) and names[area]:
            return "{:d} {:s}".format(area, names[area])
    return "Area {:d}".format(area)


def draw_flag_toggles(layout, scene, value, setup):
    from bl_operators.navmesh import draw_flag_toggles as draw
    draw(layout, scene, value, setup)


class PHYSICS_PT_navmesh(NavmeshButtonsPanel, Panel):
    bl_label = "Navigation Mesh"

    def draw(self, context):
        layout = self.layout
        ob = context.object
        layout.use_property_split = False

        col = layout.column(align=True)
        if len(ob.data.polygons):
            col.label(text="{:d} faces, built into the navigation mesh at game start".format(len(ob.data.polygons)))
        if "recast_navmesh_data" in ob:
            row = col.row(align=True)
            row.label(text="Stored tiled data: {:d} KB".format(len(ob["recast_navmesh_data"]) // 1024), icon='FILE_CACHE')
            row.operator("mesh.navmesh_data_to_mesh", text="", icon='MESH_DATA')
            row.operator("object.navmesh_data_clear", text="", icon='X')
            if "recast_bake_stats" in ob:
                col.label(text=ob["recast_bake_stats"], icon='INFO')
        if "recast_agent_radius" in ob:
            col.label(text="Baked for agents of radius {:.2f}".format(ob["recast_agent_radius"]))

        if hasattr(context.scene, "navmesh_overlay"):
            layout.prop(context.scene, "navmesh_overlay", text="Overlay")
        row = layout.row(align=True)
        row.operator("mesh.navmesh_reset")
        row.operator("mesh.navmesh_clear")


class PHYSICS_PT_navmesh_polygons(NavmeshButtonsPanel, Panel):
    bl_label = "Polygon Flags & Areas"
    bl_parent_id = "PHYSICS_PT_navmesh"

    def draw(self, context):
        layout = self.layout
        layout.label(text="Edit mode: the selected faces")
        row = layout.row(align=True)
        if hasattr(bpy.types, "MESH_OT_navmesh_face_flags"):
            row.operator("mesh.navmesh_face_flags", text="Set Flags & Area")
        else:
            row.operator("mesh.navmesh_face_set", text="Set Flags / Area")
        row.operator("mesh.navmesh_face_copy", text="Copy")
        row.operator("mesh.navmesh_face_add", text="New Polygon")


class PHYSICS_PT_navmesh_links(NavmeshButtonsPanel, Panel):
    bl_label = "Off-Mesh Links"
    bl_parent_id = "PHYSICS_PT_navmesh"
    bl_options = {'DEFAULT_CLOSED'}

    MAX_SHOWN = 12

    def draw(self, context):
        layout = self.layout
        ob = context.object
        mesh = ob.data
        layout.operator("mesh.navmesh_link_add", text="Add Link (2 selected vertices)")
        if ob.mode != 'OBJECT':
            layout.label(text="The links are listed in object mode")
            return
        used = {ek for p in mesh.polygons for ek in p.edge_keys}
        wires = [e for e in mesh.edges if e.key not in used]
        if not wires:
            layout.label(text="No links: wire edges between two navmesh points")
            return
        attrs = {name: mesh.attributes.get(name) for name in (
            ".recast_link_oneway", ".recast_link_radius", ".recast_link_flags", ".recast_link_area",
            ".recast_link_arc", ".recast_link_speed")}
        for i, e in enumerate(wires[:self.MAX_SHOWN]):
            box = layout.box()
            box.label(text="Link {:d} (edge {:d})".format(i, e.index), icon='CON_TRACKTO')
            grid = box.grid_flow(columns=3, align=True)
            for name, label in ((".recast_link_oneway", "One Way"), (".recast_link_radius", "Radius"),
                                (".recast_link_area", "Area"), (".recast_link_arc", "Arc"),
                                (".recast_link_speed", "Speed")):
                attr = attrs[name]
                if attr is not None:
                    grid.prop(attr.data[e.index], "value", text=label)
            flags = attrs[".recast_link_flags"]
            value = flags.data[e.index].value if flags is not None else 1

            def setup(op, index=e.index):
                op.target = 'LINK'
                op.index = index
            draw_flag_toggles(box, context.scene, value, setup)
        if len(wires) > self.MAX_SHOWN:
            layout.label(text="{:d} more links".format(len(wires) - self.MAX_SHOWN))


class PHYSICS_PT_navmesh_filter(NavmeshButtonsPanel, Panel):
    bl_label = "Query Filter"
    bl_parent_id = "PHYSICS_PT_navmesh"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        ob = context.object
        layout.label(text="Default filter of the agents: cost of each area")
        if "recast_area_costs" in ob:
            from bl_operators.navmesh import navmesh_used_areas
            col = layout.column(align=True)
            for area in navmesh_used_areas(ob.data):
                row = col.row(align=True)
                row.label(text=_navmesh_area_name(context.scene, area))
                row.prop(ob, '["recast_area_costs"]', index=area, text="Cost")
            layout.operator("object.navmesh_area_costs_remove")
        else:
            layout.operator("object.navmesh_area_costs_add")
        for key, label, default in (("recast_include_flags", "Include", 0xffff),
                                    ("recast_exclude_flags", "Exclude", 0)):
            layout.label(text=label + " flags:")

            def setup(op, key=key, default=default):
                op.target = 'PROP'
                op.prop = key
                op.default = default
            draw_flag_toggles(layout, context.scene, int(ob.get(key, default)), setup)


class PHYSICS_PT_navmesh_group(NavmeshButtonsPanel, Panel):
    bl_label = "Agent Size Group"
    bl_parent_id = "PHYSICS_PT_navmesh"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        ob = context.object
        layout.label(text="One navmesh per agent size: agents pick theirs by radius")
        if "recast_navmesh_group" in ob:
            layout.prop(ob, '["recast_navmesh_group"]', text="Group")
        else:
            layout.operator("object.navmesh_group_set")


class PHYSICS_PT_navmesh_validate(NavmeshButtonsPanel, Panel):
    bl_label = "Validate & Repair"
    bl_parent_id = "PHYSICS_PT_navmesh"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        ob = context.object
        row = layout.row(align=True)
        row.operator("object.navmesh_validate")
        row.operator("object.navmesh_validate", text="Select Problems").select = True
        layout.operator("object.navmesh_prune", text="Prune Unreachable (from the 3D cursor)")
        if "recast_validation" in ob:
            box = layout.box()
            for line in ob["recast_validation"].split("\n")[:12]:
                box.label(text=line)


class PHYSICS_PT_navmesh_object(PhysicsButtonsPanel, Panel):
    """Navigation settings of the other mesh objects: obstacle, area volume."""
    bl_label = "Navigation"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        return (context.scene.render.engine in cls.COMPAT_ENGINES and ob is not None and
                ob.type == 'MESH' and ob.game.physics_type != 'NAVMESH')

    def draw(self, context):
        layout = self.layout
        ob = context.object
        if hasattr(ob, "navmesh_obstacle"):
            layout.prop(ob, "navmesh_obstacle", text="Navmesh Obstacle")
        box = layout.box()
        if "recast_area_volume" in ob:
            row = box.row()
            row.label(text="Area Volume (bake)")
            row.prop(ob, '["recast_area_volume"]', text="Area")
            if ob["recast_area_volume"] >= 0:
                box.label(text=_navmesh_area_name(context.scene, ob["recast_area_volume"]) +
                          " inside its convex hull, -1 cuts")
            box.operator("object.navmesh_volume_clear")
        else:
            box.operator("object.navmesh_volume_set")


class PHYSICS_PT_game_collision_bounds(PhysicsButtonsPanel, Panel):
    bl_label = "Collision Bounds"
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        game = context.object.game
        return (context.scene.render.engine in cls.COMPAT_ENGINES) \
                and (game.physics_type in {'SENSOR', 'STATIC', 'DYNAMIC', 'RIGID_BODY', 'CHARACTER', 'SOFT_BODY'})

    def draw_header(self, context):
        game = context.active_object.game

        self.layout.prop(game, "use_collision_bounds", text="")

    def draw(self, context):
        layout = self.layout

        game = context.active_object.game
        split = layout.split()
        split.active = game.use_collision_bounds

        col = split.column()
        col.prop(game, "collision_bounds_type", text="Bounds")

        row = col.row()
        row.prop(game, "collision_margin", text="Margin", slider=True)

        sub = row.row()
        sub.active = game.physics_type not in {'SOFT_BODY', 'CHARACTER'}
        sub.prop(game, "use_collision_compound", text="Compound")

        layout.separator()
        split = layout.split()
        col = split.column()
        col.prop(game, "collision_group")
        col = split.column()
        col.prop(game, "collision_mask")


class PHYSICS_PT_game_obstacles(PhysicsButtonsPanel, Panel):
    bl_label = "Avoidance Obstacle (Legacy)"
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        game = context.object.game
        return (context.scene.render.engine in cls.COMPAT_ENGINES) \
                and (game.physics_type in {'SENSOR', 'STATIC', 'DYNAMIC', 'RIGID_BODY', 'SOFT_BODY', 'CHARACTER', 'NO_COLLISION'})

    def draw_header(self, context):
        game = context.active_object.game

        self.layout.prop(game, "use_obstacle_create", text="")

    def draw(self, context):
        layout = self.layout

        game = context.active_object.game

        layout.active = game.use_obstacle_create

        row = layout.row()
        row.prop(game, "obstacle_radius", text="Radius")
        row.label()


class RenderButtonsPanel:
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "render"

    @classmethod
    def poll(cls, context):
        return (context.scene.render.engine in cls.COMPAT_ENGINES)


class SceneButtonsPanel:
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "scene"


class SCENE_PT_game_physics(SceneButtonsPanel, Panel):
    bl_label = "Game Physics"
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        scene = context.scene
        return (scene.render.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        layout = self.layout

        gs = context.scene.game_settings

        layout.prop(gs, "physics_engine", text="Engine")
        if gs.physics_engine != 'NONE':
            layout.prop(gs, "physics_solver")
            layout.prop(gs, "physics_gravity", text="Gravity")

            split = layout.split()

            col = split.column()
            col.label(text="Physics Steps:")
            sub = col.column(align=True)
            sub.prop(gs, "physics_step_max", text="Max")
            sub.prop(gs, "physics_step_sub", text="Substeps")

            col = split.column()
            col.label(text="Logic Steps:")
            col.prop(gs, "logic_step_max", text="Max")

            row = layout.row()
            row.prop(gs, "fps", text="FPS")
            row.prop(gs, "time_scale")

            col = layout.column()
            col.label(text="Physics Deactivation:")
            sub = col.row(align=True)
            sub.prop(gs, "deactivation_linear_threshold", text="Linear Threshold")
            sub.prop(gs, "deactivation_angular_threshold", text="Angular Threshold")
            sub = col.row()
            sub.prop(gs, "deactivation_time", text="Time")

            col = layout.column()
            col.label(text="Physics Joint Error Reduction:")
            sub = col.column(align=True)
            sub.prop(gs, "erp_parameter", text="ERP for Non Contact Constraints")
            sub.prop(gs, "erp2_parameter", text="ERP for Contact Constraints")
            sub.prop(gs, "cfm_parameter", text="CFM for Soft Constraints")

            row = layout.row()
            row.label(text="Object Activity:")
            row.prop(gs, "use_activity_culling")

        else:
            split = layout.split()

            col = split.column()
            col.label(text="Physics Steps:")
            col.prop(gs, "fps", text="FPS")

            col = split.column()
            col.label(text="Logic Steps:")
            col.prop(gs, "logic_step_max", text="Max")

class SCENE_PT_game_blender_physics(SceneButtonsPanel, Panel):
    bl_label = "Game Blender Physics"
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        scene = context.scene
        return (scene.render.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        layout = self.layout

        gs = context.scene.game_settings

        layout.prop(gs, "use_interactive_dynapaint")
        row = layout.row()
        row.prop(gs, "use_interactive_rigidbody")

class SCENE_PT_game_physics_obstacles(SceneButtonsPanel, Panel):
    bl_label = "Legacy Obstacle Simulation"
    bl_parent_id = "SCENE_PT_game_navmesh"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        scene = context.scene
        return (scene.render.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        layout = self.layout

        gs = context.scene.game_settings

        layout.prop(gs, "obstacle_simulation", text="Type")
        if gs.obstacle_simulation != 'NONE':
            layout.prop(gs, "level_height")
            layout.prop(gs, "show_obstacle_simulation")


class SCENE_PT_game_navmesh(SceneButtonsPanel, Panel):
    bl_label = "Navigation"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        scene = context.scene
        return (scene and scene.render.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        layout = self.layout
        scene = context.scene

        layout.operator("mesh.navmesh_make", text="Build Navigation Mesh", icon='MOD_MESHDEFORM')
        row = layout.row(align=True)
        op = row.operator("mesh.navmesh_bake_tiled", text="Bake Tiled Data")
        if hasattr(scene, "navmesh_tile_size"):
            op.tile_size = scene.navmesh_tile_size
        row.operator("mesh.navmesh_rebake_tiles", text="Rebake Tiles")
        if hasattr(scene, "navmesh_overlay"):
            layout.prop(scene, "navmesh_overlay", text="Overlay")


class NavmeshScenePanel(SceneButtonsPanel):
    bl_parent_id = "SCENE_PT_game_navmesh"
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        scene = context.scene
        return (scene and scene.render.engine in cls.COMPAT_ENGINES)


class SCENE_PT_game_navmesh_agent(NavmeshScenePanel, Panel):
    bl_label = "Agent"

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        rd = context.scene.game_settings.recast_data
        col = layout.column(align=True)
        col.prop(rd, "agent_height", text="Height")
        col.prop(rd, "agent_radius", text="Radius")
        col = layout.column(align=True)
        col.prop(rd, "slope_max")
        col.prop(rd, "climb_max")


class SCENE_PT_game_navmesh_voxels(NavmeshScenePanel, Panel):
    bl_label = "Voxelization"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        rd = context.scene.game_settings.recast_data
        col = layout.column(align=True)
        col.prop(rd, "cell_size")
        col.prop(rd, "cell_height")
        col = layout.column(heading="Filters", align=True)
        col.prop(rd, "use_filter_low_hanging_obstacles")
        col.prop(rd, "use_filter_ledge_spans")
        col.prop(rd, "use_filter_low_height_spans")


class SCENE_PT_game_navmesh_regions(NavmeshScenePanel, Panel):
    bl_label = "Regions"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        rd = context.scene.game_settings.recast_data
        layout.prop(rd, "partitioning")
        col = layout.column(align=True)
        col.prop(rd, "region_min_size")
        sub = col.column(align=True)
        sub.active = rd.partitioning != 'LAYERS'
        sub.prop(rd, "region_merge_size")
        layout.label(text="Build Navigation Mesh only: the tiles use layers", icon='INFO')


class SCENE_PT_game_navmesh_polygons(NavmeshScenePanel, Panel):
    bl_label = "Polygons"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        rd = context.scene.game_settings.recast_data
        col = layout.column(align=True)
        col.prop(rd, "edge_max_len")
        col.prop(rd, "edge_max_error")
        layout.prop(rd, "verts_per_poly")


class SCENE_PT_game_navmesh_detail(NavmeshScenePanel, Panel):
    bl_label = "Detail Mesh"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        rd = context.scene.game_settings.recast_data
        col = layout.column(align=True)
        col.prop(rd, "sample_dist")
        col.prop(rd, "sample_max_error")


class SCENE_PT_game_navmesh_tiles(NavmeshScenePanel, Panel):
    bl_label = "Tiles"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        scene = context.scene
        rd = scene.game_settings.recast_data
        if hasattr(scene, "navmesh_tile_size"):
            layout.prop(scene, "navmesh_tile_size")
            layout.label(text="Tiles of {:.1f} m: off-mesh links shorter than that".format(
                scene.navmesh_tile_size * rd.cell_size), icon='INFO')


class SCENE_PT_game_navmesh_names(NavmeshScenePanel, Panel):
    bl_label = "Flags & Areas"
    bl_options = {'DEFAULT_CLOSED'}

    def draw(self, context):
        layout = self.layout
        scene = context.scene
        if not hasattr(scene, "navmesh_flag_names"):
            return
        from bl_operators.navmesh import navmesh_flag_names, navmesh_area_names
        layout.prop(scene, "navmesh_flag_names", text="Flags")
        flow = layout.grid_flow(columns=4, align=True)
        for i, name in enumerate(navmesh_flag_names(scene)):
            if name:
                flow.label(text="{:d} {:s}".format(1 << i, name))
        layout.prop(scene, "navmesh_area_names", text="Areas")
        flow = layout.grid_flow(columns=4, align=True)
        for i, name in enumerate(navmesh_area_names(scene)):
            if name:
                flow.label(text="{:d} {:s}".format(i, name))


class SCENE_PT_game_hysteresis(SceneButtonsPanel, Panel):
    bl_label = "Level of Detail"
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        scene = context.scene
        return (scene and scene.render.engine in cls.COMPAT_ENGINES)

    def draw(self, context):
        layout = self.layout
        gs = context.scene.game_settings

        row = layout.row()
        row.prop(gs, "use_scene_hysteresis", text="Hysteresis")
        row = layout.row()
        row.active = gs.use_scene_hysteresis
        row.prop(gs, "scene_hysteresis_percentage", text="")

class SCENE_PT_game_console(SceneButtonsPanel, Panel):
    bl_label = "Game Python Console"
    bl_options = {'DEFAULT_CLOSED'}
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        scene = context.scene
        return (scene and scene.render.engine in cls.COMPAT_ENGINES)

    def draw_header(self, context):
        gs = context.scene.game_settings

        self.layout.prop(gs, "use_python_console", text="")

    def draw(self, context):
        layout = self.layout

        gs = context.scene.game_settings
        row = layout.row(align=True)
        row.active = gs.use_python_console
        row.label(text="Keys:")
        row.prop(gs, "python_console_key1", text="", event=True)
        row.prop(gs, "python_console_key2", text="", event=True)
        row.prop(gs, "python_console_key3", text="", event=True)
        row.prop(gs, "python_console_key4", text="", event=True)

class DataButtonsPanel:
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "data"


class ObjectButtonsPanel:
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "object"

class OBJECT_PT_activity_culling(ObjectButtonsPanel, Panel):
    bl_label = "Activity Culling"
    COMPAT_ENGINES = {
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        return context.scene.render.engine in cls.COMPAT_ENGINES and ob.type not in {'CAMERA'}

    def draw(self, context):
        layout = self.layout
        activity = context.object.game.activity_culling

        split = layout.split()

        col = split.column()
        col.prop(activity, "use_physics", text="Physics")
        sub = col.column()
        sub.active = activity.use_physics
        sub.prop(activity, "physics_radius")

        col = split.column()
        col.prop(activity, "use_logic", text="Logic")
        sub = col.column()
        sub.active = activity.use_logic
        sub.prop(activity, "logic_radius")

class OBJECT_PT_upbge_dupli_base(ObjectButtonsPanel, Panel):
    bl_label = "UPBGE Dupli Base"
    COMPAT_ENGINES = {
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        return ob and ob.game and context.scene.render.engine in cls.COMPAT_ENGINES

    def draw(self, context):
        layout = self.layout
        ob = context.object
        layout.prop(ob.game, "use_upbge_dupli_base")

class OBJECT_MT_lod_tools(Menu):
    bl_label = "Level Of Detail Tools"

    def draw(self, context):
        layout = self.layout

        layout.operator("object.lod_by_name", text="Set By Name")
        layout.operator("object.lod_generate", text="Generate")
        layout.operator("object.lod_clear_all", text="Clear All", icon='PANEL_CLOSE')


class OBJECT_PT_levels_of_detail(ObjectButtonsPanel, Panel):
    bl_label = "Levels of Detail"
    COMPAT_ENGINES = {
        'BLENDER_RENDER',
        'BLENDER_EEVEE',
        'BLENDER_WORKBENCH'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        return context.engine in cls.COMPAT_ENGINES and ob.type not in {'CAMERA', 'EMPTY', 'LIGHT'}

    def draw(self, context):
        layout = self.layout
        ob = context.object
        gs = context.scene.game_settings

        col = layout.column()
        col.prop(ob, "lod_factor", text="Distance Factor")

        col = layout.column()
        col.prop(ob, "use_lod_physics", text="Physics Update")

        for i, level in enumerate(ob.lod_levels):
            if i == 0:
                continue
            box = col.box()
            row = box.row()
            row.prop(level, "object", text="")
            row.operator("object.lod_remove", text="", icon='PANEL_CLOSE').index = i

            row = box.row()
            row.prop(level, "distance")
            #Disable distinction material/mesh for now
            #row = row.row(align=True)
            #row.prop(level, "use_mesh", text="")
            #row.prop(level, "use_material", text="")

            row = box.row()
            row.active = gs.use_scene_hysteresis
            row.prop(level, "use_object_hysteresis", text="Hysteresis Override")
            row = box.row()
            row.active = gs.use_scene_hysteresis and level.use_object_hysteresis
            row.prop(level, "object_hysteresis_percentage", text="")

        row = col.row(align=True)
        row.operator("object.lod_add", text="Add", icon='PLUS')
        row.menu("OBJECT_MT_lod_tools", text="", icon='TRIA_DOWN')


classes = (
    GAME_PT_game_object,
    GAME_PT_game_components,
    GAME_PT_game_properties,
    GAME_MT_component_context_menu,
    PHYSICS_PT_game_physics,
    PHYSICS_PT_navmesh,
    PHYSICS_PT_navmesh_polygons,
    PHYSICS_PT_navmesh_links,
    PHYSICS_PT_navmesh_filter,
    PHYSICS_PT_navmesh_group,
    PHYSICS_PT_navmesh_validate,
    PHYSICS_PT_navmesh_object,
    PHYSICS_PT_game_collision_bounds,
    PHYSICS_PT_game_obstacles,
    SCENE_PT_game_physics,
    SCENE_PT_game_blender_physics,
    SCENE_PT_game_navmesh,
    SCENE_PT_game_navmesh_agent,
    SCENE_PT_game_navmesh_voxels,
    SCENE_PT_game_navmesh_regions,
    SCENE_PT_game_navmesh_polygons,
    SCENE_PT_game_navmesh_detail,
    SCENE_PT_game_navmesh_tiles,
    SCENE_PT_game_navmesh_names,
    SCENE_PT_game_physics_obstacles,
    SCENE_PT_game_hysteresis,
    SCENE_PT_game_console,
    OBJECT_MT_lod_tools,
    OBJECT_PT_upbge_dupli_base,
    OBJECT_PT_activity_culling,
    OBJECT_PT_levels_of_detail,
)

if __name__ == "__main__":  # only for live edit.
    from bpy.utils import register_class
    for cls in classes:
        register_class(cls)
