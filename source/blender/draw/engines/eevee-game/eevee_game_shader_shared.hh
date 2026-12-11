/* SPDX-FileCopyrightText: 2024 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * Structures shared between C++ and GLSL.
 *
 * Anything a shader reads from a buffer has to be declared here and nowhere
 * else, so both sides compile the same layout. Only add data that actually
 * crosses to the GPU; CPU-only bookkeeping stays in the module headers.
 */

#pragma once

#include "GPU_shader_shared_utils.hh"
#include "eevee_game_shader_defines.hh"

#ifndef GPU_SHADER
namespace blender::eevee_game {
#endif

/* GameLightData::type. Mirrors `enum class LightType` (eevee_game_defines.hh),
 * which static-asserts against these so the two cannot drift apart. */
#define LIGHT_TYPE_SUN 0u
#define LIGHT_TYPE_POINT 1u
#define LIGHT_TYPE_SPOT 2u
#define LIGHT_TYPE_AREA_RECT 3u
#define LIGHT_TYPE_AREA_ELLIPSE 4u

/* One light, 64 bytes: exactly one cache line per light in the shading loop.
 * Each float3 is followed by a scalar so the std430 layout has no implicit
 * padding and matches the C++ struct byte for byte. */
struct [[host_shared]] GameLightData {
  packed_float3 position;
  uint type;

  /** Color times power: radiant intensity (W/sr) of point, spot and area
   * lights (the latter on their axis), irradiance (W/m2) of suns. */
  packed_float3 color;
  /** Diffuse (x) and specular (y) factors of the light, half floats. */
  uint diffuse_specular;

  /** Spot, area and sun lights. */
  packed_float3 direction;
  /** Emitter radius: sphere radius, half the largest side of an area light,
   * sine of the angular radius of a sun. */
  float radius;

  /** Influence distance; the light contributes nothing beyond it. */
  float attenuation;
  /** Spot cone, half floats: 1 - cos(half angle) (x), and the width of the
   * blend band in the same unit (y). Small values stay small, so the halves
   * keep their precision on narrow cones (an inverse width would overflow). */
  uint spot_shape;
  /** Shadow atlas slot, -1 = no shadow. */
  int shadow_index;
  /** Factor of the light in volume scattering. */
  float volume_factor;
};

/* Fraction of a sun cascade's split depth over which it fades into the next
 * cascade (the last one into no shadow). Each cascade is fitted to also cover
 * the band of the previous one. */
#define SHADOW_CASCADE_BLEND 0.1f

/* One rendered shadow face: a sun cascade (four consecutive entries), a spot
 * light, or one cube face of a point light (six consecutive entries ordered
 * +X -X +Y -Y +Z -Z). GameLightData::shadow_index is the index of the first. */
struct [[host_shared]] GameShadowTileData {
  float4x4 view_proj;
  /** Atlas UV rectangle of the face: min in xy, size in zw. */
  float4 atlas_rect;
  /** 0: static atlas, 1: dynamic atlas. */
  int atlas;
  /** World size of one texel: at unit distance from the light for a
   * perspective face (2 tan(half fov) / resolution), absolute for a cascade. */
  float texel_scale;
  /** Cascades: view depth up to which this cascade is used. */
  float split_depth;
  /** Local lights: the receiver moves this far toward the light (legacy EEVEE bias). */
  float bias;

  /** The light's shadow filter, SHADOW_FILTER_*, the same in every tile of the light. */
  int soft_filter;
  /** Local lights: radius of the soft shadow's emitter disk (light radius times softness). */
  float soft_radius;
  /** Local lights: soft shadow taps, blocker search and filter. The rays of the ray traced
   * filter follow the filter taps. */
  int blocker_taps;
  int filter_taps;
};

/* GameShadowTileData::soft_filter, the values of eLightGameShadowFilter. */
#define SHADOW_FILTER_HARD 0
#define SHADOW_FILTER_SAMPLED 1
#define SHADOW_FILTER_VARIANCE 2
#define SHADOW_FILTER_RAYTRACED 3

/* Screen tiles of the light culling, in pixels of the render extent. Equal
 * to Hi-Z mip 4 texels: the farthest depth of a tile is one fetch. */
#define LIGHT_TILE_SIZE 16
#define LIGHT_TILE_HIZ_LOD 4

/* Per frame lighting constants, shared by the light culling, the deferred
 * lighting and the forward surfaces. */
struct [[host_shared]] GameLightingData {
  int light_count;
  /** 32 lights per word of the tile masks: ceil(light_count / 32). */
  int word_count;
  int2 tile_count;
  int2 render_extent;
  /** Fog of the forward surfaces: froxel slice w = log(z / near) * log_inv. */
  bool32_t use_volume;
  float volume_z_near;
  float volume_log_inv;
  /** Screen-space reflections of the forward surfaces (see RayTraceModule). */
  bool32_t use_ssr;
  int ssr_max_steps;
  float ssr_max_roughness;
  float ssr_thickness;
  /** Camera far clip distance, with volume_z_near the depth linearization of the trace. */
  float z_far;
  /** Irradiance grids loaded (VolumeProbeModule). Zero: the world lighting is read directly. */
  int volume_probe_count;
  /** Captured sphere probes in sphere_probe_buf. */
  int sphere_probe_count;
  /** Contact shadows of the local lights: ray length (0 = off) and thickness, world units. */
  float shadow_contact_distance;
  float shadow_contact_thickness;
  /** Turns the soft shadow sample disks every frame under a temporal resolve, else 0. */
  int shadow_noise_frame;
  /** Fixed shadow filter half width in taps: 1 = 3x3 ... 4 = 9x9. */
  int shadow_pcf_kernel;
  /** Warp of the EVSM moments of the variance filter. */
  float shadow_evsm_exponent;
  /** Instances of the shadow BVH of the ray traced filter, 0 = none: the lights with that filter
   * stay sampled. */
  int shadow_rt_instance_count;
  /** Layers of the local soft shadow texture (eevee_game_local_shadow_compute): the local lights
   * of a tile with a soft filter, in the order of its mask. 0 = none, the deferred pass filters
   * them itself. */
  int local_shadow_layers;
  /** Diffuse indirect light (Global Illumination on): off, indirect_diffuse() gives none. */
  bool32_t use_indirect_diffuse;
  /** Specular indirect light (Reflections on): off, indirect_specular() gives none. */
  bool32_t use_indirect_specular;
  /** A capture from another point of view (planar probes): the tile masks are the camera's, the
   * forward surfaces walk every light. */
  bool32_t capture_all_lights;
  int _pad1;
  int _pad2;
};

/* Automatic exposure (Film): histogram of log2 luminance, then the adapted exposure. */
#define EXPOSURE_LOG_MIN -14.0f
#define EXPOSURE_LOG_MAX 16.0f
/* Fractions of the counted pixels the average spans (the darkest and brightest are left out). */
#define EXPOSURE_LOW 0.1f
#define EXPOSURE_HIGH 0.9f
#define EXPOSURE_SLOT_STOPS 64
#define EXPOSURE_SLOT_LINEAR 65
#define EXPOSURE_SLOT_VALID 66
#define EXPOSURE_SLOT_TARGET 67
/* Adaptation: linear at the speed (stops per second) while farther than this from the target,
 * exponential inside it (continuous at the boundary). */
#define EXPOSURE_EXPONENTIAL_DISTANCE 1.0f
/* Seconds after the game starts during which the exposure follows the metered value at once:
 * the first frames light the scene while it loads (materials, probes, GI). */
#define EXPOSURE_WARMUP_TIME 0.5f
#define EXPOSURE_BUF_LEN 68

/* Depth of field (DepthOfField). The blur is gathered at half resolution: CoC radii in the
 * shaders are in half resolution pixels unless named otherwise. */
/* Largest CoC radius, in render resolution pixels. */
#define DOF_MAX_RADIUS 128.0f
/* Half resolution pixels per side of the CoC tiles. */
#define DOF_TILE_SIZE 8
/* Gather kernel: a center sample and up to DOF_MAX_RINGS rings of 8 * ring samples, spaced by
 * DOF_RING_SPACING pixels until the largest radius needs wider rings. */
#define DOF_MAX_RINGS 6
#define DOF_RING_SPACING 3.0f
/* Below this CoC radius (half resolution pixels) a pixel in front of the focus plane is drawn
 * as in focus, not spread over its neighbors; above twice it, fully as foreground. Pixels near
 * the focus plane are not part of a nearer foreground (the gather has a single foreground
 * layer, in no particular order). */
#define DOF_FOREGROUND_MIN 2.0f
/* Mipmaps of the half resolution color the gather reads from. */
#define DOF_SETUP_MIPS 5
/* Points of the aperture outline (blades, rotation and anamorphic ratio of the camera), evenly
 * spaced along it, with unit circumradius. */
#define DOF_SHAPE_LEN 256

/* One planar probe (PlanarProbeModule): a mirror whose reflection is rendered every frame. */
struct [[host_shared]] GamePlanarProbeData {
  /** Matrices of the reflection capture: the camera mirrored by the plane. */
  float4x4 viewmat;
  float4x4 winmat;
  /** Rows of the affine world to plane space transform: the mirror is the unit square there. */
  float4 world_to_plane_x;
  float4 world_to_plane_y;
  /** Plane normal, toward the camera. */
  packed_float3 normal;
  /** Layer of the radiance array, -1 after the last probe. */
  int layer;
};

/* One captured sphere probe (SphereProbeModule), sorted smallest influence first. */
struct [[host_shared]] GameSphereProbeData {
  /** Rows of the affine world to influence space transform: the influence shape is the unit
   * sphere or cube there. */
  float4 world_to_probe_x;
  float4 world_to_probe_y;
  float4 world_to_probe_z;
  /** Capture point. */
  packed_float3 location;
  /** Parallax volume size over the influence size. */
  float parallax_distance;
  /** Weight = saturate(influence_bias - distance * influence_scale). */
  float influence_scale;
  float influence_bias;
  /** LightProbeShape: 0 ellipsoid, 1 box. */
  int influence_shape;
  int parallax_shape;
  /** Layer of the radiance array. */
  int layer;
  int _pad0;
  int _pad1;
  int _pad2;
};

/* Participating medium that is constant inside a box, evaluated
 * analytically by the volume scatter pass instead of being voxelized. A zero
 * matrix maps every point to the box center: an unbounded medium (world). */
struct [[host_shared]] VolumeBoxData {
  /** Rows of the affine world to unit box [-1, 1]^3 transform. */
  float4 world_to_unit_x;
  float4 world_to_unit_y;
  float4 world_to_unit_z;
  /** Scattering coefficient (RGB) and Henyey-Greenstein anisotropy (A). */
  float4 scattering;
  /** Absorption coefficient (RGB). */
  float4 absorption;
  /** Emitted radiance per unit length (RGB). */
  float4 emission;
};
#define VOLUME_BOX_MAX 64

/* World lighting cube map: mip m is the radiance pre-filtered for the GGX
 * perceptual roughness m / WORLD_CUBE_LOD_MAX. */
#define WORLD_CUBE_MIP_COUNT 6
#define WORLD_CUBE_LOD_MAX 5.0f
/* Face size of the mip the diffuse spherical harmonics are projected from. */
#define WORLD_SH_RES 16

/* -------------------------------------------------------------------- */
/** \name Dynamic diffuse global illumination (DDGIModule)
 *
 * A grid of probes around the camera, each an octahedral map of the diffuse irradiance and of
 * the distance to the surfaces around it, updated with rays traced in a voxelization of the
 * scene that covers the same volume. The grid scrolls with the camera: a probe is stored at
 * its world grid index modulo the grid size, so the probes the camera leaves behind are the
 * ones reused for the probes it reaches.
 * \{ */

/* Probes of the grid: half as many vertically (Z). */
#define DDGI_GRID_SIZE_XY 32
#define DDGI_GRID_SIZE_Z 16
#define DDGI_PROBE_COUNT (DDGI_GRID_SIZE_XY * DDGI_GRID_SIZE_XY * DDGI_GRID_SIZE_Z)
/* Texels of the octahedral irradiance map of a probe, without its one texel border (the
 * visibility map: DDGI_VISIBILITY_RES). */
#define DDGI_IRRADIANCE_RES 6
#define DDGI_RAY_MAX 256
/* Rays traced per frame: the probes beyond it wait for a later frame. */
#define DDGI_FRAME_RAY_BUDGET (512 * 1024)
/* Update list entries: probe storage index, and this flag when the probe was just reused for a
 * new position (its history is discarded). */
#define DDGI_UPDATE_RESET_FLAG 0x80000000u
/* Voxels per side of an occupancy block, the empty space the trace skips at once. */
#define DDGI_VOXEL_BLOCK 4
/* Bits of a voxel's face mask: the directions its surfaces face, +X -X +Y -Y +Z -Z. */
#define DDGI_FACE_COUNT 6

struct [[host_shared]] GameDDGIData {
  /** Per cascade (DDGI_CASCADE_COUNT, finest first): xyz the world grid index of the probe at
   * the lowest corner of the grid. A probe of world index w sits at w * probe_spacing and is
   * stored at w modulo the grid size. */
  int4 grid_offset[DDGI_CASCADE_COUNT];
  /** Per cascade: x probe spacing, y voxel size, z max distance of the visibility maps (two
   * spacings), w unused. */
  float4 cascade_params[DDGI_CASCADE_COUNT];
  /** Per cascade: xyz world position of the lowest corner of its voxel (0, 0, 0). Its voxels
   * cover its probes with half a probe spacing of margin on every side. */
  float4 voxel_origin[DDGI_CASCADE_COUNT];
  /** Probes of one cascade per axis. */
  packed_int3 grid_size;
  /** False: nothing reads the probes, the light probes and the world light the surfaces. */
  bool32_t enabled;
  /** Voxels of one cascade per axis. The voxel textures stack the cascades along Z. */
  packed_int3 voxel_res;
  /** Rays traced per probe update. */
  int ray_count;
  /** Offsets of the sampling point, in units of the probe spacing: along the normal and
   * toward the viewer, so that it does not sit on the surface the probes see. */
  float normal_bias;
  float view_bias;
  /** Entries of the update list this frame. */
  int update_count;
  /** Fraction of the history a probe keeps per update. */
  float hysteresis;
  /** Rotation of the ray directions, a new one every frame. */
  float4x4 ray_rotation;
  /** Rays leaving the voxels read the world at this roughness. */
  float sky_roughness;
  /** One atlas holds both maps: the irradiance tiles from row 0, the visibility tiles from this
   * row. */
  int visibility_atlas_row;
  /** And the offsets of the probes from their grid position, one texel per probe from this
   * row: they move out of the geometry (relocation). */
  int offset_atlas_row;
  /** EEVEE_GAME_DDGI_DEBUG: the opaque surfaces show 1: the weight of the probes, 2: their
   * irradiance alone, 3: the offset of the nearest probe, 4: the cascade. 0: off. */
  int debug_mode;
  /** Cascade the voxelization pass is filling. */
  int voxelize_cascade;
  /** The visibility maps change with the geometry only, slower than the light: in game the
   * regular updates blend them for the probes of index parity `visibility_phase` only (it flips
   * every round of the round robin), -1 for all of them. Reset probes always. */
  int visibility_phase;
  int _pad1;
  int _pad2;
};

/** \} */

#ifndef GPU_SHADER
}  // namespace blender::eevee_game
#endif
