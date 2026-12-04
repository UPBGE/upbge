# SPDX-FileCopyrightText: 2026 UPBGE Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

from __future__ import annotations

import math
import os
import bpy
from bpy.props import BoolProperty, FloatProperty
from bpy.types import Operator
import numpy as np


def _get_active_game_particle(context):
    psys = getattr(context, "particle_system", None)
    ob = getattr(context, "object", None)
    if psys is None and ob is not None and ob.particle_systems:
        psys = ob.particle_systems.active
    if psys is None or psys.settings is None:
        return ob, None, None, None
    part = psys.settings
    mat = None
    slot_idx = part.material - 1
    if ob is not None and 0 <= slot_idx < len(ob.material_slots):
        mat = ob.material_slots[slot_idx].material
    return ob, psys, part, mat


def _find_flipbook_and_flow_images(mat):
    """Return (flipbook_image, flow_image) used by a game particle material.

    Images are identified by the node names the Setup operator creates
    ("UPBGE_Flipbook_Tex0" / "UPBGE_Flipbook_FlowTex"), then by name ("*_flow*").
    The color space is not used: normal, roughness or mask maps are also Non-Color.
    """
    if mat is None or not mat.use_nodes or mat.node_tree is None:
        return None, None
    image_nodes = [n for n in mat.node_tree.nodes if n.type == 'TEX_IMAGE' and n.image is not None]

    def by_node_name(name):
        node = mat.node_tree.nodes.get(name)
        return node.image if node is not None and node.type == 'TEX_IMAGE' else None

    flow_img = by_node_name("UPBGE_Flipbook_FlowTex")
    if flow_img is None:
        flow_img = next((n.image for n in image_nodes if "_flow" in n.image.name.lower()), None)

    flip_img = by_node_name("UPBGE_Flipbook_Tex0")
    if flip_img is None:
        flip_img = next(
            (n.image for n in image_nodes
             if n.image != flow_img and n.image.colorspace_settings.name != 'Non-Color'),
            None)

    if flow_img is None and flip_img is not None:
        stem = os.path.splitext(flip_img.name)[0]
        flow_img = bpy.data.images.get(f"{stem}_flow.png")
    if flow_img is not None and flow_img == flip_img:
        flow_img = None
    return flip_img, flow_img


def _box_blur(arr, passes=2):
    out = arr
    for _ in range(passes):
        p = np.pad(out, 1, mode='edge')
        out = (
            p[:-2, :-2] + 2.0 * p[:-2, 1:-1] + p[:-2, 2:]
            + 2.0 * p[1:-1, :-2] + 4.0 * p[1:-1, 1:-1] + 2.0 * p[1:-1, 2:]
            + p[2:, :-2] + 2.0 * p[2:, 1:-1] + p[2:, 2:]
        ) * (1.0 / 16.0)
    return out


def _bilinear_sample(arr, x, y):
    h, w = arr.shape
    x = np.clip(x, 0.0, w - 1.001)
    y = np.clip(y, 0.0, h - 1.001)
    x0 = np.floor(x).astype(np.int32)
    y0 = np.floor(y).astype(np.int32)
    x1 = np.minimum(x0 + 1, w - 1)
    y1 = np.minimum(y0 + 1, h - 1)
    fx = x - x0
    fy = y - y0
    return (
        arr[y0, x0] * (1.0 - fx) * (1.0 - fy)
        + arr[y0, x1] * fx * (1.0 - fy)
        + arr[y1, x0] * (1.0 - fx) * fy
        + arr[y1, x1] * fx * fy
    )


def _downsample2(arr):
    h, w = arr.shape
    h2, w2 = max(1, h // 2), max(1, w // 2)
    b = _box_blur(arr, passes=1)
    return 0.25 * (
        b[0:2 * h2:2, 0:2 * w2:2]
        + b[1:2 * h2:2, 0:2 * w2:2]
        + b[0:2 * h2:2, 1:2 * w2:2]
        + b[1:2 * h2:2, 1:2 * w2:2]
    )


def _upsample_to(arr, target_h, target_w):
    sh, sw = arr.shape
    ys = np.linspace(0, max(0, sh - 1), target_h)
    xs = np.linspace(0, max(0, sw - 1), target_w)
    return _bilinear_sample(arr, xs[None, :], ys[:, None])


def _compute_pyramidal_flow(img0, img1, levels=4, hs_iters=24, alpha_hs=0.14):
    """Coarse-to-fine Horn-Schunck optical flow returning (u, v) in pixels (x right, y up)."""
    pyr0 = [img0]
    pyr1 = [img1]
    for _ in range(levels - 1):
        if min(pyr0[-1].shape) < 16:
            break
        pyr0.append(_downsample2(pyr0[-1]))
        pyr1.append(_downsample2(pyr1[-1]))

    n_lvls = len(pyr0)
    u = np.zeros_like(pyr0[-1], dtype=np.float32)
    v = np.zeros_like(pyr0[-1], dtype=np.float32)

    for lvl in reversed(range(n_lvls)):
        I0 = pyr0[lvl]
        I1 = pyr1[lvl]
        h, w = I0.shape
        if lvl < n_lvls - 1:
            scale_x = w / float(u.shape[1])
            scale_y = h / float(u.shape[0])
            u = _upsample_to(u, h, w) * scale_x
            v = _upsample_to(v, h, w) * scale_y

        yy, xx = np.meshgrid(
            np.arange(h, dtype=np.float32),
            np.arange(w, dtype=np.float32),
            indexing='ij',
        )

        for _ in range(3):
            I1_w = _bilinear_sample(I1, xx + u, yy + v)
            I_avg = 0.5 * (I0 + I1_w)
            Ix = np.zeros_like(I_avg)
            Iy = np.zeros_like(I_avg)
            Ix[:, 1:-1] = 0.5 * (I_avg[:, 2:] - I_avg[:, :-2])
            Iy[1:-1, :] = 0.5 * (I_avg[2:, :] - I_avg[:-2, :])
            It = I1_w - I0

            denom = (alpha_hs * alpha_hs) + Ix * Ix + Iy * Iy
            du = np.zeros_like(u)
            dv = np.zeros_like(v)

            for _ in range(hs_iters):
                pu = np.pad(du, 1, mode='edge')
                pv = np.pad(dv, 1, mode='edge')
                u_bar = (
                    (pu[:-2, 1:-1] + pu[2:, 1:-1] + pu[1:-1, :-2] + pu[1:-1, 2:]) * (1.0 / 6.0)
                    + (pu[:-2, :-2] + pu[:-2, 2:] + pu[2:, :-2] + pu[2:, 2:]) * (1.0 / 12.0)
                )
                v_bar = (
                    (pv[:-2, 1:-1] + pv[2:, 1:-1] + pv[1:-1, :-2] + pv[1:-1, 2:]) * (1.0 / 6.0)
                    + (pv[:-2, :-2] + pv[:-2, 2:] + pv[2:, :-2] + pv[2:, 2:]) * (1.0 / 12.0)
                )
                num = Ix * u_bar + Iy * v_bar + It
                du = u_bar - (Ix * num) / denom
                dv = v_bar - (Iy * num) / denom

            u = _box_blur(u + du, passes=1)
            v = _box_blur(v + dv, passes=1)

    u = _box_blur(u, passes=2)
    v = _box_blur(v, passes=2)
    return u, v


def _compute_tile_flow(img0, img1, max_res=256):
    """Optical flow (pixels, at the tile resolution) between two flipbook tiles.

    The flow field is smooth and only used as small normalized UV offsets, so it is computed on
    tiles reduced to at most `max_res` pixels and upsampled. Horn-Schunck cost grows with the
    pixel count, this makes large atlases bake many times faster.
    """
    h, w = img0.shape
    a, b = img0, img1
    while max(a.shape) > max_res and min(a.shape) >= 32:
        a = _downsample2(a)
        b = _downsample2(b)
    u, v = _compute_pyramidal_flow(a, b)
    if a.shape != img0.shape:
        u = _upsample_to(u, h, w) * (w / float(a.shape[1]))
        v = _upsample_to(v, h, w) * (h / float(a.shape[0]))
    return u, v


def _build_tile_uv(nt, base_uv_socket, frame_socket, cols, rows):
    sep = nt.nodes.new("ShaderNodeSeparateXYZ")
    nt.links.new(base_uv_socket, sep.inputs["Vector"])

    col_mod = nt.nodes.new("ShaderNodeMath")
    col_mod.operation = 'MODULO'
    col_mod.inputs[1].default_value = float(cols)
    nt.links.new(frame_socket, col_mod.inputs[0])

    row_div = nt.nodes.new("ShaderNodeMath")
    row_div.operation = 'DIVIDE'
    row_div.inputs[1].default_value = float(cols)
    nt.links.new(frame_socket, row_div.inputs[0])

    row_flr = nt.nodes.new("ShaderNodeMath")
    row_flr.operation = 'FLOOR'
    nt.links.new(row_div.outputs["Value"], row_flr.inputs[0])

    row_inv = nt.nodes.new("ShaderNodeMath")
    row_inv.operation = 'SUBTRACT'
    row_inv.inputs[0].default_value = float(rows - 1)
    nt.links.new(row_flr.outputs["Value"], row_inv.inputs[1])

    u_add = nt.nodes.new("ShaderNodeMath")
    u_add.operation = 'ADD'
    nt.links.new(sep.outputs["X"], u_add.inputs[0])
    nt.links.new(col_mod.outputs["Value"], u_add.inputs[1])

    u_div = nt.nodes.new("ShaderNodeMath")
    u_div.operation = 'DIVIDE'
    u_div.inputs[1].default_value = float(cols)
    nt.links.new(u_add.outputs["Value"], u_div.inputs[0])

    v_add = nt.nodes.new("ShaderNodeMath")
    v_add.operation = 'ADD'
    nt.links.new(sep.outputs["Y"], v_add.inputs[0])
    nt.links.new(row_inv.outputs["Value"], v_add.inputs[1])

    v_div = nt.nodes.new("ShaderNodeMath")
    v_div.operation = 'DIVIDE'
    v_div.inputs[1].default_value = float(rows)
    nt.links.new(v_add.outputs["Value"], v_div.inputs[0])

    comb = nt.nodes.new("ShaderNodeCombineXYZ")
    nt.links.new(u_div.outputs["Value"], comb.inputs["X"])
    nt.links.new(v_div.outputs["Value"], comb.inputs["Y"])
    return comb.outputs["Vector"]


def _clamp_uv_local(nt, vec_socket, lo=0.015, hi=0.985):
    vmin = nt.nodes.new("ShaderNodeVectorMath")
    vmin.operation = 'MAXIMUM'
    vmin.inputs[1].default_value = (lo, lo, 0.0)
    nt.links.new(vec_socket, vmin.inputs[0])

    vmax = nt.nodes.new("ShaderNodeVectorMath")
    vmax.operation = 'MINIMUM'
    vmax.inputs[1].default_value = (hi, hi, 0.0)
    nt.links.new(vmin.outputs["Vector"], vmax.inputs[0])
    return vmax.outputs["Vector"]


class PARTICLE_OT_game_bake_optical_flow(Operator):
    """Generate a motion-vector Optical Flow atlas from the emitter's flipbook image"""
    bl_idname = "particle.game_bake_optical_flow"
    bl_label = "Bake Optical Flow Map"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        _, psys, part, mat = _get_active_game_particle(context)
        if psys is None or part is None or mat is None:
            return False
        flip_img, _ = _find_flipbook_and_flow_images(mat)
        return flip_img is not None

    def execute(self, context):
        _, _, part, mat = _get_active_game_particle(context)
        game = part.game
        flip_img, existing_flow = _find_flipbook_and_flow_images(mat)
        if flip_img is None:
            self.report({'ERROR'}, "No flipbook Image Texture node found in the particle material")
            return {'CANCELLED'}

        cols = max(1, int(game.flipbook_cols))
        rows = max(1, int(game.flipbook_rows))
        max_disp = max(0.005, float(game.optical_flow_strength))

        w, h = flip_img.size[0], flip_img.size[1]
        if w <= 0 or h <= 0:
            self.report({'ERROR'}, f"Flipbook image '{flip_img.name}' has no pixel data")
            return {'CANCELLED'}

        # foreach_get copies straight into the numpy buffer; pixels[:] would first build a
        # Python list of w * h * 4 floats (hundreds of MB and seconds for a 2K atlas).
        px = np.empty(w * h * 4, dtype=np.float32)
        flip_img.pixels.foreach_get(px)
        px = px.reshape((h, w, 4))
        total_frames = cols * rows

        tiles_sig = []
        tiles_bounds = []
        for idx in range(total_frames):
            col = idx % cols
            row = idx // cols
            x0 = int(round(col * w / cols))
            x1 = int(round((col + 1) * w / cols))
            y1 = int(round((rows - row) * h / rows))
            y0 = int(round((rows - row - 1) * h / rows))
            tile = px[y0:y1, x0:x1, :]
            tiles_bounds.append((x0, x1, y0, y1))

            # Handle both LDR [0..1] and HDR (>1.0) cleanly with log-compressed luminance + alpha
            rgb_pos = np.maximum(tile[:, :, :3], 0.0)
            luma = 0.299 * rgb_pos[:, :, 0] + 0.587 * rgb_pos[:, :, 1] + 0.114 * rgb_pos[:, :, 2]
            if float(np.max(luma)) > 1.5:
                luma = np.log1p(luma)
                lmax = float(np.max(luma))
                if lmax > 1e-6:
                    luma = luma / lmax
            alpha = np.clip(tile[:, :, 3], 0.0, 1.0)
            sig = np.clip(0.45 * luma + 0.55 * alpha, 0.0, 1.0)
            tiles_sig.append(sig)

        flow_atlas = np.zeros((h, w, 4), dtype=np.float32)
        flow_atlas[:, :, 0] = 0.5
        flow_atlas[:, :, 1] = 0.5
        flow_atlas[:, :, 2] = 0.5
        flow_atlas[:, :, 3] = 1.0

        for idx in range(total_frames):
            x0, x1, y0, y1 = tiles_bounds[idx]
            th, tw = y1 - y0, x1 - x0
            if idx < total_frames - 1:
                sig0 = tiles_sig[idx]
                sig1 = tiles_sig[idx + 1]
                mh = min(sig0.shape[0], sig1.shape[0])
                mw = min(sig0.shape[1], sig1.shape[1])
                u, v = _compute_tile_flow(sig0[:mh, :mw], sig1[:mh, :mw])
                if mh < th or mw < tw:
                    u_full = np.zeros((th, tw), dtype=np.float32)
                    v_full = np.zeros((th, tw), dtype=np.float32)
                    u_full[:mh, :mw] = u
                    v_full[:mh, :mw] = v
                    u, v = u_full, v_full
            else:
                u = np.zeros((th, tw), dtype=np.float32)
                v = np.zeros((th, tw), dtype=np.float32)

            du = u / float(max(1, tw))
            dv = v / float(max(1, th))
            flow_atlas[y0:y1, x0:x1, 0] = np.clip(0.5 + du / (2.0 * max_disp), 0.0, 1.0)
            flow_atlas[y0:y1, x0:x1, 1] = np.clip(0.5 + dv / (2.0 * max_disp), 0.0, 1.0)

        stem = os.path.splitext(flip_img.name)[0]
        flow_name = f"{stem}_flow.png"
        flow_img = existing_flow
        if flow_img is None or flow_img.size[0] != w or flow_img.size[1] != h:
            flow_img = bpy.data.images.get(flow_name)
            if flow_img is not None and (flow_img.size[0] != w or flow_img.size[1] != h):
                bpy.data.images.remove(flow_img)
                flow_img = None
            if flow_img is None:
                flow_img = bpy.data.images.new(flow_name, width=w, height=h, alpha=True)

        flow_img.colorspace_settings.name = 'Non-Color'
        flow_img.pixels.foreach_set(flow_atlas.astype(np.float32).ravel())

        src_path = bpy.path.abspath(flip_img.filepath) if flip_img.filepath else ""
        if src_path and os.path.isdir(os.path.dirname(src_path)):
            out_path = os.path.join(os.path.dirname(src_path), flow_name)
            flow_img.filepath_raw = out_path
            flow_img.file_format = 'PNG'
            flow_img.save()
        else:
            flow_img.pack()

        # Assign to existing flow texture node if present
        if mat.use_nodes and mat.node_tree:
            flow_node = mat.node_tree.nodes.get("UPBGE_Flipbook_FlowTex")
            if flow_node is not None and flow_node.type == 'TEX_IMAGE':
                flow_node.image = flow_img

        game.use_flipbook = True
        game.use_optical_flow = True
        self.report({'INFO'}, f"Baked {cols}x{rows} Optical Flow map: {flow_img.name}")
        return {'FINISHED'}


class PARTICLE_OT_game_setup_flipbook_material(Operator):
    """Build or update the emitter material with animated Flipbook and optional Optical Flow UV warping"""
    bl_idname = "particle.game_setup_flipbook_material"
    bl_label = "Setup Flipbook Material"
    bl_options = {'REGISTER', 'UNDO'}

    clamp_tile_uv: BoolProperty(
        name="Clamp Tile UV",
        description="Clamp local and Optical Flow warped UVs inside each flipbook cell to prevent neighbor-tile bleeding",
        default=True,
    )
    tile_uv_margin: FloatProperty(
        name="Tile UV Margin",
        description="Inset margin inside each flipbook cell [margin, 1 - margin] when Clamp Tile UV is enabled",
        default=0.015,
        min=0.001,
        max=0.1,
        precision=3,
    )

    @classmethod
    def poll(cls, context):
        _, psys, part, mat = _get_active_game_particle(context)
        if psys is None or part is None or mat is None:
            return False
        flip_img, _ = _find_flipbook_and_flow_images(mat)
        return flip_img is not None

    def execute(self, context):
        ob, _, part, mat = _get_active_game_particle(context)
        game = part.game
        flip_img, flow_img = _find_flipbook_and_flow_images(mat)
        if flip_img is None:
            self.report({'ERROR'}, "Add an Image Texture node with your flipbook to the material first")
            return {'CANCELLED'}

        # Ensure emitter mesh has a UV layer so EEVEE-Game binds the billboard quad UV attribute
        if ob is not None and ob.type == 'MESH' and ob.data is not None and not ob.data.uv_layers:
            ob.data.uv_layers.new(name="UVMap")

        cols = max(1, int(game.flipbook_cols))
        rows = max(1, int(game.flipbook_rows))
        max_frame = float(max(0, cols * rows - 1))
        use_flow = bool(game.use_optical_flow and flow_img is not None)
        flow_strength = float(game.optical_flow_strength)
        rand_rot = bool(game.flipbook_random_rotation)
        rand_phase = float(game.flipbook_random_phase)
        rad_outer = float(game.flipbook_radial_mask)
        rad_inner = max(0.05, rad_outer - 0.14)

        is_hdr = flip_img.is_float or flip_img.filepath.lower().endswith(".exr")
        if is_hdr:
            flip_img.alpha_mode = 'CHANNEL_PACKED'
        if flow_img is not None:
            flow_img.colorspace_settings.name = 'Non-Color'

        mat.use_nodes = True
        mat.surface_render_method = 'BLENDED'
        mat.use_backface_culling = False
        nt = mat.node_tree
        nt.nodes.clear()

        out = nt.nodes.new("ShaderNodeOutputMaterial")
        mix_sh = nt.nodes.new("ShaderNodeMixShader")
        transp = nt.nodes.new("ShaderNodeBsdfTransparent")
        bsdf = nt.nodes.new("ShaderNodeBsdfPrincipled")
        bsdf.inputs["Roughness"].default_value = 0.94
        if "Specular IOR Level" in bsdf.inputs:
            bsdf.inputs["Specular IOR Level"].default_value = 0.05

        pinfo = nt.nodes.new("ShaderNodeParticleInfo")
        uv_node = nt.nodes.new("ShaderNodeUVMap")

        # Smooth radial mask around (0.5, 0.5) to avoid tile seams
        sub = nt.nodes.new("ShaderNodeVectorMath")
        sub.operation = 'SUBTRACT'
        sub.inputs[1].default_value = (0.5, 0.5, 0.0)
        nt.links.new(uv_node.outputs["UV"], sub.inputs[0])

        dist = nt.nodes.new("ShaderNodeVectorMath")
        dist.operation = 'LENGTH'
        nt.links.new(sub.outputs["Vector"], dist.inputs[0])

        rad_mr = nt.nodes.new("ShaderNodeMapRange")
        rad_mr.interpolation_type = 'SMOOTHSTEP'
        rad_mr.clamp = True
        rad_mr.inputs["From Min"].default_value = rad_inner
        rad_mr.inputs["From Max"].default_value = rad_outer
        rad_mr.inputs["To Min"].default_value = 1.0
        rad_mr.inputs["To Max"].default_value = 0.0
        nt.links.new(dist.outputs["Value"], rad_mr.inputs["Value"])

        # Normalized age t = clamp(Age / max(Lifetime, 0.001), 0, 1)
        life_safe = nt.nodes.new("ShaderNodeMath")
        life_safe.operation = 'MAXIMUM'
        life_safe.inputs[1].default_value = 0.001
        nt.links.new(pinfo.outputs["Lifetime"], life_safe.inputs[0])

        age_div = nt.nodes.new("ShaderNodeMath")
        age_div.operation = 'DIVIDE'
        age_div.use_clamp = True
        nt.links.new(pinfo.outputs["Age"], age_div.inputs[0])
        nt.links.new(life_safe.outputs["Value"], age_div.inputs[1])

        phase_sock = age_div.outputs["Value"]
        if rand_phase > 1e-4:
            rnd_off = nt.nodes.new("ShaderNodeMath")
            rnd_off.operation = 'MULTIPLY'
            rnd_off.inputs[1].default_value = rand_phase
            nt.links.new(pinfo.outputs["Random"], rnd_off.inputs[0])

            p_add = nt.nodes.new("ShaderNodeMath")
            p_add.operation = 'ADD'
            nt.links.new(phase_sock, p_add.inputs[0])
            nt.links.new(rnd_off.outputs["Value"], p_add.inputs[1])

            p_frac = nt.nodes.new("ShaderNodeMath")
            p_frac.operation = 'FRACT'
            nt.links.new(p_add.outputs["Value"], p_frac.inputs[0])
            phase_sock = p_frac.outputs["Value"]

        # Optional random Z rotation around (0.5, 0.5)
        uv_base = uv_node.outputs["UV"]
        if rand_rot:
            rot_ang = nt.nodes.new("ShaderNodeMath")
            rot_ang.operation = 'MULTIPLY'
            rot_ang.inputs[1].default_value = math.tau
            nt.links.new(pinfo.outputs["Random"], rot_ang.inputs[0])

            vrot = nt.nodes.new("ShaderNodeVectorRotate")
            vrot.rotation_type = 'Z_AXIS'
            vrot.inputs["Center"].default_value = (0.5, 0.5, 0.0)
            nt.links.new(uv_base, vrot.inputs["Vector"])
            nt.links.new(rot_ang.outputs["Value"], vrot.inputs["Angle"])
            uv_base = vrot.outputs["Vector"]

        uv_lo = float(self.tile_uv_margin)
        uv_hi = 1.0 - uv_lo
        uv_local = _clamp_uv_local(nt, uv_base, uv_lo, uv_hi) if self.clamp_tile_uv else uv_base

        # Frame float in [0, cols * rows - 1]
        frame_f = nt.nodes.new("ShaderNodeMath")
        frame_f.operation = 'MULTIPLY'
        frame_f.inputs[1].default_value = max_frame
        nt.links.new(phase_sock, frame_f.inputs[0])

        f0 = nt.nodes.new("ShaderNodeMath")
        f0.operation = 'FLOOR'
        nt.links.new(frame_f.outputs["Value"], f0.inputs[0])

        f1_add = nt.nodes.new("ShaderNodeMath")
        f1_add.operation = 'ADD'
        f1_add.inputs[1].default_value = 1.0
        nt.links.new(f0.outputs["Value"], f1_add.inputs[0])

        f1 = nt.nodes.new("ShaderNodeMath")
        f1.operation = 'MINIMUM'
        f1.inputs[1].default_value = max_frame
        nt.links.new(f1_add.outputs["Value"], f1.inputs[0])

        blend = nt.nodes.new("ShaderNodeMath")
        blend.operation = 'FRACT'
        nt.links.new(frame_f.outputs["Value"], blend.inputs[0])

        uv0_local = uv_local
        uv1_local = uv_local
        if use_flow:
            uv_flow = _build_tile_uv(nt, uv_local, f0.outputs["Value"], cols, rows)
            tex_flow = nt.nodes.new("ShaderNodeTexImage")
            tex_flow.name = "UPBGE_Flipbook_FlowTex"
            tex_flow.image = flow_img
            tex_flow.extension = 'CLIP'
            nt.links.new(uv_flow, tex_flow.inputs["Vector"])

            flow_sub = nt.nodes.new("ShaderNodeVectorMath")
            flow_sub.operation = 'SUBTRACT'
            flow_sub.inputs[1].default_value = (0.5, 0.5, 0.5)
            nt.links.new(tex_flow.outputs["Color"], flow_sub.inputs[0])

            flow_scale = nt.nodes.new("ShaderNodeVectorMath")
            flow_scale.operation = 'MULTIPLY'
            flow_scale.inputs[1].default_value = (2.0 * flow_strength, 2.0 * flow_strength, 0.0)
            nt.links.new(flow_sub.outputs["Vector"], flow_scale.inputs[0])

            off0 = nt.nodes.new("ShaderNodeVectorMath")
            off0.operation = 'SCALE'
            nt.links.new(flow_scale.outputs["Vector"], off0.inputs[0])
            nt.links.new(blend.outputs["Value"], off0.inputs["Scale"])

            uv0_raw = nt.nodes.new("ShaderNodeVectorMath")
            uv0_raw.operation = 'SUBTRACT'
            nt.links.new(uv_local, uv0_raw.inputs[0])
            nt.links.new(off0.outputs["Vector"], uv0_raw.inputs[1])
            uv0_local = (
                _clamp_uv_local(nt, uv0_raw.outputs["Vector"], uv_lo, uv_hi)
                if self.clamp_tile_uv
                else uv0_raw.outputs["Vector"]
            )

            inv_blend = nt.nodes.new("ShaderNodeMath")
            inv_blend.operation = 'SUBTRACT'
            inv_blend.inputs[0].default_value = 1.0
            nt.links.new(blend.outputs["Value"], inv_blend.inputs[1])

            off1 = nt.nodes.new("ShaderNodeVectorMath")
            off1.operation = 'SCALE'
            nt.links.new(flow_scale.outputs["Vector"], off1.inputs[0])
            nt.links.new(inv_blend.outputs["Value"], off1.inputs["Scale"])

            uv1_raw = nt.nodes.new("ShaderNodeVectorMath")
            uv1_raw.operation = 'ADD'
            nt.links.new(uv_local, uv1_raw.inputs[0])
            nt.links.new(off1.outputs["Vector"], uv1_raw.inputs[1])
            uv1_local = (
                _clamp_uv_local(nt, uv1_raw.outputs["Vector"], uv_lo, uv_hi)
                if self.clamp_tile_uv
                else uv1_raw.outputs["Vector"]
            )

        uv0 = _build_tile_uv(nt, uv0_local, f0.outputs["Value"], cols, rows)
        uv1 = _build_tile_uv(nt, uv1_local, f1.outputs["Value"], cols, rows)

        tex0 = nt.nodes.new("ShaderNodeTexImage")
        tex0.name = "UPBGE_Flipbook_Tex0"
        tex0.image = flip_img
        tex0.extension = 'CLIP'
        nt.links.new(uv0, tex0.inputs["Vector"])

        tex1 = nt.nodes.new("ShaderNodeTexImage")
        tex1.name = "UPBGE_Flipbook_Tex1"
        tex1.image = flip_img
        tex1.extension = 'CLIP'
        nt.links.new(uv1, tex1.inputs["Vector"])

        mix_rgb = nt.nodes.new("ShaderNodeMix")
        mix_rgb.data_type = 'RGBA'
        mix_rgb.clamp_result = False
        nt.links.new(blend.outputs["Value"], mix_rgb.inputs["Factor"])
        nt.links.new(tex0.outputs["Color"], mix_rgb.inputs["A"])
        nt.links.new(tex1.outputs["Color"], mix_rgb.inputs["B"])

        mix_a = nt.nodes.new("ShaderNodeMix")
        mix_a.data_type = 'FLOAT'
        nt.links.new(blend.outputs["Value"], mix_a.inputs["Factor"])
        nt.links.new(tex0.outputs["Alpha"], mix_a.inputs["A"])
        nt.links.new(tex1.outputs["Alpha"], mix_a.inputs["B"])

        hdr_pos = nt.nodes.new("ShaderNodeVectorMath")
        hdr_pos.operation = 'MAXIMUM'
        hdr_pos.inputs[1].default_value = (0.0, 0.0, 0.0)
        nt.links.new(mix_rgb.outputs["Result"], hdr_pos.inputs[0])

        ldr_col = nt.nodes.new("ShaderNodeVectorMath")
        ldr_col.operation = 'MINIMUM'
        ldr_col.inputs[1].default_value = (1.0, 1.0, 1.0)
        nt.links.new(hdr_pos.outputs["Vector"], ldr_col.inputs[0])
        nt.links.new(ldr_col.outputs["Vector"], bsdf.inputs["Base Color"])

        nt.links.new(hdr_pos.outputs["Vector"], bsdf.inputs["Emission Color"])
        if is_hdr:
            em_str = nt.nodes.new("ShaderNodeMath")
            em_str.operation = 'MULTIPLY'
            em_str.inputs[1].default_value = 1.4
            nt.links.new(mix_a.outputs["Result"], em_str.inputs[0])
            nt.links.new(em_str.outputs["Value"], bsdf.inputs["Emission Strength"])
        else:
            sep_c = nt.nodes.new("ShaderNodeSeparateColor")
            nt.links.new(ldr_col.outputs["Vector"], sep_c.inputs["Color"])
            fire_m = nt.nodes.new("ShaderNodeMapRange")
            fire_m.clamp = True
            fire_m.inputs["From Min"].default_value = 0.28
            fire_m.inputs["From Max"].default_value = 0.95
            fire_m.inputs["To Min"].default_value = 0.0
            fire_m.inputs["To Max"].default_value = 2.6
            nt.links.new(sep_c.outputs["Red"], fire_m.inputs["Value"])
            nt.links.new(fire_m.outputs["Result"], bsdf.inputs["Emission Strength"])

        end_fade = nt.nodes.new("ShaderNodeMapRange")
        end_fade.clamp = True
        end_fade.inputs["From Min"].default_value = 0.80
        end_fade.inputs["From Max"].default_value = 1.0
        end_fade.inputs["To Min"].default_value = 1.0
        end_fade.inputs["To Max"].default_value = 0.0
        nt.links.new(age_div.outputs["Value"], end_fade.inputs["Value"])

        a1 = nt.nodes.new("ShaderNodeMath")
        a1.operation = 'MULTIPLY'
        nt.links.new(mix_a.outputs["Result"], a1.inputs[0])
        nt.links.new(rad_mr.outputs["Result"], a1.inputs[1])

        a2 = nt.nodes.new("ShaderNodeMath")
        a2.operation = 'MULTIPLY'
        a2.use_clamp = True
        nt.links.new(a1.outputs["Value"], a2.inputs[0])
        nt.links.new(end_fade.outputs["Result"], a2.inputs[1])

        nt.links.new(a2.outputs["Value"], mix_sh.inputs["Fac"])
        nt.links.new(transp.outputs["BSDF"], mix_sh.inputs[1])
        nt.links.new(bsdf.outputs["BSDF"], mix_sh.inputs[2])
        nt.links.new(mix_sh.outputs["Shader"], out.inputs["Surface"])

        mode_str = "with Optical Flow" if use_flow else "standard crossfade"
        self.report({'INFO'}, f"Built {cols}x{rows} Flipbook material ({mode_str})")
        return {'FINISHED'}


classes = (
    PARTICLE_OT_game_bake_optical_flow,
    PARTICLE_OT_game_setup_flipbook_material,
)
