# SPDX-FileCopyrightText: 2026 UPBGE Developers
#
# SPDX-License-Identifier: GPL-2.0-or-later

add_library(extern_tinybvh INTERFACE)
target_include_directories(extern_tinybvh SYSTEM INTERFACE ".")
add_library(bf::extern::tinybvh ALIAS extern_tinybvh)
