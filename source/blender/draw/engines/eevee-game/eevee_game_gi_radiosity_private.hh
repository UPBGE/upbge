/* SPDX-FileCopyrightText: 2026 UPBGE Developers
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee_game
 *
 * Baked radiosity data shared by the bake and the runtime, plus the flat blob format.
 * Every array is a plain POD vector so serialization is a sequence of memcpy.
 */

#pragma once

#include <cmath>
#include <cstring>

#include "eevee_game_gi_radiosity.hh"

namespace blender::eevee_game::gi {

struct alignas(16) float4 {
  float x, y, z, w;
};

/* Shadow-ray origins kept per patch for the runtime visibility cache. */
constexpr uint32_t PATCH_SAMPLES = 4;
/* Probes per brick edge. Bricks overlap by one probe plane so hardware trilinear
 * filtering inside a brick never needs a neighbor brick. */
constexpr uint32_t BRICK_PROBES = 4;
constexpr uint32_t BRICK_CELLS = BRICK_PROBES - 1;
constexpr uint32_t EMPTY_BRICK = 0xFFFFFFFFu;
/* Indirection texel of an active brick: [faces : 6 | slot : 26]. Face bit k (-x +x -y +y
 * -z +z) marks a face whose neighbor brick is empty: the shader fades to the coarse grid
 * toward that face so leaving baked space never pops. */
constexpr uint32_t BRICK_SLOT_BITS = 26;
constexpr uint32_t BRICK_SLOT_MASK = (1u << BRICK_SLOT_BITS) - 1u;
/* Probe texel targets: bit 31 set = coarse grid texture, clear = brick atlas. */
constexpr uint32_t TEXEL_COARSE_BIT = 1u << 31;

/* Patch link: [src : 22 | count : 10]. Up to 4M patches and 1023 rays per patch. */
constexpr uint32_t LINK_COUNT_BITS = 10;
constexpr uint32_t LINK_COUNT_MASK = (1u << LINK_COUNT_BITS) - 1u;
constexpr uint32_t LINK_MAX_SRC = (1u << (32 - LINK_COUNT_BITS)) - 1u;
static inline uint32_t link_pack(uint32_t src, uint32_t count)
{
  return (src << LINK_COUNT_BITS) | count;
}

/* Real SH basis, band 0 and 1, order (x, y, z) for band 1. */
constexpr float SH_Y0 = 0.282094792f;
constexpr float SH_Y1 = 0.488602512f;
constexpr float PI = 3.14159265358979f;

/**
 * Probe-to-patch link, 8 bytes. `count` rays of the probe hit patch `src`, `dir` is the
 * mean of their directions (snorm8, length <= 1). Transfer to radiance SH:
 *   w = count * probe_ray_weight * (Y0, Y1 * dir),  c += w * B_src.
 * Storing the mean direction instead of a float4 weight is exact for L1 (the sum of
 * Y1(w) over rays is Y1 of the summed directions) and cuts bandwidth 2.5x.
 */
struct ProbeLink {
  uint32_t src;
  int8_t dir[3];
  uint8_t count;
};
static_assert(sizeof(ProbeLink) == 8);

/* Scalars stored after the grid in the blob. */
struct BlobScalars {
  float probe_ray_weight = 0.0f; /* 4 / M: (4 pi / M) quadrature with the 1/pi of B/pi. */
  uint32_t valid_probe_count = 0;
  float patch_inv_cell = 0.0f;   /* Patch key quantization, passed bit-exact to the shader. */
  float patch_inv_plane = 0.0f;
  uint32_t group_count = 0;
};

/**
 * Patch key: [dir:4 | z:20 | y:20 | x:20] (cells biased by 2^19), split in two uint32 for
 * the GPU. dir = 2 * dominant axis + (normal negative). Bit 63 is never set, so a slot with
 * hi == 0xFFFFFFFF is empty.
 */
constexpr uint32_t PATCH_HASH_EMPTY = 0xFFFFFFFFu;

/* Hash shared with GLSL (eevee_game_gi_radiosity_lib.glsl): 32-bit integer ops only so both
 * sides agree bit for bit. */
static inline uint32_t patch_key_hash(uint32_t lo, uint32_t hi)
{
  uint32_t h = lo * 0x9E3779B1u ^ (hi + 0x7F4A7C15u) * 0x85EBCA77u;
  h ^= h >> 16;
  h *= 0x7FEB352Du;
  h ^= h >> 15;
  return h;
}

struct RadiosityData {
  /* Static geometry for runtime shadow rays (indexed, tinybvh wants 16-byte vertices). */
  std::vector<float4> vertices;
  std::vector<uint32_t> indices;

  /* Patches, Morton ordered so that links touch nearby memory. */
  std::vector<float4> patch_pos_area; /* xyz center, w area. */
  std::vector<uint64_t> patch_key;    /* Key of the cell the patch was built from. */
  std::vector<uint16_t> patch_group;  /* 0 = static, g = occluder group g. */
  std::vector<uint16_t> tri_group;
  std::vector<float4> patch_normal;
  std::vector<float4> patch_albedo;
  std::vector<float4> patch_emission;
  /* Escaped-ray SH: S_i = dot(patch_sky_i, sky_c) is the sky irradiance of patch i. */
  std::vector<float4> patch_sky;
  /* PATCH_SAMPLES ray origins per patch, already pushed off the surface. */
  std::vector<float4> patch_samples;

  /* Patch-to-patch form factors, CSR by receiver. Packed link (see link_pack):
   * F_ij = count * patch_link_scale[i]. Lossless: the bake only produces whole ray counts
   * times one per-receiver factor (energy renormalization / R). */
  std::vector<uint32_t> link_offset;
  std::vector<uint32_t> link;
  std::vector<float> patch_link_scale;

  /* Probes. */
  ProbeGridInfo grid;
  std::vector<uint32_t> brick_indirection;
  /* Probes [0, valid_probe_count) gather; the rest are buried inside geometry and take
   * the average of their valid neighbors' results (no links of their own). */
  BlobScalars scalars;
  /* Probe transfer, CSR by probe (rows only for valid probes, empty for buried ones). */
  std::vector<uint32_t> probe_link_offset;
  std::vector<ProbeLink> probe_link;
  /* Valid neighbors of each buried probe, CSR indexed by (probe - valid_probe_count). */
  std::vector<uint32_t> buried_nb_offset;
  std::vector<uint32_t> buried_nb;
  /* Symmetric 4x4 sky transfer per probe, 10 floats: 00 01 02 03 11 12 13 22 23 33. */
  std::vector<float> probe_sky;
  /* Occluder groups: open-state rows, sorted by receiver. A receiver has one row per group
   * it sees; the runtime blends row and base by the group's openness. */
  std::vector<uint32_t> alt_patch_recv;
  std::vector<uint16_t> alt_patch_group;
  std::vector<uint32_t> alt_patch_link_offset; /* CSR into alt_link. */
  std::vector<uint32_t> alt_link;
  std::vector<float> alt_patch_scale;
  std::vector<float4> alt_patch_sky;
  /* Probe open-state rows are differences to the base row: only the rays whose first hit
   * changes when the group is removed. List 2r of row r = links to subtract (rays that hit
   * the group), list 2r + 1 = links to add (where those rays land instead), and a sky
   * transfer delta. open = base + added - removed. */
  std::vector<uint32_t> alt_probe_recv;
  std::vector<uint16_t> alt_probe_group;
  std::vector<uint32_t> alt_probe_link_offset; /* CSR into alt_probe_link, 2 lists per row. */
  std::vector<ProbeLink> alt_probe_link;
  std::vector<float> alt_probe_sky;            /* 10 per row (delta). */

  /* Texels written by each probe: up to 8 atlas texels (shared brick planes) plus one
   * coarse texel when the probe sits on the coarse lattice (fine grid index % 3 == 0).
   * The coarse grid is dense: (brick_grid + 1)^3 probes, one per brick corner. */
  std::vector<uint32_t> probe_texel_offset;
  std::vector<uint32_t> probe_texel;

  uint32_t patch_count() const
  {
    return uint32_t(patch_pos_area.size());
  }
  uint32_t probe_count() const
  {
    return probe_link_offset.empty() ? 0u : uint32_t(probe_link_offset.size() - 1);
  }
};

/* Blob: header, then each array as (uint64 count, raw bytes), then FNV-1a of everything
 * before it. Little endian only; all supported targets are. */
bool radiosity_serialize(const RadiosityData &data, std::vector<uint8_t> &r_blob);
bool radiosity_deserialize(const uint8_t *blob, size_t size, RadiosityData &r_data);

}  // namespace blender::eevee_game::gi
