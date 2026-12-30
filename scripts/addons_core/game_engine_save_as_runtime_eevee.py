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

bl_info = {
    "name": "Save As Game Engine Runtime",
    "author": "Mitchell Stokes (Moguri), Ulysse Martin (youle), Jorge Bernal (lordloki)",
    "version": (0, 9, 0),
    "blender": (2, 80, 0),
    "location": "File > Import-Export",
    "description": "Bundle a .blend file with the Blenderplayer",
    "warning": "",
    "wiki_url": "http://wiki.blender.org/index.php/Extensions:2.6/Py/"
                "Scripts/Game_Engine/Save_As_Runtime",
    "category": "Import-Export",
}

import bpy
import os
import sys
import site
import shutil
import tempfile
import stat
import subprocess
from bpy.props import StringProperty, BoolProperty


def _get_version_string():
    return f"{bpy.app.version[0]}.{bpy.app.version[1]}"


def _ensure_dir_writable(path):
    if (
        os.path.isdir(path)
        and not os.path.islink(path)
        and not os.access(path, os.R_OK | os.W_OK | os.X_OK)
    ):
        os.chmod(path, os.stat(path).st_mode | stat.S_IRWXU)


def _ensure_tree_writable(path):
    if os.path.islink(path) or not os.path.isdir(path):
        return
    _ensure_dir_writable(path)
    try:
        with os.scandir(path) as it:
            for entry in it:
                if entry.is_dir(follow_symlinks=False):
                    _ensure_tree_writable(entry.path)
    except OSError:
        pass


def _unlink_force(path):
    if os.path.islink(path):
        os.unlink(path)
        return
    if os.path.lexists(path) and not os.path.isdir(path) and not os.access(path, os.W_OK):
        os.chmod(path, stat.S_IWUSR | stat.S_IRUSR)
    os.unlink(path)


def _prepare_rmtree(path):
    _ensure_tree_writable(path)


def _is_same_nonlink_path(src, dst):
    if os.path.lexists(src) and os.path.lexists(dst):
        src_abs = os.path.abspath(src)
        dst_abs = os.path.abspath(dst)
        src_canon = os.path.join(
            os.path.realpath(os.path.dirname(src_abs)),
            os.path.basename(src_abs),
        )
        dst_canon = os.path.join(
            os.path.realpath(os.path.dirname(dst_abs)),
            os.path.basename(dst_abs),
        )
        if os.path.normcase(src_canon) == os.path.normcase(dst_canon):
            return True
        src_lstat = os.lstat(src)
        dst_lstat = os.lstat(dst)
        if src_lstat.st_ino != 0 and os.path.samestat(src_lstat, dst_lstat):
            return True
    if not os.path.islink(dst) and os.path.exists(src) and os.path.lexists(dst):
        src_stat = os.stat(src)
        dst_stat = os.stat(dst)
        if src_stat.st_ino != 0 and os.path.samestat(src_stat, dst_stat):
            return True
        return (
            os.path.normcase(os.path.realpath(src))
            == os.path.normcase(os.path.realpath(dst))
        )
    return False


def _copy_file_overwrite(src, dst, *, follow_symlinks=True):
    if _is_same_nonlink_path(src, dst):
        return dst
    dst_dir = os.path.dirname(dst)
    if dst_dir:
        _ensure_dir_writable(dst_dir)
    if os.path.lexists(dst):
        if os.path.islink(dst):
            os.unlink(dst)
        elif os.path.isdir(dst):
            _rmtree_force(dst)
        elif not follow_symlinks and os.path.islink(src):
            _unlink_force(dst)
        elif not os.access(dst, os.W_OK):
            os.chmod(dst, stat.S_IWUSR | stat.S_IRUSR)
    return shutil.copy2(src, dst, follow_symlinks=follow_symlinks)


def _make_copy_ignore(skip_names=(), base_ignore=None):
    def _ignore(directory, contents):
        ignored = set(base_ignore(directory, contents)) if base_ignore else set()
        for name in contents:
            if name in skip_names:
                ignored.add(name)
                continue
            item_path = os.path.join(directory, name)
            if os.path.islink(item_path) and not os.path.exists(item_path):
                ignored.add(name)
        return ignored

    return _ignore


def _prepare_tree_merge(src, dst, symlinks=False, ignore=None):
    if not os.path.isdir(dst) or os.path.islink(dst):
        return
    for root, dirs, files in os.walk(src, followlinks=not symlinks):
        rel = os.path.relpath(root, src)
        dst_root = dst if rel == "." else os.path.join(dst, rel)
        ignored = set()
        if ignore:
            try:
                names = os.listdir(root)
            except OSError:
                continue
            ignored = set(ignore(root, names))
            dirs[:] = [d for d in dirs if d not in ignored]
        for d in list(dirs):
            src_sub = os.path.join(root, d)
            dst_sub = os.path.join(dst_root, d)
            if symlinks and os.path.islink(src_sub):
                if os.path.lexists(dst_sub):
                    if os.path.islink(dst_sub) or not os.path.isdir(dst_sub):
                        _unlink_force(dst_sub)
                    else:
                        _rmtree_force(dst_sub)
                dirs.remove(d)
            elif os.path.lexists(dst_sub) and (
                os.path.islink(dst_sub) or not os.path.isdir(dst_sub)
            ):
                _unlink_force(dst_sub)
        if symlinks:
            for f in files:
                if f in ignored:
                    continue
                src_file = os.path.join(root, f)
                dst_file = os.path.join(dst_root, f)
                if os.path.islink(src_file) and os.path.lexists(dst_file):
                    if os.path.islink(dst_file) or not os.path.isdir(dst_file):
                        _unlink_force(dst_file)
                    else:
                        _rmtree_force(dst_file)


def _ensure_parent_dir(path):
    parent = os.path.dirname(path)
    if not parent or parent == path:
        return
    if os.path.lexists(parent) and not os.path.isdir(parent):
        _ensure_parent_dir(parent)
        _unlink_force(parent)
    elif not os.path.exists(parent):
        _ensure_parent_dir(parent)
    if not os.path.isdir(parent):
        os.makedirs(parent, exist_ok=True)
    _ensure_dir_writable(parent)


def _prepare_output_parent_dir(parent_dir, report):
    if not parent_dir:
        return True
    if os.path.lexists(parent_dir) and not os.path.isdir(parent_dir):
        report({'ERROR'}, "Output parent path is not a directory! Runtime not saved")
        return False
    try:
        os.makedirs(parent_dir, exist_ok=True)
        _ensure_dir_writable(parent_dir)
    except OSError as ex:
        report({'ERROR'}, "Output parent path is invalid (%s)! Runtime not saved" % ex)
        return False
    return True


def _copy_tree_if_exists(src, dst, symlinks=False, ignore=None):
    if os.path.isdir(src):
        if _is_same_nonlink_path(src, dst):
            return
        _ensure_parent_dir(dst)
        effective_ignore = _make_copy_ignore(base_ignore=ignore)
        if os.path.islink(dst) or (os.path.lexists(dst) and not os.path.isdir(dst)):
            _unlink_force(dst)
        elif os.path.isdir(dst):
            _ensure_tree_writable(dst)
            _prepare_tree_merge(src, dst, symlinks=symlinks, ignore=effective_ignore)
        shutil.copytree(
            src,
            dst,
            symlinks=symlinks,
            ignore=effective_ignore,
            copy_function=_copy_file_overwrite,
            dirs_exist_ok=True,
        )
        _ensure_tree_writable(dst)


def _rmtree_force(path):
    if os.path.islink(path):
        os.unlink(path)
        return
    _prepare_rmtree(path)

    def _handle_readonly(func, p, _exc):
        parent = os.path.dirname(p)
        if (
            parent
            and os.path.isdir(parent)
            and not os.path.islink(parent)
            and not os.access(parent, os.W_OK | os.X_OK)
        ):
            os.chmod(parent, stat.S_IRWXU)
        if os.path.islink(p):
            os.unlink(p)
            return
        if os.path.isdir(p):
            os.chmod(p, stat.S_IRWXU)
        elif os.path.lexists(p):
            os.chmod(p, stat.S_IWUSR | stat.S_IRUSR)
        func(p)

    if sys.version_info >= (3, 12):
        shutil.rmtree(path, onexc=_handle_readonly)
    else:
        shutil.rmtree(path, onerror=_handle_readonly)


def _copy_site_packages_dir(src_sp, dst_sp, overwrite_lib):
    if not src_sp or not os.path.isdir(src_sp) or _is_same_nonlink_path(src_sp, dst_sp):
        return

    _ensure_parent_dir(dst_sp)
    if os.path.islink(dst_sp) or (os.path.lexists(dst_sp) and not os.path.isdir(dst_sp)):
        _unlink_force(dst_sp)
    if not os.path.isdir(dst_sp):
        os.makedirs(dst_sp, exist_ok=True)
    _ensure_dir_writable(dst_sp)
    for item in os.listdir(src_sp):
        if item in ('__pycache__', '.git'):
            continue
        src_item = os.path.join(src_sp, item)
        if os.path.islink(src_item) and not os.path.exists(src_item):
            continue
        dst_item = os.path.join(dst_sp, item)
        if overwrite_lib or not os.path.exists(dst_item):
            if os.path.isdir(src_item):
                if os.path.lexists(dst_item) and (
                    os.path.islink(dst_item) or not os.path.isdir(dst_item)
                ):
                    _unlink_force(dst_item)
                elif os.path.isdir(dst_item):
                    _rmtree_force(dst_item)
                shutil.copytree(
                    src_item,
                    dst_item,
                    ignore=_make_copy_ignore(("__pycache__", ".git")),
                    copy_function=_copy_file_overwrite,
                    dirs_exist_ok=True,
                )
                _ensure_tree_writable(dst_item)
            else:
                _copy_file_overwrite(src_item, dst_item)


def _copy_userpref(base_dir):
    print("Copying userpref.blend so addons can be used...", end=" ")
    user_path = bpy.utils.resource_path('USER')
    user_config_path = os.path.join(user_path, "config") if user_path else ""
    user_config_userpref_path = (
        os.path.join(user_config_path, "userpref.blend") if user_config_path else ""
    )
    if not user_config_userpref_path or not os.path.isfile(user_config_userpref_path):
        print("skipped (no user preferences saved yet, the player will use factory defaults)")
        return
    _ensure_dir_writable(base_dir)
    portable_dir = os.path.join(base_dir, "portable")
    if os.path.lexists(portable_dir) and (
        os.path.islink(portable_dir) or not os.path.isdir(portable_dir)
    ):
        _unlink_force(portable_dir)
    elif os.path.isdir(portable_dir):
        _ensure_dir_writable(portable_dir)
    runtime_config_folder_path = os.path.join(portable_dir, "config")
    if os.path.lexists(runtime_config_folder_path) and (
        os.path.islink(runtime_config_folder_path)
        or not os.path.isdir(runtime_config_folder_path)
    ):
        _unlink_force(runtime_config_folder_path)
    os.makedirs(runtime_config_folder_path, exist_ok=True)
    _ensure_dir_writable(runtime_config_folder_path)
    _copy_file_overwrite(
        user_config_userpref_path,
        os.path.join(runtime_config_folder_path, "userpref.blend"),
    )
    print("done")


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


def CopyPythonLibs(dst, overwrite_lib, report=print):
    import platform

    # use python module to find python's libpath
    src = os.path.dirname(platform.__file__)

    # dst points to lib/, but src points to current python's library path, eg:
    #  '/usr/lib/python3.2' vs '/usr/lib'
    # append python's library dir name to destination, so only python's
    # libraries would be copied
    if os.name == 'posix':
        dst = os.path.join(dst, os.path.basename(src))

    if os.path.isdir(src):
        if _is_same_nonlink_path(src, dst):
            return
        _ensure_parent_dir(dst)
        write = False
        if os.path.lexists(dst):
            if os.path.islink(dst) or not os.path.isdir(dst):
                _unlink_force(dst)
                write = True
            elif overwrite_lib:
                _rmtree_force(dst)
                write = True
        else:
            write = True
        if write:
            shutil.copytree(
                src,
                dst,
                ignore=_make_copy_ignore(("__pycache__", ".git")),
                copy_function=_copy_file_overwrite,
            )
        _ensure_tree_writable(dst)
        if not write:
            _copy_site_packages_dir(
                os.path.join(src, "site-packages"),
                os.path.join(dst, "site-packages"),
                overwrite_lib,
            )
        # Also include user-installed packages when user site-packages is active
        user_sp = site.getusersitepackages()
        if isinstance(user_sp, str) and (site.ENABLE_USER_SITE or user_sp in sys.path):
            _copy_site_packages_dir(user_sp, os.path.join(dst, "site-packages"), overwrite_lib)
    else:
        report({'WARNING'}, "Python not found in %r, skipping python copy" % src)


def WriteAppleRuntime(
    player_path,
    output_path,
    copy_python,
    overwrite_lib,
    copy_logic_nodes=True,
    report=print,
    copy_scripts=False,
):
    import platform

    if not isinstance(output_path, str) or not output_path.strip():
        report({'ERROR'}, "Invalid output path! Runtime not saved")
        return False

    if not isinstance(player_path, str) or not player_path.strip():
        report({'ERROR'}, "The player could not be found! Runtime not saved")
        return False

    if (
        player_path.lstrip().startswith("//")
        or output_path.lstrip().startswith("//")
    ) and not bpy.data.filepath:
        report(
            {'ERROR'},
            "Save the .blend file before using relative '//' paths! Runtime not saved",
        )
        return False

    player_path = os.path.normpath(os.path.abspath(bpy.path.abspath(player_path.strip())))
    output_path = os.path.normpath(os.path.abspath(bpy.path.abspath(output_path.strip())))

    # Enforce the extension
    if not output_path.lower().endswith('.app'):
        output_path += '.app'

    real_out = os.path.normcase(os.path.realpath(output_path))
    real_player = os.path.normcase(os.path.realpath(player_path))
    try:
        common_apple = os.path.commonpath([real_out, real_player])
    except ValueError:
        common_apple = ""
    if common_apple in (real_out, real_player):
        report({'ERROR'}, "Output path cannot overlap with player path! Runtime not saved")
        return False

    if not os.path.isdir(player_path):
        report({'ERROR'}, "The player could not be found! Runtime not saved")
        return False

    output_parent = os.path.dirname(output_path)
    if not _prepare_output_parent_dir(output_parent, report):
        return False
    staging_dir = tempfile.mkdtemp(dir=output_parent or None, prefix=".tmp_app_")
    try:
        staging_output = os.path.join(staging_dir, os.path.basename(output_path))

        # Preserve bundle symlinks on macOS
        shutil.copytree(player_path, staging_output, symlinks=True)
        _ensure_tree_writable(staging_output)

        resources_dir = os.path.join(staging_output, "Contents", "Resources")
        os.makedirs(resources_dir, exist_ok=True)
        _ensure_dir_writable(resources_dir)
        game_blend = os.path.join(resources_dir, "game.blend")
        if os.path.lexists(game_blend):
            if os.path.islink(game_blend) or not os.path.isdir(game_blend):
                _unlink_force(game_blend)
            else:
                _rmtree_force(game_blend)
        bpy.ops.wm.save_as_mainfile(
            filepath=game_blend,
            relative_remap=False,
            compress=False,
            copy=True,
        )

        # Blenderplayer.app may miss packages installed into Blender.app (such as uplogic)
        if copy_python and sys.platform == "darwin":
            version_string = _get_version_string()
            dst_sp = _find_apple_site_packages(resources_dir, version_string)
            src_sp = os.path.join(os.path.dirname(platform.__file__), "site-packages")
            _copy_site_packages_dir(src_sp, dst_sp, overwrite_lib)
            user_sp = site.getusersitepackages()
            if isinstance(user_sp, str) and (site.ENABLE_USER_SITE or user_sp in sys.path):
                _copy_site_packages_dir(user_sp, dst_sp, overwrite_lib)

        if copy_logic_nodes and bpy.data.filepath:
            blend_directory = os.path.dirname(bpy.data.filepath)
            _copy_tree_if_exists(
                os.path.join(blend_directory, "bgelogic"),
                os.path.join(resources_dir, "bgelogic"),
                ignore=shutil.ignore_patterns("__pycache__", ".git"),
            )
        if copy_scripts or copy_logic_nodes:
            _copy_userpref(resources_dir)

        if os.path.lexists(output_path):
            if os.path.islink(output_path) or not os.path.isdir(output_path):
                _unlink_force(output_path)
            else:
                _rmtree_force(output_path)
        os.replace(staging_output, output_path)
    finally:
        if os.path.lexists(staging_dir):
            try:
                _rmtree_force(staging_dir)
            except OSError:
                shutil.rmtree(staging_dir, ignore_errors=True)

    return True


def WriteRuntime(
    player_path,
    output_path,
    new_icon_path,
    copy_python,
    overwrite_lib,
    copy_dlls,
    copy_libs,
    copy_scripts,
    copy_datafiles,
    copy_modules,
    copy_logic_nodes,
    report=print,
):
    import struct

    if not isinstance(output_path, str) or not output_path.strip():
        report({'ERROR'}, "Invalid output path! Runtime not saved")
        return False

    if not isinstance(player_path, str) or not player_path.strip():
        report({'ERROR'}, "The player could not be found! Runtime not saved")
        return False

    if (
        player_path.lstrip().startswith("//")
        or output_path.lstrip().startswith("//")
    ) and not bpy.data.filepath:
        report(
            {'ERROR'},
            "Save the .blend file before using relative '//' paths! Runtime not saved",
        )
        return False

    player_path = bpy.path.abspath(player_path.strip())
    output_path = bpy.path.abspath(output_path.strip())

    player_path = os.path.normpath(os.path.abspath(player_path))
    output_path = os.path.normpath(os.path.abspath(output_path))

    # Check the paths
    is_apple = player_path.lower().endswith('.app')
    if (is_apple and not os.path.isdir(player_path)) or (
        not is_apple and not os.path.isfile(player_path)
    ):
        report({'ERROR'}, "The player could not be found! Runtime not saved")
        return False

    if is_apple:
        if not output_path.lower().endswith('.app'):
            output_path += '.app'
    elif player_path.lower().endswith('.exe') and not output_path.lower().endswith('.exe'):
        output_path += '.exe'

    real_out = os.path.normcase(os.path.realpath(output_path))
    real_player = os.path.normcase(os.path.realpath(player_path))
    if real_out == real_player:
        report({'ERROR'}, "Output path cannot be the same as player path! Runtime not saved")
        return False

    if not is_apple and os.path.isdir(output_path):
        report({'ERROR'}, "Output path is a directory! Runtime not saved")
        return False

    # Check if we're bundling a .app
    if is_apple:
        return WriteAppleRuntime(
            player_path,
            output_path,
            copy_python,
            overwrite_lib,
            copy_logic_nodes,
            report,
            copy_scripts,
        )

    # Setup main folders
    blender_dir = os.path.dirname(bpy.app.binary_path)
    runtime_dir = os.path.dirname(output_path)
    if not _prepare_output_parent_dir(runtime_dir, report):
        return False

    version_string = _get_version_string()

    # Create temporal directory
    tempdir = tempfile.mkdtemp()
    try:
        player_path_temp = player_path

        # Change the icon for Windows
        icon_input = new_icon_path.strip() if isinstance(new_icon_path, str) else ""
        if icon_input and output_path.lower().endswith(".exe"):
            if icon_input.startswith("//") and not bpy.data.filepath:
                report(
                    {'WARNING'},
                    "Save the .blend file before using relative '//' icon path, "
                    "skipping icon update",
                )
                resolved_icon_path = ""
            else:
                resolved_icon_path = os.path.normpath(
                    os.path.abspath(bpy.path.abspath(icon_input))
                )
        else:
            resolved_icon_path = ""
        if resolved_icon_path:
            rcedit_folder = os.path.join(version_string, "rceditcustom")
            rcedit_path = os.path.join(blender_dir, rcedit_folder, "rcedit-x64.exe")
            if not os.path.isfile(rcedit_path):
                report(
                    {'WARNING'},
                    "rcedit-x64.exe not found in %r, skipping icon update" % rcedit_path,
                )
            elif not os.path.isfile(resolved_icon_path):
                report(
                    {'WARNING'},
                    "Icon file not found in %r, skipping icon update" % resolved_icon_path,
                )
            else:
                temp_name = os.path.basename(player_path)
                if not temp_name.lower().endswith('.exe'):
                    temp_name += '.exe'
                player_path_temp = os.path.join(tempdir, temp_name)
                shutil.copyfile(player_path, player_path_temp)
                try:
                    run_kwargs = {
                        "capture_output": True,
                        "text": True,
                        "errors": "replace",
                    }
                    if sys.platform == "win32" and hasattr(subprocess, "CREATE_NO_WINDOW"):
                        run_kwargs["creationflags"] = subprocess.CREATE_NO_WINDOW
                    result = subprocess.run(
                        [rcedit_path, player_path_temp, "--set-icon", resolved_icon_path],
                        **run_kwargs,
                    )
                except OSError as ex:
                    report({'WARNING'}, "Failed to run rcedit: %s" % ex)
                    player_path_temp = player_path
                else:
                    if result.returncode != 0:
                        err = (result.stderr or result.stdout or "").strip()
                        msg = err or ("exit code %d" % result.returncode)
                        report({'WARNING'}, "Failed to apply icon with rcedit: %s" % msg)
                        player_path_temp = player_path

        # Get the player's binary and the offset for the blend
        with open(player_path_temp, 'rb') as file:
            player_d = file.read()
            offset = len(player_d)

        # Create a tmp blend file (Blenderplayer doesn't like compressed blends)
        blend_name = bpy.path.clean_name(os.path.basename(output_path)) + ".blend"
        blend_path = os.path.join(tempdir, blend_name)
        bpy.ops.wm.save_as_mainfile(filepath=blend_path,
                                    relative_remap=False,
                                    compress=False,
                                    copy=True,
                                    )

        # Get the blend data
        with open(blend_path, 'rb') as blend_file:
            blend_d = blend_file.read()
    finally:
        if os.path.lexists(tempdir):
            try:
                _rmtree_force(tempdir)
            except OSError:
                shutil.rmtree(tempdir, ignore_errors=True)

    # Write the player and blend data to the new runtime
    print("Writing runtime...", end=" ")
    if os.path.lexists(output_path):
        if os.path.islink(output_path):
            os.unlink(output_path)
        elif not os.access(output_path, os.W_OK):
            os.chmod(output_path, stat.S_IWUSR | stat.S_IRUSR)
    with open(output_path, 'wb') as output:
        output.write(player_d)
        output.write(blend_d)

        # Store the offset (an int is 4 bytes, so we split it up into 4 bytes and save it)
        output.write(struct.pack('B', (offset >> 24) & 0xFF))
        output.write(struct.pack('B', (offset >> 16) & 0xFF))
        output.write(struct.pack('B', (offset >> 8) & 0xFF))
        output.write(struct.pack('B', (offset >> 0) & 0xFF))

        # Stuff for the runtime
        output.write(b'BRUNTIME')

    print("done")

    # Make the runtime executable on Linux
    if os.name == 'posix':
        os.chmod(output_path, 0o755)

    if copy_python:
        print("Copying Python files...", end=" ")
        py_folder = os.path.join(version_string, "python", "lib")
        dst = os.path.join(runtime_dir, py_folder)
        CopyPythonLibs(dst, overwrite_lib, report)
        py_folder = os.path.join(version_string, "python", "bin")
        src = os.path.join(blender_dir, py_folder)
        dst = os.path.join(runtime_dir, py_folder)
        _copy_tree_if_exists(src, dst)
        if output_path.lower().endswith('.exe'):
            py_folder = os.path.join(version_string, "python", "DLLs")
            src = os.path.join(blender_dir, py_folder)
            dst = os.path.join(runtime_dir, py_folder)
            _copy_tree_if_exists(src, dst)
        print("done")

    # Copy DLLs
    if copy_dlls:
        print("Copying DLLs...", end=" ")
        # Dlls at executable level
        for file in os.listdir(blender_dir):
            if not file.lower().endswith(".dll"):
                continue
            src = os.path.join(blender_dir, file)
            if not os.path.isfile(src):
                continue
            dst = os.path.join(runtime_dir, file)
            _copy_file_overwrite(src, dst)
        # blender.crt DLLs
        src = os.path.join(blender_dir, "blender.crt")
        dst = os.path.join(runtime_dir, "blender.crt")
        _copy_tree_if_exists(src, dst)
        # blender.shared DLLs
        src = os.path.join(blender_dir, "blender.shared")
        dst = os.path.join(runtime_dir, "blender.shared")
        _copy_tree_if_exists(src, dst)
        print("done")

    # Copy linux shared libs
    if copy_libs:
        print("Copying shared libs...", end=" ")
        src = os.path.join(blender_dir, "lib")
        dst = os.path.join(runtime_dir, "lib")
        _copy_tree_if_exists(src, dst)
        print("done")

    # Copy Scripts folder (also copy this folder when logic nodes option is selected)
    if copy_scripts or copy_logic_nodes:
        print("Copying scripts and modules...", end=" ")
        scripts_folder = os.path.join(version_string, "scripts")
        src = os.path.join(blender_dir, scripts_folder)
        dst = os.path.join(runtime_dir, scripts_folder)
        _copy_tree_if_exists(src, dst, ignore=shutil.ignore_patterns("__pycache__", ".git"))
        print("done")
        _copy_userpref(runtime_dir)

    # Copy logic nodes game folder
    if copy_logic_nodes:
        print("Copying logic nodes game folder...", end=" ")
        if bpy.data.filepath:
            blend_directory = os.path.dirname(bpy.data.filepath)
            src = os.path.join(blend_directory, "bgelogic")
            dst = os.path.join(runtime_dir, "bgelogic")
            _copy_tree_if_exists(src, dst, ignore=shutil.ignore_patterns("__pycache__", ".git"))
        print("done")

    # Copy datafiles folder
    if copy_datafiles:
        print("Copying datafiles...", end=" ")
        for subdir in ("gamecontroller", "colormanagement", "fonts", "studiolights"):
            datafiles_folder = os.path.join(version_string, "datafiles", subdir)
            src = os.path.join(blender_dir, datafiles_folder)
            dst = os.path.join(runtime_dir, datafiles_folder)
            _copy_tree_if_exists(src, dst)
        print("done")

    # Copy modules folder (to have bpy working)
    if copy_modules and not (copy_scripts or copy_logic_nodes):
        print("Copying modules...", end=" ")
        modules_folder = os.path.join(version_string, "scripts", "modules")
        src = os.path.join(blender_dir, modules_folder)
        dst = os.path.join(runtime_dir, modules_folder)
        _copy_tree_if_exists(src, dst, ignore=shutil.ignore_patterns("__pycache__", ".git"))
        print("done")

    # Copy license folder
    print("Copying UPBGE license folder...", end=" ")
    src = os.path.join(blender_dir, "license")
    dst = os.path.join(runtime_dir, "engine.license")
    _copy_tree_if_exists(src, dst)
    print("done")
    return True


class SaveAsRuntime(bpy.types.Operator):
    bl_idname = "wm.save_as_runtime"
    bl_label = "Save As Game Engine Runtime"
    bl_options = {'REGISTER'}

    if sys.platform == 'darwin':
        blender_bin_dir = os.path.dirname(
            os.path.dirname(os.path.dirname(os.path.dirname(bpy.app.binary_path)))
        )
        ext = '.app'
        blenderplayer_name = 'Blenderplayer'
    else:
        blender_bin_path = bpy.app.binary_path
        blender_bin_dir = os.path.dirname(blender_bin_path)
        ext = os.path.splitext(blender_bin_path)[-1].lower()
        blenderplayer_name = 'blenderplayer'

    default_player_path = os.path.join(blender_bin_dir, blenderplayer_name + ext)
    player_path: StringProperty(
            name="Player Path",
            description="The path to the player to use",
            default=default_player_path,
            subtype='FILE_PATH',
            )
    filepath: StringProperty(
            subtype='FILE_PATH',
            )
    copy_python: BoolProperty(
            name="Copy Python",
            description="Copy bundle Python with the runtime",
            default=True,
            )
    overwrite_lib: BoolProperty(
            name="Overwrite 'lib' folder",
            description="Overwrites the lib folder (if one exists) with the bundled Python lib folder",
            default=False,
            )
    copy_scripts: BoolProperty(
            name="Copy Scripts folder",
            description="Copy bundle Scripts folder with the runtime",
            default=False,
            )
    copy_datafiles: BoolProperty(
            name="Copy Datafiles folder",
            description="Copy bundle datafiles folder with the runtime",
            default=True,
            )
    copy_modules: BoolProperty(
            name="Copy Script>Modules folder",
            description="Copy bundle modules folder with the runtime",
            default=True,
            )
    copy_logic_nodes: BoolProperty(
            name="Copy Logic Nodes game folder",
            description="Copy Logic Nodes game with the runtime",
            default=True,
            )

    # Only Windows has dlls to copy or can modify icon
    if ext == '.exe':
        copy_dlls: BoolProperty(
                name="Copy DLLs",
                description="Copy all needed DLLs with the runtime",
                default=True,
                )
        new_icon_path: StringProperty(
                name="New Icon Path",
                description="The path to the new icon for player to use",
                default="",
                subtype='FILE_PATH',
                )
    else:
        copy_dlls = False
        new_icon_path = ""

    # Only Linux has lib folder
    if os.name == 'posix' and sys.platform != 'darwin':
        copy_libs: BoolProperty(
                name="Copy shared libs",
                description="Copy all the needed executable shared libs with the runtime",
                default=True,
                )
    else:
        copy_libs = False

    def execute(self, context):
        import time
        start_time = time.time()
        print("Saving runtime to %r" % self.filepath)
        ok = WriteRuntime(self.player_path,
                          self.filepath,
                          self.new_icon_path,
                          self.copy_python,
                          self.overwrite_lib,
                          self.copy_dlls,
                          self.copy_libs,
                          self.copy_scripts,
                          self.copy_datafiles,
                          self.copy_modules,
                          self.copy_logic_nodes,
                          self.report,
                          )
        print("Finished in %.4fs" % (time.time() - start_time))
        return {'FINISHED'} if ok else {'CANCELLED'}

    def invoke(self, context, event):
        if not self.filepath:
            if sys.platform == 'darwin':
                ext = '.app'
            else:
                ext = os.path.splitext(bpy.app.binary_path)[-1].lower()
            if bpy.data.filepath:
                self.filepath = os.path.splitext(bpy.data.filepath)[0] + ext
            else:
                self.filepath = "untitled" + ext

        wm = context.window_manager
        wm.fileselect_add(self)
        return {'RUNNING_MODAL'}


def menu_func_export(self, context):
    self.layout.operator(SaveAsRuntime.bl_idname, text="Save as game runtime")


classes = (
    SaveAsRuntime,
)


def register():
    for cls in classes:
        bpy.utils.register_class(cls)

    bpy.types.TOPBAR_MT_file_export.append(menu_func_export)


def unregister():
    bpy.types.TOPBAR_MT_file_export.remove(menu_func_export)

    for cls in classes:
        bpy.utils.unregister_class(cls)


if __name__ == "__main__":
    register()
