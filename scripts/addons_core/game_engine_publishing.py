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

import bpy
import os
import sys
import site
import tempfile
import shutil
import tarfile
import zipfile
import stat
import struct
import subprocess
import ctypes
import platform as _platform

bl_info = {
    "name": "Game Engine Publishing",
    "author": "Mitchell Stokes (Moguri), Oren Titane (Genome36), Ghost DEV",
    "version": (0, 2, 0),
    "blender": (5, 0, 0),
    "location": "Render Properties > Publishing Info",
    "description": "Publish .blend file as game engine runtime, manage versions and platforms",
    "warning": "The addon is still under development and you may encounter errors",
    "wiki_url": "http://wiki.blender.org/index.php/Extensions:2.6/Py/Scripts/Game_Engine/Publishing",
    "category": "Game Engine",
}


def _get_version_string():
    return f"{bpy.app.version[0]}.{bpy.app.version[1]}"


def _same_path(a, b):
    return os.path.normcase(os.path.realpath(a)) == os.path.normcase(os.path.realpath(b))


def _copy_file_overwrite(src, dst, *, follow_symlinks=True):
    if _same_path(src, dst):
        return dst
    if os.path.lexists(dst):
        if os.path.islink(dst):
            os.unlink(dst)
        elif os.path.isdir(dst):
            _rmtree_force(dst)
        elif not os.access(dst, os.W_OK):
            os.chmod(dst, stat.S_IWUSR | stat.S_IRUSR)
    return shutil.copy2(src, dst, follow_symlinks=follow_symlinks)


def _copy_file_skip_existing(src, dst, *, follow_symlinks=True):
    if os.path.lexists(dst):
        return dst
    return shutil.copy2(src, dst, follow_symlinks=follow_symlinks)


def _copy_tree_if_exists(src, dst, symlinks=False, ignore=None):
    if not os.path.isdir(src) or _same_path(src, dst):
        return
    if symlinks:
        _remove_path(dst)
        try:
            shutil.copytree(src, dst, symlinks=True, ignore=ignore, ignore_dangling_symlinks=True)
        except (OSError, shutil.Error):
            _remove_path(dst)
            shutil.copytree(
                src,
                dst,
                symlinks=False,
                ignore=ignore,
                copy_function=_copy_file_overwrite,
                ignore_dangling_symlinks=True,
                dirs_exist_ok=True,
            )
    else:
        if os.path.lexists(dst) and (os.path.islink(dst) or not os.path.isdir(dst)):
            os.unlink(dst)
        _ensure_tree_writable(dst)
        shutil.copytree(
            src,
            dst,
            symlinks=False,
            ignore=ignore,
            copy_function=_copy_file_overwrite,
            ignore_dangling_symlinks=True,
            dirs_exist_ok=True,
        )


def _rmtree_force(path):
    def _handle_readonly(func, p, _exc):
        parent = os.path.dirname(p)
        if parent and os.path.isdir(parent) and not os.path.islink(parent) and not os.access(parent, os.W_OK | os.X_OK):
            os.chmod(parent, stat.S_IRWXU)
        if os.path.isdir(p) and not os.path.islink(p):
            os.chmod(p, stat.S_IRWXU)
        elif os.path.lexists(p) and not os.path.islink(p):
            os.chmod(p, stat.S_IWUSR | stat.S_IRUSR)
        func(p)

    if sys.version_info >= (3, 12):
        shutil.rmtree(path, onexc=_handle_readonly)
    else:
        shutil.rmtree(path, onerror=_handle_readonly)


def _remove_path(path):
    if os.path.lexists(path):
        if os.path.islink(path) or not os.path.isdir(path):
            os.unlink(path)
        else:
            _rmtree_force(path)


def _ensure_tree_writable(path):
    if not os.path.isdir(path) or os.path.islink(path):
        return
    if not os.access(path, os.W_OK | os.X_OK):
        os.chmod(path, stat.S_IRWXU)
    for root, dirs, _files in os.walk(path, followlinks=False):
        for dname in dirs:
            dpath = os.path.join(root, dname)
            if not os.path.islink(dpath) and not os.access(dpath, os.W_OK | os.X_OK):
                os.chmod(dpath, stat.S_IRWXU)


def _should_keep_site_pkg(name):
    low = name.lower()
    return (
        low == "numpy"
        or low.startswith("numpy-")
        or low.startswith("numpy.")
        or low == "uplogic"
        or low.startswith("uplogic-")
        or low.startswith("uplogic.")
    )


def _site_pkg_group(name):
    low = name.lower()
    if low == "numpy" or low.startswith("numpy-") or low.startswith("numpy."):
        return "numpy"
    if low == "uplogic" or low.startswith("uplogic-") or low.startswith("uplogic."):
        return "uplogic"
    return low


def _is_pkg_dir_or_module(name, group):
    low = name.lower()
    return low == group or low == group + ".py"


def _copy_site_packages(src_sp, dst_sp, overwrite_lib, copied_pkgs=None):
    if not src_sp or not os.path.isdir(src_sp):
        return

    if _same_path(src_sp, dst_sp):
        if copied_pkgs is not None:
            for item in os.listdir(dst_sp):
                if _should_keep_site_pkg(item):
                    group = _site_pkg_group(item)
                    if _is_pkg_dir_or_module(item, group) and os.path.exists(os.path.join(dst_sp, item)):
                        copied_pkgs.add(group)
        return

    os.makedirs(dst_sp, exist_ok=True)
    if copied_pkgs is None:
        copied_pkgs = set()
    if not overwrite_lib:
        for item in os.listdir(dst_sp):
            if _should_keep_site_pkg(item):
                group = _site_pkg_group(item)
                if _is_pkg_dir_or_module(item, group) and os.path.exists(os.path.join(dst_sp, item)):
                    copied_pkgs.add(group)
    src_items = os.listdir(src_sp)
    if overwrite_lib:
        src_groups = set()
        for item in src_items:
            if _should_keep_site_pkg(item):
                group = _site_pkg_group(item)
                if group not in copied_pkgs and _is_pkg_dir_or_module(item, group) and os.path.exists(os.path.join(src_sp, item)):
                    src_groups.add(group)
        if src_groups:
            for existing in os.listdir(dst_sp):
                if _should_keep_site_pkg(existing) and _site_pkg_group(existing) in src_groups:
                    _remove_path(os.path.join(dst_sp, existing))

    added_pkgs = set()
    for item in src_items:
        if not _should_keep_site_pkg(item):
            continue
        group = _site_pkg_group(item)
        if group in copied_pkgs:
            continue
        src_item = os.path.join(src_sp, item)
        if not os.path.exists(src_item):
            continue
        dst_item = os.path.join(dst_sp, item)
        if overwrite_lib or not os.path.exists(dst_item):
            if os.path.isdir(src_item):
                _remove_path(dst_item)
                shutil.copytree(
                    src_item,
                    dst_item,
                    ignore=shutil.ignore_patterns("__pycache__", ".git"),
                    copy_function=_copy_file_overwrite,
                    ignore_dangling_symlinks=True,
                    dirs_exist_ok=True,
                )
            else:
                if os.path.isdir(dst_item) and not os.path.islink(dst_item):
                    _rmtree_force(dst_item)
                _copy_file_overwrite(src_item, dst_item)
            if _is_pkg_dir_or_module(item, group):
                added_pkgs.add(group)

    copied_pkgs.update(added_pkgs)


def _ensure_portable_config(base_dir):
    # Create an empty portable/config directory so the runtime stays isolated
    # from user-global Blender config without leaking local developer settings.
    os.makedirs(os.path.join(base_dir, "portable", "config"), exist_ok=True)


def _find_apple_site_packages(resources_dir, version_string):
    py_ver = f"python{sys.version_info.major}.{sys.version_info.minor}"
    candidates = [
        os.path.join(resources_dir, version_string, "python", "lib", py_ver, "site-packages"),
        os.path.join(resources_dir, version_string, "python", "lib", "site-packages"),
    ]
    for path in candidates:
        if os.path.isdir(os.path.dirname(path)):
            return path
    return candidates[0]


def _resolve_asset_dst(output_dir, raw_name, src):
    fallback = os.path.basename(os.path.normpath(src))
    if raw_name.startswith("//"):
        rel = raw_name[2:]
    elif os.path.isabs(raw_name) or os.path.splitdrive(raw_name)[0]:
        rel = fallback
    else:
        rel = raw_name

    rel = os.path.splitdrive(rel)[1].lstrip("/" + chr(92))
    rel = os.path.normpath(rel) if rel else fallback
    if not rel or rel in (".", "..") or rel.startswith(".." + os.sep) or os.path.isabs(rel) or os.path.splitdrive(rel)[0]:
        rel = fallback
    if not rel or rel in (".", ".."):
        return None
    return os.path.join(output_dir, rel)


def _copy_assets(asset_paths, target_dir, report=print):
    real_target = os.path.realpath(target_dir)
    norm_target = os.path.normcase(real_target)
    for ap in asset_paths:
        raw_name = ap.name.strip() if isinstance(ap.name, str) else ""
        if not raw_name:
            continue
        if raw_name.startswith("//") and not bpy.data.filepath:
            report({"ERROR"}, "Please save the .blend file before using // asset paths: %s" % raw_name)
            continue

        src = os.path.normpath(bpy.path.abspath(raw_name))
        if not os.path.exists(src):
            report({"ERROR"}, "Could not find asset path: %s" % src)
            continue

        dst = _resolve_asset_dst(target_dir, raw_name, src)
        if not dst:
            report({"WARNING"}, "Skipping invalid or root asset path: %s" % raw_name)
            continue

        real_src = os.path.realpath(src)
        real_dst = os.path.realpath(dst)
        norm_dst = os.path.normcase(real_dst)
        try:
            inside_target = os.path.commonpath([norm_target, norm_dst]) == norm_target
        except ValueError:
            inside_target = False
        if not inside_target or norm_dst == norm_target:
            report({"WARNING"}, "Skipping asset path outside target directory: %s" % raw_name)
            continue

        if norm_dst == os.path.normcase(real_src):
            report({"WARNING"}, "Skipping asset path that resolves to itself: %s" % src)
            continue

        if os.path.isdir(src):
            try:
                common = os.path.normcase(os.path.commonpath([real_src, real_dst]))
                if common in (os.path.normcase(real_src), os.path.normcase(real_dst)):
                    report({'WARNING'}, "Skipping asset path that overlaps destination: '%s'" % src)
                    continue
            except ValueError:
                pass

            if ap.overwrite and os.path.lexists(dst):
                _remove_path(dst)
            elif os.path.islink(dst) and not os.path.exists(dst):
                os.unlink(dst)
            if ap.overwrite or not os.path.exists(dst):
                _copy_tree_if_exists(src, dst)
        else:
            if ap.overwrite or not os.path.exists(dst):
                parent = os.path.dirname(dst)
                if parent:
                    os.makedirs(parent, exist_ok=True)
                if os.path.isdir(dst) and not os.path.islink(dst):
                    _rmtree_force(dst)
                _copy_file_overwrite(src, dst)


def _pick_source_dir(primary_dir, fallback_dir, *parts, allow_fallback=True):
    primary = os.path.join(primary_dir, *parts)
    if os.path.exists(primary):
        return primary
    if allow_fallback:
        return os.path.join(fallback_dir, *parts)
    return primary


def _make_zip_archive(archive_path, source_dir):
    with zipfile.ZipFile(archive_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for root, dirs, files in os.walk(source_dir, followlinks=False):
            rel_root = os.path.relpath(root, source_dir)
            if rel_root == ".":
                rel_root = ""

            for dname in dirs:
                full_dir = os.path.join(root, dname)
                rel_dir = os.path.join(rel_root, dname).replace(chr(92), "/")
                if os.path.islink(full_dir):
                    zinfo = zipfile.ZipInfo(rel_dir)
                    zinfo.create_system = 3
                    zinfo.external_attr = (stat.S_IFLNK | 0o777) << 16
                    zf.writestr(zinfo, os.readlink(full_dir))
                elif not os.listdir(full_dir):
                    zinfo = zipfile.ZipInfo.from_file(full_dir, rel_dir + "/")
                    zinfo.create_system = 3
                    zf.writestr(zinfo, b"")

            for fname in files:
                full_file = os.path.join(root, fname)
                rel_file = os.path.join(rel_root, fname).replace(chr(92), "/")
                if os.path.islink(full_file):
                    zinfo = zipfile.ZipInfo(rel_file)
                    zinfo.create_system = 3
                    zinfo.external_attr = (stat.S_IFLNK | 0o777) << 16
                    zf.writestr(zinfo, os.readlink(full_file))
                else:
                    zinfo = zipfile.ZipInfo.from_file(full_file, rel_file)
                    zinfo.compress_type = zipfile.ZIP_DEFLATED
                    zinfo.create_system = 3
                    st_mode = os.stat(full_file).st_mode & 0xFFFF
                    if os.name != "posix" and (
                        "/Contents/MacOS/" in "/" + rel_file
                        or "/python/bin/" in "/" + rel_file
                        or rel_file.endswith((".so", ".dylib"))
                    ):
                        st_mode = (st_mode & ~0o777) | 0o755 if st_mode else (stat.S_IFREG | 0o755)
                    if st_mode:
                        zinfo.external_attr = st_mode << 16
                    with open(full_file, "rb") as src_f, zf.open(zinfo, "w") as dst_f:
                        shutil.copyfileobj(src_f, dst_f)


def _dedup_existing_dirs(paths):
    seen = set()
    result = []
    for path in paths:
        if not path or not os.path.isdir(path):
            continue
        key = os.path.normcase(os.path.realpath(path))
        if key not in seen:
            seen.add(key)
            result.append(path)
    return result


def WriteRuntime(
    player_path,
    output_path,
    asset_paths,
    copy_python,
    overwrite_lib,
    copy_dlls,
    make_archive,
    icon_path="",
    company_name="",
    description="",
    game_version="",
    game_name="",
    report=print,
):
    raw_player_path = player_path.strip() if isinstance(player_path, str) else ""
    raw_output_path = output_path.strip() if isinstance(output_path, str) else ""

    if not raw_player_path or not raw_output_path:
        report({'ERROR'}, "Invalid player or output path! Runtime not saved")
        return False

    if (raw_player_path.startswith("//") or raw_output_path.startswith("//")) and not bpy.data.filepath:
        report({'ERROR'}, "Please save the .blend file before using '//' relative paths")
        return False

    player_path = os.path.normpath(os.path.abspath(bpy.path.abspath(raw_player_path)))
    output_path = os.path.normpath(os.path.abspath(bpy.path.abspath(raw_output_path)))
    if raw_output_path.startswith("//"):
        rel_out = os.path.normpath(raw_output_path[2:].lstrip("/" + chr(92)))
        rel_parent = os.path.dirname(rel_out)
        blend_dir = os.path.dirname(bpy.data.filepath) if bpy.data.filepath else ""
        out_parent = os.path.dirname(output_path)
        has_explicit_out_dir = os.path.basename(rel_parent) not in ("", ".", "..") and not (
            blend_dir and out_parent and _same_path(out_parent, blend_dir)
        )
    else:
        raw_parent = os.path.dirname(os.path.normpath(raw_output_path))
        has_explicit_out_dir = os.path.basename(raw_parent) not in ("", ".", "..")

    # Check the paths
    is_apple = player_path.lower().endswith('.app')
    if not os.path.isfile(player_path) and not (os.path.isdir(player_path) and is_apple):
        report({'ERROR'}, "The player could not be found! Runtime not saved")
        return False

    ext = os.path.splitext(player_path)[-1].lower()
    if is_apple:
        if not output_path.lower().endswith('.app'):
            output_path += '.app'
    else:
        if os.path.isdir(output_path):
            report({'ERROR'}, "Output path is a directory! Runtime not saved")
            return False
        if ext == '.exe' and not output_path.lower().endswith('.exe'):
            output_path += '.exe'
        if os.path.isdir(output_path):
            report({'ERROR'}, "Output path is a directory! Runtime not saved")
            return False

    if _same_path(output_path, player_path):
        report({'ERROR'}, "Output path cannot be the same as player path! Runtime not saved")
        return False

    upbge_dir = os.path.dirname(bpy.app.binary_path)
    player_dir = os.path.dirname(player_path)
    version_string = _get_version_string()
    python_dir = os.path.dirname(_platform.__file__)
    host_system = _platform.system()
    output_dir = os.path.dirname(output_path)
    if output_dir:
        os.makedirs(output_dir, exist_ok=True)

    icon_input = icon_path.strip() if isinstance(icon_path, str) else ""
    if icon_input.startswith("//") and not bpy.data.filepath:
        resolved_icon = ""
        report({'WARNING'}, "Save the .blend file before using '//' icon paths, skipping icon")
    else:
        resolved_icon = os.path.normpath(os.path.abspath(bpy.path.abspath(icon_input))) if icon_input else ""

    # Check if we're bundling a .app
    if is_apple:
        real_player = os.path.realpath(player_path)
        real_output = os.path.realpath(output_path)
        try:
            common_app = os.path.normcase(os.path.commonpath([real_player, real_output]))
            if common_app in (os.path.normcase(real_player), os.path.normcase(real_output)):
                report({'ERROR'}, "Output path cannot overlap with player bundle! Runtime not saved")
                return False
        except ValueError:
            pass
        _copy_tree_if_exists(player_path, output_path, symlinks=True)

        resources_dir = os.path.join(output_path, 'Contents', 'Resources')
        os.makedirs(resources_dir, exist_ok=True)
        bpy.ops.wm.save_as_mainfile(
            filepath=os.path.join(resources_dir, 'game.blend'),
            relative_remap=False,
            compress=False,
            copy=True,
        )

        if copy_python and host_system == "Darwin":
            dst_sp = _find_apple_site_packages(resources_dir, version_string)
            user_sp = site.getusersitepackages()
            sp_candidates = _dedup_existing_dirs([
                os.path.join(python_dir, "site-packages"),
                user_sp if isinstance(user_sp, str) else "",
            ])
            copied_items = set()
            for sp_dir in sp_candidates:
                _copy_site_packages(sp_dir, dst_sp, overwrite_lib, copied_items)

        if bpy.data.filepath:
            blend_directory = os.path.dirname(bpy.data.filepath)
            _copy_tree_if_exists(
                os.path.join(blend_directory, "bgelogic"),
                os.path.join(resources_dir, "bgelogic"),
            )
        _ensure_portable_config(resources_dir)
        _copy_assets(asset_paths, resources_dir, report)
    else:
        rcedit_path = _pick_source_dir(
            player_dir,
            upbge_dir,
            version_string,
            "rceditcustom",
            "rcedit-x64.exe",
            allow_fallback=(host_system == "Windows"),
        )
        tempdir = tempfile.mkdtemp()
        try:
            player_src = player_path

            has_rcedit_work = bool(resolved_icon or company_name or description or game_version)
            if ext == ".exe" and has_rcedit_work:
                if not os.path.isfile(rcedit_path):
                    report({'WARNING'}, "rcedit not found, icon/metadata not applied")
                else:
                    tmp_player = os.path.join(tempdir, os.path.basename(player_path))
                    shutil.copy2(player_path, tmp_player)
                    os.chmod(tmp_player, stat.S_IWUSR | stat.S_IRUSR)
                    modified = False

                    if resolved_icon:
                        if not os.path.isfile(resolved_icon):
                            report({'WARNING'}, "Icon file not found, icon not applied")
                        else:
                            try:
                                res = subprocess.run(
                                    [rcedit_path, tmp_player, "--set-icon", resolved_icon],
                                    capture_output=True,
                                    text=True,
                                )
                                if res.returncode == 0:
                                    modified = True
                                    report({'INFO'}, "Icon applied successfully")
                                else:
                                    err = (res.stderr or res.stdout or "").strip()
                                    report({'WARNING'}, "rcedit failed to set icon: %s" % (err or "exit code %d" % res.returncode))
                            except OSError as ex:
                                report({'WARNING'}, "Failed to run rcedit: %s" % ex)

                    rc_strings = []
                    if company_name:
                        rc_strings.append(["--set-version-string", "CompanyName", company_name])
                    if description:
                        rc_strings.append(["--set-version-string", "FileDescription", description])
                        rc_strings.append(["--set-version-string", "ProductName", description])
                    if game_version:
                        rc_strings.append(["--set-file-version", game_version])
                        rc_strings.append(["--set-product-version", game_version])
                    for args in rc_strings:
                        try:
                            res = subprocess.run([rcedit_path, tmp_player, *args], capture_output=True, text=True)
                            if res.returncode == 0:
                                modified = True
                            else:
                                err = (res.stderr or res.stdout or "").strip()
                                report({'WARNING'}, "rcedit metadata update failed: %s" % (err or "exit code %d" % res.returncode))
                        except OSError as ex:
                            report({'WARNING'}, "Failed to run rcedit: %s" % ex)
                            break

                    if modified:
                        player_src = tmp_player

            with open(player_src, "rb") as file:
                player_d = file.read()
                offset = len(player_d)

            # Create a tmp blend file (Blenderplayer doesn't like compressed blends)
            blend_name = bpy.path.clean_name(os.path.basename(output_path)) + ".blend"
            blend_path = os.path.join(tempdir, blend_name)
            bpy.ops.wm.save_as_mainfile(
                filepath=blend_path,
                relative_remap=False,
                compress=False,
                copy=True,
            )

            with open(blend_path, "rb") as blend_file:
                blend_d = blend_file.read()
        finally:
            shutil.rmtree(tempdir, ignore_errors=True)

        # Create a new file for the bundled runtime
        if os.path.lexists(output_path):
            if os.path.islink(output_path):
                os.unlink(output_path)
            elif not os.access(output_path, os.W_OK):
                os.chmod(output_path, stat.S_IWUSR | stat.S_IRUSR)

        with open(output_path, "wb") as output:
            print("Writing runtime...", end=" ", flush=True)
            output.write(player_d)
            output.write(blend_d)

            # Store the offset (an int is 4 bytes, so we split it up into 4 bytes and save it)
            output.write(struct.pack(
                'BBBB',
                (offset >> 24) & 0xFF,
                (offset >> 16) & 0xFF,
                (offset >> 8) & 0xFF,
                (offset >> 0) & 0xFF,
            ))

            # Stuff for the runtime
            output.write(b'BRUNTIME')

        print("done", flush=True)
        if os.name == 'posix':
            os.chmod(output_path, 0o755)

        # Linux write .desktop
        if ext != '.exe':
            runtime_name = os.path.splitext(os.path.basename(output_path))[0]
            desktop_icon = ""

            if resolved_icon:
                if os.path.isfile(resolved_icon):
                    icon_ext = os.path.splitext(resolved_icon)[-1] or '.png'
                    icon_filename = runtime_name + icon_ext
                    icon_dst = os.path.join(output_dir, icon_filename)
                    if not _same_path(resolved_icon, icon_dst):
                        _copy_file_overwrite(resolved_icon, icon_dst)
                        report({'INFO'}, "Linux icon copied")
                    desktop_icon = icon_filename
                else:
                    report({'WARNING'}, "Icon file not found, icon not applied")

            display_name = game_name.strip() if isinstance(game_name, str) and game_name.strip() else runtime_name
            desktop_lines = [
                "[Desktop Entry]",
                "Version=1.0",
                "Type=Application",
                f"Name={display_name}",
            ]
            if description:
                desktop_lines.append(f"Comment={description}")
            if game_version:
                desktop_lines.append(f"X-AppVersion={game_version}")
            exec_name = os.path.basename(output_path)
            exec_cmd = f'Exec="./{exec_name}"' if ' ' in exec_name else f"Exec=./{exec_name}"
            desktop_lines.append(exec_cmd)
            if desktop_icon:
                desktop_lines.append(f"Icon={desktop_icon}")
            desktop_lines.extend(["Categories=Game;", "Terminal=false", ""])

            desktop_path = os.path.join(output_dir, runtime_name + '.desktop')
            if os.path.lexists(desktop_path):
                if os.path.islink(desktop_path):
                    os.unlink(desktop_path)
                elif os.path.isdir(desktop_path):
                    _rmtree_force(desktop_path)
                elif not os.access(desktop_path, os.W_OK):
                    os.chmod(desktop_path, stat.S_IWUSR | stat.S_IRUSR)
            with open(desktop_path, 'w', encoding='utf-8') as f:
                f.write("\n".join(desktop_lines))
            os.chmod(desktop_path, 0o755)
            report({'INFO'}, "Linux .desktop file written")

        # Copy bundled Python (avoid mixing host ABI packages on cross-platform targets)
        if copy_python:
            print("Copying Python files...", end=" ", flush=True)
            py_ver = f"python{sys.version_info.major}.{sys.version_info.minor}"
            user_sp = site.getusersitepackages()
            user_sp_dir = user_sp if isinstance(user_sp, str) else ""

            if ext == ".exe":
                host_matches = (host_system == "Windows")
                py_folder = os.path.join(version_string, "python", "lib")
                src = _pick_source_dir(
                    player_dir,
                    upbge_dir,
                    version_string,
                    "python",
                    "lib",
                    allow_fallback=host_matches,
                )
                if not os.path.exists(src):
                    src = _pick_source_dir(
                        player_dir,
                        upbge_dir,
                        version_string,
                        "python",
                        "Lib",
                        allow_fallback=host_matches,
                    )
                if not os.path.exists(src) and host_matches:
                    src = python_dir
                dst = os.path.join(output_dir, py_folder)
                dst_sp = os.path.join(dst, "site-packages")
                raw_candidates = [os.path.join(src, "site-packages")]
                if host_matches:
                    raw_candidates.extend([os.path.join(python_dir, "site-packages"), user_sp_dir])
            else:
                host_matches = (host_system == "Linux")
                linux_py = _pick_source_dir(
                    player_dir,
                    upbge_dir,
                    version_string,
                    "python",
                    allow_fallback=host_matches,
                )
                if os.path.exists(linux_py):
                    py_folder = os.path.join(version_string, "python")
                    src = linux_py
                    dst = os.path.join(output_dir, py_folder)
                    dst_sp = os.path.join(dst, "lib", py_ver, "site-packages")
                    raw_candidates = [os.path.join(src, "lib", py_ver, "site-packages")]
                    if host_matches:
                        raw_candidates.extend([os.path.join(python_dir, "site-packages"), user_sp_dir])
                elif host_matches:
                    py_folder = os.path.join(version_string, "python", "lib", py_ver)
                    src = python_dir
                    dst = os.path.join(output_dir, py_folder)
                    dst_sp = os.path.join(dst, "site-packages")
                    raw_candidates = [os.path.join(src, "site-packages"), user_sp_dir]
                else:
                    src = ""
                    dst = ""
                    dst_sp = ""
                    raw_candidates = []

            if not src or not os.path.exists(src):
                print("skipped (target Python folder not found)", flush=True)
            else:
                if not _same_path(src, dst):
                    if os.path.islink(dst) and not os.path.exists(dst):
                        os.unlink(dst)
                    if os.path.lexists(dst) and overwrite_lib:
                        _remove_path(dst)
                    elif os.path.lexists(dst) and (os.path.islink(dst) or not os.path.isdir(dst)):
                        os.unlink(dst)
                    _ensure_tree_writable(dst)
                    shutil.copytree(
                        src,
                        dst,
                        ignore=shutil.ignore_patterns('__pycache__', 'site-packages', '.git'),
                        copy_function=_copy_file_overwrite if overwrite_lib else _copy_file_skip_existing,
                        ignore_dangling_symlinks=True,
                        dirs_exist_ok=True,
                    )
                copied_pkgs = set()
                for sp_dir in _dedup_existing_dirs(raw_candidates):
                    _copy_site_packages(sp_dir, dst_sp, overwrite_lib, copied_pkgs)
                print("done", flush=True)

        # Copy Windows DLLs and runtime files
        if copy_dlls and ext == ".exe":
            print("Copying DLLs...", end=" ", flush=True)
            win_host = (host_system == "Windows")
            for file in [i for i in os.listdir(player_dir) if i.lower().endswith('.dll')]:
                src = os.path.join(player_dir, file)
                if not os.path.isfile(src):
                    continue
                dst = os.path.join(output_dir, file)
                _copy_file_overwrite(src, dst)

            for folder in ("blender.crt", "blender.shared"):
                src = _pick_source_dir(player_dir, upbge_dir, folder, allow_fallback=win_host)
                dst = os.path.join(output_dir, folder)
                _copy_tree_if_exists(src, dst)

            src = _pick_source_dir(player_dir, upbge_dir, "license")
            _copy_tree_if_exists(src, os.path.join(output_dir, "license"))

            win_data_subdirs = [
                os.path.join(version_string, "datafiles", "colormanagement"),
                os.path.join(version_string, "datafiles", "fonts"),
                os.path.join(version_string, "datafiles", "gamecontroller"),
                os.path.join(version_string, "datafiles", "studiolights"),
                os.path.join(version_string, "scripts"),
            ]
            for subdir in win_data_subdirs:
                src = _pick_source_dir(player_dir, upbge_dir, subdir)
                dst = os.path.join(output_dir, subdir)
                _copy_tree_if_exists(src, dst, ignore=shutil.ignore_patterns('site-packages', '__pycache__', '.git'))

            for subdir in (
                os.path.join(version_string, "python", "bin"),
                os.path.join(version_string, "python", "DLLs"),
            ):
                src = _pick_source_dir(player_dir, upbge_dir, subdir, allow_fallback=win_host)
                dst = os.path.join(output_dir, subdir)
                _copy_tree_if_exists(src, dst, ignore=shutil.ignore_patterns('site-packages', '__pycache__', '.git'))

            print("done", flush=True)

        # Copy libs and files for Linux
        if ext != '.exe':
            print("Copying shared libs...", end=" ", flush=True)
            linux_host = (host_system == "Linux")
            for file in [i for i in os.listdir(player_dir) if i.lower().endswith('.so') or '.so.' in i.lower()]:
                src = os.path.join(player_dir, file)
                if not os.path.isfile(src):
                    continue
                dst = os.path.join(output_dir, file)
                if _same_path(src, dst):
                    continue
                if os.path.islink(src) and not os.path.isabs(os.readlink(src)):
                    if os.path.lexists(dst):
                        if os.path.isdir(dst) and not os.path.islink(dst):
                            _rmtree_force(dst)
                        else:
                            os.unlink(dst)
                    try:
                        os.symlink(os.readlink(src), dst)
                    except OSError:
                        _copy_file_overwrite(src, dst)
                else:
                    _copy_file_overwrite(src, dst)

            lib_src = _pick_source_dir(player_dir, upbge_dir, "lib", allow_fallback=linux_host)
            _copy_tree_if_exists(lib_src, os.path.join(output_dir, "lib"), symlinks=True)

            lic_src = _pick_source_dir(player_dir, upbge_dir, "license")
            _copy_tree_if_exists(lic_src, os.path.join(output_dir, "license"))

            linux_subdirs = [
                os.path.join(version_string, "datafiles", "colormanagement"),
                os.path.join(version_string, "datafiles", "fonts"),
                os.path.join(version_string, "datafiles", "gamecontroller"),
                os.path.join(version_string, "datafiles", "studiolights"),
                os.path.join(version_string, "scripts"),
            ]
            for subdir in linux_subdirs:
                src = _pick_source_dir(player_dir, upbge_dir, subdir)
                dst = os.path.join(output_dir, subdir)
                _copy_tree_if_exists(src, dst, ignore=shutil.ignore_patterns('site-packages', '__pycache__', '.git'))

            if not copy_python:
                py_bin_subdir = os.path.join(version_string, "python", "bin")
                src = _pick_source_dir(player_dir, upbge_dir, py_bin_subdir, allow_fallback=linux_host)
                dst = os.path.join(output_dir, py_bin_subdir)
                _copy_tree_if_exists(src, dst, ignore=shutil.ignore_patterns('__pycache__', '.git'))

            print("done", flush=True)

        # Logic Nodes game folder and portable preferences
        if bpy.data.filepath:
            blend_directory = os.path.dirname(bpy.data.filepath)
            _copy_tree_if_exists(
                os.path.join(blend_directory, "bgelogic"),
                os.path.join(output_dir, "bgelogic"),
            )
        _ensure_portable_config(output_dir)

        # Copy assets
        _copy_assets(asset_paths, output_dir, report)

    # Make archive
    is_root_out_dir = not output_dir or (os.path.dirname(output_dir) == output_dir)
    if make_archive and (not has_explicit_out_dir or is_root_out_dir):
        report({"WARNING"}, "Skipping archive creation for output path without a dedicated directory")
    elif make_archive:
        print("Making archive...", end=" ", flush=True)
        if ext == '.exe':
            arctype = 'zip'
        elif is_apple:
            arctype = 'zip'
        else:
            arctype = 'gztar'

        archive_source_dir = output_dir
        basedir = os.path.normpath(os.path.join(archive_source_dir, '..'))
        archive_name = os.path.basename(archive_source_dir) or os.path.splitext(os.path.basename(output_path))[0]
        afilename = os.path.join(basedir, archive_name)

        if arctype == 'gztar':
            runtimename = os.path.relpath(output_path, basedir).replace('\\', '/')

            def _set_ex_perm(tarinfo):
                if tarinfo.name == runtimename:
                    tarinfo.mode = 0o755
                elif os.name != "posix" and tarinfo.isfile() and (
                    "/python/bin/" in "/" + tarinfo.name
                    or tarinfo.name.endswith((".desktop", ".so"))
                    or ".so." in os.path.basename(tarinfo.name)
                ):
                    tarinfo.mode = 0o755
                return tarinfo

            with tarfile.open(afilename + '.tar.gz', 'w:gz') as tf:
                tf.add(archive_source_dir, os.path.relpath(archive_source_dir, basedir), filter=_set_ex_perm)
        elif arctype == 'zip':
            if is_apple:
                zip_dst = afilename + '.zip'
                if os.path.lexists(zip_dst):
                    _remove_path(zip_dst)
                _make_zip_archive(zip_dst, archive_source_dir)
            else:
                shutil.make_archive(afilename, 'zip', archive_source_dir)
        else:
            report({'ERROR'}, "Unknown archive type %s for runtime %s\n" % (arctype, player_path))

        print("done", flush=True)

    # Force Windows icon cache refresh
    if host_system == "Windows":
        try:
            os.utime(output_path, None)
            ctypes.windll.shell32.SHChangeNotify(0x00000008, 0x0000, None, None)
            ctypes.windll.user32.UpdateWindow(ctypes.windll.user32.GetShellWindow())
        except Exception:
            pass

    return True


class PublishAllPlatforms(bpy.types.Operator):
    bl_idname = "wm.publish_platforms"
    bl_label = "Exports a runtime for each listed platform"

    def execute(self, context):
        ps = context.scene.ge_publish_settings
        raw_out_path = ps.output_path.strip() if isinstance(ps.output_path, str) else ""
        if not raw_out_path:
            self.report({'ERROR'}, "Publish output path cannot be empty")
            return {'CANCELLED'}
        if raw_out_path.startswith("//") and not bpy.data.filepath:
            self.report({'ERROR'}, "Please save the .blend file before using '//' relative paths")
            return {'CANCELLED'}

        runtime_name = ps.runtime_name.strip() if isinstance(ps.runtime_name, str) else ""
        runtime_name = os.path.basename(os.path.normpath(runtime_name)) if runtime_name else ""
        if not runtime_name or runtime_name in (".", ".."):
            self.report({'ERROR'}, "Runtime name cannot be empty")
            return {'CANCELLED'}

        published_any = False
        for platform in ps.platforms:
            if platform.publish:
                published_any = True
                raw_plat = platform.name.strip() if isinstance(platform.name, str) else ""
                plat_name = raw_plat.replace("/", "_").replace(chr(92), "_").replace(":", "_")
                plat_name = os.path.basename(os.path.normpath(plat_name)) if plat_name else "Platform"
                if not plat_name or plat_name in (".", ".."):
                    plat_name = "Platform"
                print("Publishing", plat_name)
                ok = WriteRuntime(
                    platform.player_path,
                    os.path.join(raw_out_path, plat_name, runtime_name),
                    ps.asset_paths,
                    True,
                    True,
                    True,
                    ps.make_archive,
                    platform.icon_path,
                    ps.company_name,
                    ps.description,
                    ps.game_version,
                    ps.game_name,
                    self.report,
                )
                if not ok:
                    return {'CANCELLED'}
            else:
                print("Skipping", platform.name)

        if not published_any:
            self.report({'WARNING'}, "No enabled platforms to publish")
            return {'CANCELLED'}

        return {'FINISHED'}


class RENDER_UL_assets(bpy.types.UIList):
    bl_label = "Asset Paths Listing"

    def draw_item(self, context, layout, data, item, icon, active_data, active_propname):
        layout.prop(item, "name", text="", emboss=False)


class RENDER_UL_platforms(bpy.types.UIList):
    bl_label = "Platforms Listing"

    def draw_item(self, context, layout, data, item, icon, active_data, active_propname):
        row = layout.row()
        row.label(text=item.name)
        row.prop(item, "publish", text="  ")


class RENDER_PT_publish(bpy.types.Panel):
    bl_label = "Game Engine Publishing"
    bl_space_type = "PROPERTIES"
    bl_region_type = "WINDOW"
    bl_context = "render"

    @classmethod
    def poll(cls, context):
        scene = context.scene
        return scene is not None

    def draw(self, context):
        ps = context.scene.ge_publish_settings
        layout = self.layout

        # config
        layout.prop(ps, 'output_path')
        layout.prop(ps, 'runtime_name')
        layout.prop(ps, 'lib_path')
        layout.prop(ps, 'make_archive')

        layout.separator()

        # assets list
        layout.label(text="Asset Paths")

        # UI_UL_list
        row = layout.row()
        row.template_list("RENDER_UL_assets", "assets_list", ps, 'asset_paths', ps, 'asset_paths_active')

        # operators
        col = row.column(align=True)
        col.operator(PublishAddAssetPath.bl_idname, icon='ADD', text="")
        col.operator(PublishRemoveAssetPath.bl_idname, icon='REMOVE', text="")

        # indexing
        if len(ps.asset_paths) > ps.asset_paths_active >= 0:
            ap = ps.asset_paths[ps.asset_paths_active]
            row = layout.row()
            row.prop(ap, 'overwrite')

        layout.separator()

        # publishing list
        row = layout.row(align=True)
        row.label(text="Platforms")

        # UI_UL_list
        row = layout.row()
        row.template_list("RENDER_UL_platforms", "platforms_list", ps, 'platforms', ps, 'platforms_active')

        # operators
        col = row.column(align=True)
        col.operator(PublishAddPlatform.bl_idname, icon='ADD', text="")
        col.operator(PublishRemovePlatform.bl_idname, icon='REMOVE', text="")
        col.menu("PUBLISH_MT_platform_specials", icon='DOWNARROW_HLT', text="")

        # indexing
        if len(ps.platforms) > ps.platforms_active >= 0:
            platform = ps.platforms[ps.platforms_active]
            layout.prop(platform, 'name')
            layout.prop(platform, 'player_path')
            layout.prop(ps, 'game_name')
            layout.prop(ps, 'company_name')
            layout.prop(ps, 'description')
            layout.prop(ps, 'game_version')
            layout.prop(platform, 'icon_path')

        layout.operator(PublishAllPlatforms.bl_idname, text='Publish Platforms')


class PublishAutoPlatforms(bpy.types.Operator):
    bl_idname = "scene.publish_auto_platforms"
    bl_label = "Auto Add Platforms"

    def execute(self, context):
        ps = context.scene.ge_publish_settings

        raw_lib_path = ps.lib_path.strip() if isinstance(ps.lib_path, str) else ""
        if raw_lib_path.startswith("//") and not bpy.data.filepath:
            self.report({'ERROR'}, "Please save the .blend file before using '//' library paths")
            return {'CANCELLED'}

        # verify lib folder
        lib_path = bpy.path.abspath(raw_lib_path)
        if not os.path.isdir(lib_path):
            self.report({'ERROR'}, "Could not add platforms, lib folder (%s) does not exist" % lib_path)
            return {'CANCELLED'}

        for lib in [i for i in os.listdir(lib_path) if os.path.isdir(os.path.join(lib_path, i))]:
            print("Found folder:", lib)
            player_found = False
            for root, dirs, files in os.walk(os.path.join(lib_path, lib)):
                if "__MACOSX" in root:
                    continue

                candidates = [f for f in dirs if f.lower() == "blenderplayer.app"] + [
                    f for f in files if f.lower() in ("blenderplayer", "blenderplayer.exe")
                ]
                if candidates:
                    f = candidates[0]
                    a = ps.platforms.add()
                    if lib.startswith("blender-"):
                        a.name = "-".join(lib.split("-")[3 if "rc" in lib.lower() else 2:])
                    else:
                        a.name = lib
                    full_player = os.path.join(root, f)
                    if bpy.data.filepath:
                        try:
                            a.player_path = bpy.path.relpath(full_player)
                        except ValueError:
                            a.player_path = full_player
                    else:
                        a.player_path = full_player
                    player_found = True
                if player_found:
                    break

        return {'FINISHED'}


# TODO This operator takes a long time to run, which is bad for UX. Could this instead be done as some sort of
# modal dialog? This could also allow users to select which platforms to download and give a better progress
# indicator.
class PublishDownloadPlatforms(bpy.types.Operator):
    bl_idname = "scene.publish_download_platforms"
    bl_label = "Download Platforms"

    def execute(self, context):
        import html.parser
        import urllib.request

        remote_platforms = []

        ps = context.scene.ge_publish_settings

        # create lib folder if not already available
        lib_path = bpy.path.abspath(ps.lib_path)
        if not os.path.exists(lib_path):
            os.makedirs(lib_path)

        print("Retrieving list of platforms from blender.org...", end=" ", flush=True)

        class AnchorParser(html.parser.HTMLParser):
            def handle_starttag(self, tag, attrs):
                if tag == 'a':
                    for key, value in attrs:
                        if key == 'href' and value.startswith('blender'):
                            remote_platforms.append(value)

        url = 'http://download.blender.org/release/Blender' + bpy.app.version_string.split()[0]
        parser = AnchorParser()
        data = urllib.request.urlopen(url).read()
        parser.feed(str(data))

        print("done", flush=True)

        print("Downloading files (this will take a while depending on your internet connection speed).", flush=True)
        for i in remote_platforms:
            src = '/'.join((url, i))
            dst = os.path.join(lib_path, i)

            dst_dir = '.'.join([i for i in dst.split('.') if i not in {'zip', 'tar', 'bz2'}])
            if not os.path.exists(dst) and not os.path.exists(dst.split('.')[0]):
                print("Downloading " + src + "...", end=" ", flush=True)
                urllib.request.urlretrieve(src, dst)
                print("done", flush=True)
            else:
                print("Reusing existing file: " + dst, flush=True)

            print("Unpacking " + dst + "...", end=" ", flush=True)
            if os.path.exists(dst_dir):
                shutil.rmtree(dst_dir)
            shutil.unpack_archive(dst, dst_dir)
            print("done", flush=True)

        print("Creating platform from libs...", flush=True)
        bpy.ops.scene.publish_auto_platforms()
        return {'FINISHED'}


class PublishAddPlatform(bpy.types.Operator):
    bl_idname = "scene.publish_add_platform"
    bl_label = "Add Publish Platform"

    def execute(self, context):
        a = context.scene.ge_publish_settings.platforms.add()
        a.name = a.name
        return {'FINISHED'}


class PublishRemovePlatform(bpy.types.Operator):
    bl_idname = "scene.publish_remove_platform"
    bl_label = "Remove Publish Platform"

    def execute(self, context):
        ps = context.scene.ge_publish_settings
        if 0 <= ps.platforms_active < len(ps.platforms):
            ps.platforms.remove(ps.platforms_active)
            if ps.platforms_active >= len(ps.platforms) and ps.platforms_active > 0:
                ps.platforms_active = len(ps.platforms) - 1
            return {'FINISHED'}
        return {'CANCELLED'}


# TODO maybe this should display a file browser?
class PublishAddAssetPath(bpy.types.Operator):
    bl_idname = "scene.publish_add_assetpath"
    bl_label = "Add Asset Path"

    def execute(self, context):
        a = context.scene.ge_publish_settings.asset_paths.add()
        a.name = a.name
        return {'FINISHED'}


class PublishRemoveAssetPath(bpy.types.Operator):
    bl_idname = "scene.publish_remove_assetpath"
    bl_label = "Remove Asset Path"

    def execute(self, context):
        ps = context.scene.ge_publish_settings
        if 0 <= ps.asset_paths_active < len(ps.asset_paths):
            ps.asset_paths.remove(ps.asset_paths_active)
            if ps.asset_paths_active >= len(ps.asset_paths) and ps.asset_paths_active > 0:
                ps.asset_paths_active = len(ps.asset_paths) - 1
            return {'FINISHED'}
        return {'CANCELLED'}


class PUBLISH_MT_platform_specials(bpy.types.Menu):
    bl_label = "Platform Specials"

    def draw(self, context):
        layout = self.layout
        layout.operator(PublishAutoPlatforms.bl_idname)


class PlatformSettings(bpy.types.PropertyGroup):
    name: bpy.props.StringProperty(
            name="Platform Name",
            description="The name of the platform",
            default="Platform",
            )

    player_path: bpy.props.StringProperty(
            name="Player Path",
            description="The path to the Blenderplayer to use for this platform",
            default="//lib/platform/blenderplayer",
            subtype='FILE_PATH',
            options={'PATH_SUPPORTS_BLEND_RELATIVE'},
            )

    icon_path: bpy.props.StringProperty(
            name="Icon path",
            description="Path to the icon for this platform",
            default="",
            subtype='FILE_PATH',
            options={'PATH_SUPPORTS_BLEND_RELATIVE'},
            )

    publish: bpy.props.BoolProperty(
            name="Publish",
            description="Whether or not to publish to this platform",
            default=True,
            )


class AssetPath(bpy.types.PropertyGroup):
    # TODO This needs a way to be a FILE_PATH or a DIR_PATH
    name: bpy.props.StringProperty(
            name="Asset Path",
            description="Path to the asset to be copied",
            default="//src",
            subtype='FILE_PATH',
            options={'PATH_SUPPORTS_BLEND_RELATIVE'},
            )

    overwrite: bpy.props.BoolProperty(
            name="Overwrite Asset",
            description="Overwrite the asset if it already exists in the destination folder",
            default=True,
            )


class PublishSettings(bpy.types.PropertyGroup):
    output_path: bpy.props.StringProperty(
            name="Publish Output",
            description="Where to publish the game",
            default="//bin/",
            subtype='DIR_PATH',
            options={'PATH_SUPPORTS_BLEND_RELATIVE'},
            )

    runtime_name: bpy.props.StringProperty(
            name="Runtime name",
            description="The filename for the created runtime",
            default="game",
            )

    lib_path: bpy.props.StringProperty(
            name="Library Path",
            description="Directory to search for platforms",
            default="//lib/",
            subtype='DIR_PATH',
            options={'PATH_SUPPORTS_BLEND_RELATIVE'},
            )

    platforms: bpy.props.CollectionProperty(type=PlatformSettings, name="Platforms")
    platforms_active: bpy.props.IntProperty()

    asset_paths: bpy.props.CollectionProperty(type=AssetPath, name="Asset Paths")
    asset_paths_active: bpy.props.IntProperty()

    make_archive: bpy.props.BoolProperty(
            name="Make Archive",
            description="Create a zip archive of the published game",
            default=False,
            )

    game_name: bpy.props.StringProperty(
            name="Game name",
            description="Display name of the game (used in Linux .desktop file)",
            default="",
            )

    company_name: bpy.props.StringProperty(
            name="Company name",
            description="Add Developer or company name",
            default="",
            )

    description: bpy.props.StringProperty(
            name="Description",
            description="Game title shown in file properties",
            default="",
            )

    game_version: bpy.props.StringProperty(
            name="Version",
            description="Game version number",
            default="",
            )


classes = (
    PlatformSettings,
    AssetPath,
    PublishSettings,
    PublishAllPlatforms,
    RENDER_UL_assets,
    RENDER_UL_platforms,
    RENDER_PT_publish,
    PublishAutoPlatforms,
    PublishAddPlatform,
    PublishRemovePlatform,
    PublishAddAssetPath,
    PublishRemoveAssetPath,
    PUBLISH_MT_platform_specials,
)


def register():
    for cls in classes:
        bpy.utils.register_class(cls)

    bpy.types.Scene.ge_publish_settings = bpy.props.PointerProperty(type=PublishSettings)


def unregister():
    for cls in reversed(classes):
        bpy.utils.unregister_class(cls)
    del bpy.types.Scene.ge_publish_settings


if __name__ == "__main__":
    register()
