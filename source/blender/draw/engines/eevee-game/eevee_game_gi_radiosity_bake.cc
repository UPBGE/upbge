/* SPDX-FileCopyrightText: 2026 UPBGE Developers
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee_game
 *
 * Radiosity bake. Runs in the editor, deterministic: the same input always produces the same
 * blob (fixed low-discrepancy sequences, no random state). The ray tracing runs on the
 * threads of BakeSettings::parallel_for, each work item writing only its own outputs, so the
 * threads do not change the result.
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <unordered_map>
#include <unordered_set>

#include "eevee_game_gi_radiosity_private.hh"
#include "eevee_game_tinybvh.hh"

namespace blender::eevee_game::gi {

namespace {

struct v3 {
  float x, y, z;
};

/* Ray counts of one range of work, added to the stage totals when it is done. */
struct RayCounts {
  uint64_t rays = 0;
  uint64_t backface = 0;
  uint64_t unmapped = 0;
};

struct AtomicRayCounts {
  std::atomic<uint64_t> rays{0};
  std::atomic<uint64_t> backface{0};
  std::atomic<uint64_t> unmapped{0};

  void add(const RayCounts &c)
  {
    rays += c.rays;
    backface += c.backface;
    unmapped += c.unmapped;
  }
};
static inline v3 operator+(v3 a, v3 b)
{
  return {a.x + b.x, a.y + b.y, a.z + b.z};
}
static inline v3 operator-(v3 a, v3 b)
{
  return {a.x - b.x, a.y - b.y, a.z - b.z};
}
static inline v3 operator*(v3 a, float s)
{
  return {a.x * s, a.y * s, a.z * s};
}
static inline float dot(v3 a, v3 b)
{
  return a.x * b.x + a.y * b.y + a.z * b.z;
}
static inline v3 cross(v3 a, v3 b)
{
  return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
static inline float length(v3 a)
{
  return std::sqrt(dot(a, a));
}
static inline float comp(v3 a, int i)
{
  return i == 0 ? a.x : (i == 1 ? a.y : a.z);
}
static inline v3 load3(const float p[3])
{
  return {p[0], p[1], p[2]};
}
static inline float4 to4(v3 a, float w = 0.0f)
{
  return {a.x, a.y, a.z, w};
}

/* Branchless orthonormal basis, Duff et al. 2017. */
static inline void basis(v3 n, v3 &t, v3 &b)
{
  const float s = std::copysign(1.0f, n.z);
  const float a = -1.0f / (s + n.z);
  const float c = n.x * n.y * a;
  t = {1.0f + s * n.x * n.x * a, s * c, -s * n.x};
  b = {c, s + n.y * n.y * a, -n.y};
}

static inline float radical_inverse(uint32_t i)
{
  i = (i << 16) | (i >> 16);
  i = ((i & 0x55555555u) << 1) | ((i & 0xAAAAAAAAu) >> 1);
  i = ((i & 0x33333333u) << 2) | ((i & 0xCCCCCCCCu) >> 2);
  i = ((i & 0x0F0F0F0Fu) << 4) | ((i & 0xF0F0F0F0u) >> 4);
  i = ((i & 0x00FF00FFu) << 8) | ((i & 0xFF00FF00u) >> 8);
  return float(i) * 2.3283064365386963e-10f;
}

static inline uint32_t hash_u32(uint32_t x)
{
  x ^= x >> 16;
  x *= 0x7feb352dU;
  x ^= x >> 15;
  x *= 0x846ca68bU;
  x ^= x >> 16;
  return x;
}

/**
 * Patch key: dominant normal direction + cell. Tangent axes use the patch size; the
 * normal axis uses a quarter of it (offset by half a step so axis aligned planes at
 * round coordinates never sit on a boundary) to keep stacked parallel surfaces apart.
 */
struct KeyBuilder {
  float inv_cell;
  float inv_plane;

  void cell(v3 p, v3 n, int32_t r_c[3], int &r_dir) const
  {
    const float ax = std::fabs(n.x), ay = std::fabs(n.y), az = std::fabs(n.z);
    const int a = (ax >= ay && ax >= az) ? 0 : (ay >= az ? 1 : 2);
    r_dir = a * 2 + (comp(n, a) < 0.0f ? 1 : 0);
    for (int k = 0; k < 3; k++) {
      r_c[k] = (k == a) ? int32_t(std::floor(comp(p, k) * inv_plane + 0.5f)) :
                          int32_t(std::floor(comp(p, k) * inv_cell));
    }
  }
  static uint64_t pack(const int32_t c[3], int dir)
  {
    const uint64_t m = 0xFFFFFu; /* 20 bits per axis, +-524k cells. */
    return (uint64_t(uint32_t(c[0] + (1 << 19)) & m)) |
           (uint64_t(uint32_t(c[1] + (1 << 19)) & m) << 20) |
           (uint64_t(uint32_t(c[2] + (1 << 19)) & m) << 40) | (uint64_t(dir) << 60);
  }
};

struct PatchAccum {
  double area = 0.0;
  double pos[3] = {0, 0, 0};
  double nrm[3] = {0, 0, 0};
  double alb[3] = {0, 0, 0};
  double emi[3] = {0, 0, 0};
};

struct Sample {
  v3 p;
  uint32_t patch;
};

static inline uint32_t morton_expand(uint32_t v)
{
  v = (v * 0x00010001u) & 0xFF0000FFu;
  v = (v * 0x00000101u) & 0x0F00F00Fu;
  v = (v * 0x00000011u) & 0xC30C30C3u;
  v = (v * 0x00000005u) & 0x49249249u;
  return v;
}

/* One BVH per occluder group: [0] static geometry, [g] group g. Every BVH indexes the
 * shared vertex array; `global` maps its local primitive back to the input triangle. */
struct SubBVH {
  std::vector<uint32_t> idx;
  std::vector<uint32_t> global;
  tinybvh::BVH4_CPU bvh;
};

struct Scene {
  std::vector<tinybvh::bvhvec4> verts;
  std::vector<v3> tri_normal;
  std::vector<uint16_t> tri_group;
  std::vector<SubBVH> sub;
};

/* Maps a ray hit back to its patch. Exact key first, then the 27 neighbor cells. Patches
 * of different groups never share a bucket, so the hit's group selects the map. */
struct PatchLookup {
  const KeyBuilder &kb;
  const std::vector<std::unordered_map<uint64_t, uint32_t>> &maps;
  const std::vector<float4> &centers;

  uint32_t find(v3 p, v3 n, uint32_t group) const
  {
    const auto &map = maps[group];
    int32_t c[3];
    int dir;
    kb.cell(p, n, c, dir);
    auto it = map.find(KeyBuilder::pack(c, dir));
    if (it != map.end()) {
      return it->second;
    }
    uint32_t best = UINT32_MAX;
    float best_d = 1e30f;
    for (int dz = -1; dz <= 1; dz++) {
      for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
          const int32_t cc[3] = {c[0] + dx, c[1] + dy, c[2] + dz};
          auto jt = map.find(KeyBuilder::pack(cc, dir));
          if (jt == map.end()) {
            continue;
          }
          const float4 &q = centers[jt->second];
          const v3 d = v3{q.x, q.y, q.z} - p;
          const float dd = dot(d, d);
          if (dd < best_d) {
            best_d = dd;
            best = jt->second;
          }
        }
      }
    }
    return best;
  }
};

enum class HitKind { Miss, Front, Back };

struct Hit {
  HitKind kind;
  v3 p;
  v3 n;
  uint32_t group;
};

/* Nearest hit over the static BVH and every group except `open_group` (0 = all closed).
 * Groups are few (doors), and their BVHs tiny, so the extra traversals are cheap. */
static inline Hit trace(const Scene &scene, v3 o, v3 d, uint32_t open_group)
{
  float best_t = BVH_FAR;
  uint32_t best_tri = UINT32_MAX;
  for (uint32_t g = 0; g < scene.sub.size(); g++) {
    const SubBVH &sb = scene.sub[g];
    if ((g != 0 && g == open_group) || sb.global.empty()) {
      continue;
    }
    tinybvh::Ray ray(tinybvh::bvhvec3(o.x, o.y, o.z), tinybvh::bvhvec3(d.x, d.y, d.z), best_t);
    sb.bvh.Intersect(ray);
    if (ray.hit.t < best_t) {
      best_t = ray.hit.t;
      best_tri = sb.global[ray.hit.prim];
    }
  }
  if (best_tri == UINT32_MAX) {
    return {HitKind::Miss, {}, {}, 0};
  }
  const v3 n = scene.tri_normal[best_tri];
  const v3 p = o + d * best_t;
  return {dot(d, n) < 0.0f ? HitKind::Front : HitKind::Back, p, n, scene.tri_group[best_tri]};
}

}  // namespace

/* Samples of one triangle at most: larger ones get their patches spread thinner. */
constexpr uint32_t TRIANGLE_MAX_SAMPLES = 1u << 16;

/* Sample i of triangle t: R2 sequence folded onto the triangle (fold keeps it uniform). */
static v3 triangle_sample(const BakeInput &in, uint32_t t, uint32_t i)
{
  const v3 a = load3(in.positions[in.tris[t][0]]);
  const v3 e1 = load3(in.positions[in.tris[t][1]]) - a;
  const v3 e2 = load3(in.positions[in.tris[t][2]]) - a;
  float u = std::fmod(0.5f + 0.7548776662f * float(i), 1.0f);
  float v = std::fmod(0.5f + 0.5698402910f * float(i), 1.0f);
  if (u + v > 1.0f) {
    u = 1.0f - u;
    v = 1.0f - v;
  }
  /* Shrink toward the centroid: a sample exactly on an edge shared with a wall would
   * shoot half its rays through the corner. (The first R2 point is an edge midpoint.) */
  u = (u - 1.0f / 3.0f) * 0.99f + 1.0f / 3.0f;
  v = (v - 1.0f / 3.0f) * 0.99f + 1.0f / 3.0f;
  return a + e1 * u + e2 * v;
}

BakeEstimate radiosity_bake_estimate(const BakeInput &in, const BakeSettings &s)
{
  BakeEstimate est;
  est.max_patches = uint64_t(LINK_MAX_SRC) + 1;
  const float ps = std::max(s.patch_size, 1e-3f);
  const float sp = std::max(s.probe_spacing, 1e-3f);
  const uint32_t group_count = in.tri_group ? std::min(in.group_count, MAX_OCCLUDER_GROUPS) : 0;

  v3 bmin{1e30f, 1e30f, 1e30f}, bmax{-1e30f, -1e30f, -1e30f};
  for (uint32_t i = 0; i < in.vert_count; i++) {
    const v3 p = load3(in.positions[i]);
    bmin = {std::min(bmin.x, p.x), std::min(bmin.y, p.y), std::min(bmin.z, p.z)};
    bmax = {std::max(bmax.x, p.x), std::max(bmax.y, p.y), std::max(bmax.z, p.z)};
  }
  auto tri_area = [&](uint32_t t) -> float {
    const v3 a = load3(in.positions[in.tris[t][0]]);
    return 0.5f * length(cross(load3(in.positions[in.tris[t][1]]) - a,
                               load3(in.positions[in.tris[t][2]]) - a));
  };
  /* Surface in patches and in probe spacings squared, within the samples of each triangle. */
  double area_patches = 0.0, area_probes = 0.0;
  for (uint32_t t = 0; t < in.tri_count; t++) {
    const double a = tri_area(t);
    area_patches += std::min(a / (double(ps) * ps), double(TRIANGLE_MAX_SAMPLES));
    area_probes += std::min(a / (double(sp) * sp), double(TRIANGLE_MAX_SAMPLES));
  }

  if (area_patches > 2.0 * double(est.max_patches)) {
    /* Far over the limit: counting would cost as much as it saves. 2.4 probes per spacing
     * squared is what a town measures. */
    est.patches = uint64_t(area_patches);
    est.probes = uint64_t(2.4 * area_probes);
  }
  else {
    const KeyBuilder kb{1.0f / ps, 4.0f / ps};
    const v3 org{std::floor(bmin.x / sp) * sp - 1.5f * sp,
                 std::floor(bmin.y / sp) * sp - 1.5f * sp,
                 std::floor(bmin.z / sp) * sp - 1.5f * sp};
    int32_t grid[3];
    for (int k = 0; k < 3; k++) {
      const float cells = (comp(bmax, k) - comp(org, k)) / sp + 2.0f;
      grid[k] = std::max(1, int32_t(std::ceil(cells / float(BRICK_CELLS))));
    }
    auto brick_key = [](int32_t x, int32_t y, int32_t z) {
      return uint64_t(uint32_t(x)) | (uint64_t(uint32_t(y)) << 21) | (uint64_t(uint32_t(z)) << 42);
    };
    std::vector<std::unordered_set<uint64_t>> keys(group_count + 1);
    std::unordered_set<uint64_t> bricks;
    for (uint32_t t = 0; t < in.tri_count; t++) {
      const float a = tri_area(t);
      if (a <= 1e-12f) {
        continue;
      }
      const uint32_t grp = in.tri_group ? std::min<uint32_t>(in.tri_group[t], group_count) : 0u;
      const v3 p0 = load3(in.positions[in.tris[t][0]]);
      const v3 n = cross(load3(in.positions[in.tris[t][1]]) - p0,
                         load3(in.positions[in.tris[t][2]]) - p0) *
                   (0.5f / a);
      /* About 4 samples per patch: enough to find the cells the triangle covers. */
      const uint32_t ns = uint32_t(
          std::min(std::ceil(a / (ps * ps / 4.0f)), float(TRIANGLE_MAX_SAMPLES)));
      for (uint32_t i = 0; i < std::max(1u, ns); i++) {
        const v3 p = triangle_sample(in, t, i);
        int32_t c[3];
        int dir;
        kb.cell(p, n, c, dir);
        if (!keys[grp].insert(KeyBuilder::pack(c, dir)).second) {
          continue;
        }
        /* A new patch: the bricks around it. */
        const v3 q = (p - org) * (1.0f / sp);
        int32_t lo[3], hi[3];
        for (int k = 0; k < 3; k++) {
          lo[k] = std::clamp(
              int32_t(std::floor((comp(q, k) - 1.5f) / BRICK_CELLS)), 0, grid[k] - 1);
          hi[k] = std::clamp(
              int32_t(std::floor((comp(q, k) + 1.5f) / BRICK_CELLS)), 0, grid[k] - 1);
        }
        for (int32_t z = lo[2]; z <= hi[2]; z++) {
          for (int32_t y = lo[1]; y <= hi[1]; y++) {
            for (int32_t x = lo[0]; x <= hi[0]; x++) {
              bricks.insert(brick_key(x, y, z));
            }
          }
        }
      }
    }
    for (const std::unordered_set<uint64_t> &group_keys : keys) {
      est.patches += group_keys.size();
    }
    /* Probes of the active bricks, the ones two bricks share counted once. */
    const uint64_t mask = (1u << 21) - 1u;
    for (const uint64_t key : bricks) {
      const int32_t b[3] = {int32_t(key & mask), int32_t((key >> 21) & mask), int32_t(key >> 42)};
      /* Points on the low faces whose lower brick is active belong to that brick. */
      for (uint32_t low = 0; low < 8; low++) {
        bool shared = false;
        for (uint32_t other = 1; other < 8 && !shared; other++) {
          if ((other & low) != other) {
            continue;
          }
          const int32_t x = b[0] - int32_t(other & 1), y = b[1] - int32_t((other >> 1) & 1),
                        z = b[2] - int32_t((other >> 2) & 1);
          shared = x >= 0 && y >= 0 && z >= 0 && bricks.count(brick_key(x, y, z)) != 0;
        }
        if (!shared) {
          uint64_t points = 1;
          for (int k = 0; k < 3; k++) {
            points *= (low >> k & 1) ? 1 : BRICK_CELLS;
          }
          est.probes += points;
        }
      }
    }
    /* The coarse lattice, less the corners the bricks already have. */
    const uint64_t corners = uint64_t(grid[0] + 1) * uint64_t(grid[1] + 1) *
                             uint64_t(grid[2] + 1);
    est.probes += corners > bricks.size() ? corners - bricks.size() : 0;
  }

  /* Bytes per patch, probe and triangle, from measured bakes. */
  est.blob_bytes = est.patches * 700 + est.probes * 330;
  est.memory_bytes = est.patches * 4000 + est.probes * 1200 + uint64_t(in.tri_count) * 200 +
                     est.blob_bytes;
  return est;
}

bool radiosity_bake(const BakeInput &in,
                    const BakeSettings &s,
                    std::vector<uint8_t> &r_blob,
                    BakeStats *r_stats)
{
  const auto t_start = std::chrono::steady_clock::now();
  /* fn(begin, end) over [0, n), on the threads of the settings if any. */
  auto parallel_chunks = [&](uint32_t n, uint32_t grain, const std::function<void(uint32_t, uint32_t)> &fn) {
    if (s.parallel_for) {
      s.parallel_for(n, grain, fn);
    }
    else if (n > 0) {
      fn(0, n);
    }
  };
  /* False when the bake has to stop. */
  auto progress = [&](float fraction) -> bool { return !s.progress || s.progress(fraction); };
  /* Same as parallel_chunks() in slices, reporting the progress from `from` to `to`. */
  auto parallel_slices = [&](uint32_t n,
                             uint32_t grain,
                             float from,
                             float to,
                             const std::function<void(uint32_t, uint32_t)> &fn) -> bool {
    const uint32_t slice = std::max(grain * 16u, n / 100u + 1u);
    for (uint32_t first = 0; first < n; first += slice) {
      if (!progress(from + (to - from) * float(first) / float(n))) {
        return false;
      }
      parallel_chunks(std::min(slice, n - first), grain, [&](uint32_t b, uint32_t e) {
        fn(first + b, first + e);
      });
    }
    return progress(to);
  };
  if (in.tri_count == 0 || in.vert_count == 0 || !in.positions || !in.tris || !in.tri_albedo) {
    return false;
  }

  RadiosityData data;
  BakeStats stats;

  const uint32_t group_count = in.tri_group ? in.group_count : 0;
  if (group_count > MAX_OCCLUDER_GROUPS) {
    return false;
  }

  /* ---- Geometry + BVHs. ---- */
  Scene scene;
  scene.verts.resize(in.vert_count);
  for (uint32_t i = 0; i < in.vert_count; i++) {
    scene.verts[i] = tinybvh::bvhvec4(in.positions[i][0], in.positions[i][1], in.positions[i][2], 0);
  }
  scene.tri_normal.resize(in.tri_count);
  scene.tri_group.assign(in.tri_count, 0);
  scene.sub.resize(group_count + 1);
  data.indices.resize(size_t(in.tri_count) * 3);
  std::vector<float> tri_area(in.tri_count);
  for (uint32_t t = 0; t < in.tri_count; t++) {
    const uint32_t grp = in.tri_group ? in.tri_group[t] : 0u;
    if (grp > group_count) {
      return false;
    }
    scene.tri_group[t] = uint16_t(grp);
    SubBVH &sb = scene.sub[grp];
    for (int k = 0; k < 3; k++) {
      if (in.tris[t][k] >= in.vert_count) {
        return false;
      }
      sb.idx.push_back(in.tris[t][k]);
      data.indices[t * 3 + k] = in.tris[t][k];
    }
    sb.global.push_back(t);
    const v3 a = load3(in.positions[in.tris[t][0]]);
    const v3 b = load3(in.positions[in.tris[t][1]]);
    const v3 c = load3(in.positions[in.tris[t][2]]);
    const v3 n = cross(b - a, c - a);
    const float len = length(n);
    tri_area[t] = 0.5f * len;
    scene.tri_normal[t] = len > 0.0f ? n * (1.0f / len) : v3{0, 0, 1};
  }
  for (SubBVH &sb : scene.sub) {
    if (!sb.global.empty()) {
      sb.bvh.Build(scene.verts.data(), sb.idx.data(), uint32_t(sb.global.size()));
    }
  }

  data.vertices.resize(in.vert_count);
  for (uint32_t i = 0; i < in.vert_count; i++) {
    data.vertices[i] = {in.positions[i][0], in.positions[i][1], in.positions[i][2], 0.0f};
  }
  data.tri_group = scene.tri_group;
  data.scalars.group_count = group_count;

  /* ---- Patches: stratified surface samples bucketed by key. ---- */
  const float ps = std::max(s.patch_size, 1e-3f);
  const KeyBuilder kb{1.0f / ps, 4.0f / ps};
  /* ~64 samples per patch on large faces. They give each patch its area, center and the
   * candidates of its shadow ray origins: with 4, a patch got 2 to 6 of them depending on how
   * the sequence fell on a large triangle, and a patch half in the sun often saw it from all
   * of its origins (twice the light at the edge of a sun patch). */
  const float sample_area = ps * ps / 64.0f;

  std::vector<std::unordered_map<uint64_t, uint32_t>> key_to_patch(group_count + 1);
  std::vector<PatchAccum> accum;
  std::vector<uint16_t> accum_group;
  std::vector<Sample> samples;

  /* Samples of triangle t: tri_samples[t] to tri_samples[t + 1]. */
  auto sample_count = [&](uint32_t t) -> uint32_t {
    const float area = tri_area[t];
    if (area <= 1e-12f) {
      return 0;
    }
    return std::min<uint32_t>(TRIANGLE_MAX_SAMPLES, std::max(1u, uint32_t(std::ceil(area / sample_area))));
  };
  /* Sample i of triangle t: R2 sequence folded onto the triangle (fold keeps it uniform). */
  auto sample_point = [&](uint32_t t, uint32_t i) -> v3 {
    const v3 a = load3(in.positions[in.tris[t][0]]);
    const v3 e1 = load3(in.positions[in.tris[t][1]]) - a;
    const v3 e2 = load3(in.positions[in.tris[t][2]]) - a;
    float u = std::fmod(0.5f + 0.7548776662f * float(i), 1.0f);
    float v = std::fmod(0.5f + 0.5698402910f * float(i), 1.0f);
    if (u + v > 1.0f) {
      u = 1.0f - u;
      v = 1.0f - v;
    }
    /* Shrink toward the centroid: a sample exactly on an edge shared with a wall would
     * shoot half its rays through the corner. (The first R2 point is an edge midpoint.) */
    u = (u - 1.0f / 3.0f) * 0.99f + 1.0f / 3.0f;
    v = (v - 1.0f / 3.0f) * 0.99f + 1.0f / 3.0f;
    return a + e1 * u + e2 * v;
  };
  std::vector<uint64_t> tri_samples(size_t(in.tri_count) + 1, 0);
  for (uint32_t t = 0; t < in.tri_count; t++) {
    tri_samples[t + 1] = tri_samples[t] + sample_count(t);
  }
  /* A sample inside other geometry (a ceiling where it rests on a wall, a floor under a box)
   * sees the back of that geometry around it. It is no surface: it would give its patch area
   * that no light reaches, a darker patch along every contact edge, and a patch of its own on
   * the far side of a wall, which the shader blends with this side. Tested with 4 rays: the
   * normal and three around it at 45 degrees. */
  std::vector<uint8_t> buried(tri_samples[in.tri_count], 0);
  const bool sampled = parallel_slices(in.tri_count, 256, 0.0f, 0.1f, [&](uint32_t t_begin, uint32_t t_end) {
    for (uint32_t t = t_begin; t < t_end; t++) {
      const v3 n = scene.tri_normal[t];
      v3 bt, bb;
      basis(n, bt, bb);
      const float c = 0.70710678f;
      const v3 bdir[4] = {n,
                          n * c + bt * c,
                          n * c + bt * (-0.5f * c) + bb * (0.8660254f * c),
                          n * c + bt * (-0.5f * c) + bb * (-0.8660254f * c)};
      for (uint64_t k = tri_samples[t]; k < tri_samples[t + 1]; k++) {
        const v3 o = sample_point(t, uint32_t(k - tri_samples[t])) + n * (2e-3f * ps);
        int back = 0;
        for (int d = 0; d < 4; d++) {
          back += trace(scene, o, bdir[d], 0).kind == HitKind::Back ? 1 : 0;
        }
        buried[k] = back >= 3;
      }
    }
  });
  if (!sampled) {
    return false;
  }

  for (uint32_t t = 0; t < in.tri_count; t++) {
    const float area = tri_area[t];
    if (area <= 1e-12f) {
      continue;
    }
    const v3 a = load3(in.positions[in.tris[t][0]]);
    const v3 e1 = load3(in.positions[in.tris[t][1]]) - a;
    const v3 e2 = load3(in.positions[in.tris[t][2]]) - a;
    const v3 n = scene.tri_normal[t];
    const uint32_t ns = std::min<uint32_t>(TRIANGLE_MAX_SAMPLES, std::max(1u, uint32_t(std::ceil(area / sample_area))));
    const double w = double(area) / ns;
    for (uint32_t i = 0; i < ns; i++) {
      /* R2 sequence folded onto the triangle (fold keeps it uniform). */
      float u = std::fmod(0.5f + 0.7548776662f * float(i), 1.0f);
      float v = std::fmod(0.5f + 0.5698402910f * float(i), 1.0f);
      if (u + v > 1.0f) {
        u = 1.0f - u;
        v = 1.0f - v;
      }
      /* Shrink toward the centroid: a sample exactly on an edge shared with a wall would
       * shoot half its rays through the corner. (The first R2 point is an edge midpoint.) */
      u = (u - 1.0f / 3.0f) * 0.99f + 1.0f / 3.0f;
      v = (v - 1.0f / 3.0f) * 0.99f + 1.0f / 3.0f;
      const v3 p = a + e1 * u + e2 * v;
      if (buried[tri_samples[t] + i]) {
        continue;
      }
      int32_t c[3];
      int dir;
      kb.cell(p, n, c, dir);
      const uint64_t key = KeyBuilder::pack(c, dir);
      auto [it, inserted] = key_to_patch[scene.tri_group[t]].try_emplace(key, uint32_t(accum.size()));
      if (inserted) {
        accum.emplace_back();
        accum_group.push_back(scene.tri_group[t]);
      }
      PatchAccum &pa = accum[it->second];
      pa.area += w;
      const float *alb = in.tri_albedo[t];
      for (int k = 0; k < 3; k++) {
        pa.pos[k] += w * comp(p, k);
        pa.nrm[k] += w * comp(n, k);
        pa.alb[k] += w * alb[k];
        pa.emi[k] += in.tri_emission ? w * in.tri_emission[t][k] : 0.0;
      }
      samples.push_back({p, it->second});
    }
  }
  const uint32_t patch_count = uint32_t(accum.size());
  if (patch_count == 0) {
    return false;
  }

  /* Morton order. */
  v3 bmin{1e30f, 1e30f, 1e30f}, bmax{-1e30f, -1e30f, -1e30f};
  std::vector<v3> center(patch_count);
  for (uint32_t i = 0; i < patch_count; i++) {
    const double ia = 1.0 / accum[i].area;
    center[i] = {float(accum[i].pos[0] * ia), float(accum[i].pos[1] * ia), float(accum[i].pos[2] * ia)};
    bmin = {std::min(bmin.x, center[i].x), std::min(bmin.y, center[i].y), std::min(bmin.z, center[i].z)};
    bmax = {std::max(bmax.x, center[i].x), std::max(bmax.y, center[i].y), std::max(bmax.z, center[i].z)};
  }
  std::vector<uint32_t> order(patch_count);
  {
    const v3 ext = bmax - bmin;
    const float inv = 1023.0f / std::max({ext.x, ext.y, ext.z, 1e-6f});
    std::vector<uint32_t> code(patch_count);
    for (uint32_t i = 0; i < patch_count; i++) {
      const v3 q = (center[i] - bmin) * inv;
      code[i] = morton_expand(uint32_t(q.x)) | (morton_expand(uint32_t(q.y)) << 1) |
                (morton_expand(uint32_t(q.z)) << 2);
      order[i] = i;
    }
    std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return code[a] < code[b]; });
  }
  std::vector<uint32_t> remap(patch_count);
  for (uint32_t i = 0; i < patch_count; i++) {
    remap[order[i]] = i;
  }
  data.patch_key.resize(patch_count);
  data.patch_group.resize(patch_count);
  for (auto &map : key_to_patch) {
    for (auto &kv : map) {
      kv.second = remap[kv.second];
      data.patch_key[kv.second] = kv.first;
    }
  }
  for (uint32_t old = 0; old < patch_count; old++) {
    data.patch_group[remap[old]] = accum_group[old];
  }
  data.scalars.patch_inv_cell = kb.inv_cell;
  data.scalars.patch_inv_plane = kb.inv_plane;
  for (Sample &smp : samples) {
    smp.patch = remap[smp.patch];
  }

  data.patch_pos_area.resize(patch_count);
  data.patch_normal.resize(patch_count);
  data.patch_albedo.resize(patch_count);
  data.patch_emission.resize(patch_count);
  for (uint32_t old = 0; old < patch_count; old++) {
    const PatchAccum &pa = accum[old];
    const uint32_t i = remap[old];
    const double ia = 1.0 / pa.area;
    v3 n{float(pa.nrm[0]), float(pa.nrm[1]), float(pa.nrm[2])};
    const float nl = length(n);
    n = nl > 0.0f ? n * (1.0f / nl) : v3{0, 0, 1};
    data.patch_pos_area[i] = to4(center[old], float(pa.area));
    data.patch_normal[i] = to4(n);
    data.patch_albedo[i] = {float(pa.alb[0] * ia), float(pa.alb[1] * ia), float(pa.alb[2] * ia), 0};
    data.patch_emission[i] = {float(pa.emi[0] * ia), float(pa.emi[1] * ia), float(pa.emi[2] * ia), 0};
  }

  /* Samples grouped per patch (counting sort keeps generation order inside a patch). */
  std::vector<uint32_t> smp_offset(patch_count + 1, 0);
  for (const Sample &smp : samples) {
    smp_offset[smp.patch + 1]++;
  }
  for (uint32_t i = 0; i < patch_count; i++) {
    smp_offset[i + 1] += smp_offset[i];
  }
  std::vector<v3> smp_pos(samples.size());
  {
    std::vector<uint32_t> cursor(smp_offset.begin(), smp_offset.end() - 1);
    for (const Sample &smp : samples) {
      smp_pos[cursor[smp.patch]++] = smp.p;
    }
  }
  samples.clear();
  samples.shrink_to_fit();

  /* Ray origins are pushed along the patch normal; the offset scales with the patch so
   * it stays above float error on large levels without leaking through thin walls. */
  const float eps = 2e-3f * ps;

  /* Runtime shadow-ray origins: greedy farthest-point selection, pulled halfway to the
   * center so they do not sit in the contact shadow of adjacent walls. */
  data.patch_samples.resize(size_t(patch_count) * PATCH_SAMPLES);
  for (uint32_t i = 0; i < patch_count; i++) {
    const v3 c{data.patch_pos_area[i].x, data.patch_pos_area[i].y, data.patch_pos_area[i].z};
    const v3 n{data.patch_normal[i].x, data.patch_normal[i].y, data.patch_normal[i].z};
    const uint32_t b = smp_offset[i], e = smp_offset[i + 1];
    v3 chosen[PATCH_SAMPLES];
    uint32_t count = 0;
    v3 ref = c;
    for (uint32_t k = 0; k < PATCH_SAMPLES && e > b; k++) {
      float best_d = -1.0f;
      v3 best = smp_pos[b];
      for (uint32_t j = b; j < e; j++) {
        float dmin = dot(smp_pos[j] - ref, smp_pos[j] - ref);
        for (uint32_t q = 0; q < count; q++) {
          dmin = std::min(dmin, dot(smp_pos[j] - chosen[q], smp_pos[j] - chosen[q]));
        }
        if (dmin > best_d) {
          best_d = dmin;
          best = smp_pos[j];
        }
      }
      chosen[count++] = best;
      ref = best;
    }
    for (uint32_t k = 0; k < PATCH_SAMPLES; k++) {
      const v3 p = count ? (chosen[k % count] + c) * 0.5f : c;
      data.patch_samples[size_t(i) * PATCH_SAMPLES + k] = to4(p + n * eps);
    }
  }

  const PatchLookup lookup{kb, key_to_patch, data.patch_pos_area};

  /* ---- Patch form factors: cosine-weighted Hammersley rays. ----
   * With pdf = cos/pi, the fraction of rays landing on patch j is F_ij, and sky
   * irradiance is (pi/R) * sum_miss L(w) = dot(sky_c, (pi/R) * sum_miss Y(w)). */
  data.link_offset.assign(patch_count + 1, 0);
  data.patch_sky.assign(patch_count, {0, 0, 0, 0});
  const uint32_t R = std::clamp(s.patch_rays, 16u, LINK_COUNT_MASK); /* count fits in 10 bits */
  if (patch_count > LINK_MAX_SRC + 1) {
    return false; /* Link source does not fit in 22 bits: raise patch_size. */
  }
  data.patch_link_scale.assign(patch_count, 0.0f);
  /* Traces the R rays of patch i with group `open_group` removed (0 = all closed). Fills
   * the sorted hit list and the sky vector; returns the mask of groups hit first, i.e. the
   * groups whose state changes this row. */
  /* Scratch of a range of patch rows. */
  struct PatchScratch {
    std::vector<uint32_t> hits;
    std::vector<std::pair<uint32_t, uint32_t>> runs;
  };
  auto trace_patch = [&](uint32_t i,
                         uint32_t open_group,
                         float4 &r_sky,
                         std::vector<uint32_t> &hits,
                         RayCounts &counts) -> uint64_t {
    const v3 n{data.patch_normal[i].x, data.patch_normal[i].y, data.patch_normal[i].z};
    v3 t, bt;
    basis(n, t, bt);
    /* Per-patch rotation decorrelates the fixed pattern between neighbors. */
    const float rot = float(hash_u32(i)) * 2.3283064365386963e-10f * 2.0f * PI;
    const float cr = std::cos(rot), sr = std::sin(rot);
    const uint32_t sb = smp_offset[i], sn = smp_offset[i + 1] - sb;
    float4 sky{0, 0, 0, 0};
    uint64_t groups_hit = 0;
    hits.clear();
    for (uint32_t r = 0; r < R; r++) {
      const float u1 = (float(r) + 0.5f) / float(R);
      const float u2 = radical_inverse(r);
      const float rad = std::sqrt(u1);
      const float phi = 2.0f * PI * u2;
      const float lx = rad * std::cos(phi), ly = rad * std::sin(phi);
      const float x = lx * cr - ly * sr, y = lx * sr + ly * cr;
      const float z = std::sqrt(std::max(0.0f, 1.0f - u1));
      const v3 d = t * x + bt * y + n * z;
      const v3 o = smp_pos[sb + (r % sn)] + n * eps;
      const Hit h = trace(scene, o, d, open_group);
      counts.rays++;
      if (h.group != 0) {
        groups_hit |= uint64_t(1) << (h.group - 1);
      }
      if (h.kind == HitKind::Miss) {
        sky.x += SH_Y0;
        sky.y += SH_Y1 * d.x;
        sky.z += SH_Y1 * d.y;
        sky.w += SH_Y1 * d.z;
      }
      else if (h.kind == HitKind::Front) {
        const uint32_t j = lookup.find(h.p, h.n, h.group);
        if (j != UINT32_MAX && j != i) {
          hits.push_back(j);
        }
        else {
          counts.unmapped++;
        }
      }
      else {
        /* The ray left through a crack or hit an open mesh from behind: dropped. */
        counts.backface++;
      }
    }
    const float sky_w = PI / float(R);
    r_sky = {sky.x * sky_w, sky.y * sky_w, sky.z * sky_w, sky.w * sky_w};
    return groups_hit;
  };

  /* Turns the hit list into packed links + per-receiver scale (see link_pack). */
  auto emit_links = [&](std::vector<uint32_t> &hits,
                        std::vector<std::pair<uint32_t, uint32_t>> &runs,
                        std::vector<uint32_t> &r_links) -> float {
    std::sort(hits.begin(), hits.end());
    runs.clear();
    for (size_t k = 0; k < hits.size();) {
      size_t e = k;
      while (e < hits.size() && hits[e] == hits[k]) {
        e++;
      }
      runs.push_back({uint32_t(e - k), hits[k]});
      k = e;
    }
    const uint32_t hit_total = uint32_t(hits.size());
    std::sort(runs.begin(), runs.end(),
              [](auto &a, auto &b) { return a.first > b.first || (a.first == b.first && a.second < b.second); });
    size_t keep = std::min<size_t>(runs.size(), s.max_links_per_patch);
    while (keep > 0 && float(runs[keep - 1].first) / float(R) < s.min_form_factor) {
      keep--;
    }
    /* Energy conservation: each dropped link is folded into the kept patch nearest to it that
     * faces about the same way, the surface it most likely shares the light of. Without this
     * a closed room loses (1 - kept/total) of every bounce, which compounds geometrically.
     * Spreading the dropped hits over all the kept links in proportion instead moves them to
     * the strongest links, the surfaces right in front: a sunlit floor under a ceiling then
     * counted twice its form factor and the whole room came out 1.5x too bright. */
    for (size_t k = keep; k < runs.size(); k++) {
      const float4 &q = data.patch_pos_area[runs[k].second];
      const float4 &qn = data.patch_normal[runs[k].second];
      size_t best = SIZE_MAX;
      float best_d = 1e30f;
      for (size_t m = 0; m < keep; m++) {
        const float4 &p = data.patch_pos_area[runs[m].second];
        const float4 &pn = data.patch_normal[runs[m].second];
        const float facing = pn.x * qn.x + pn.y * qn.y + pn.z * qn.z;
        const float dx = p.x - q.x, dy = p.y - q.y, dz = p.z - q.z;
        /* A patch facing another way is a different surface: much farther. */
        const float d2 = (dx * dx + dy * dy + dz * dz) * (facing > 0.7f ? 1.0f : 16.0f);
        if (d2 < best_d) {
          best_d = d2;
          best = m;
        }
      }
      if (best != SIZE_MAX) {
        runs[best].first += runs[k].first;
      }
    }
    runs.resize(keep);
    /* Hits of dropped links with no kept link left (none kept): lost, as before. */
    uint32_t kept_total = 0;
    for (auto &r : runs) {
      kept_total += r.first;
    }
    const float renorm = kept_total ? float(hit_total) / float(kept_total) : 0.0f;
    /* Ascending source order: the gather walks B[] forward through memory. */
    std::sort(runs.begin(), runs.end(), [](auto &a, auto &b) { return a.second < b.second; });
    for (auto &[count, j] : runs) {
      r_links.push_back(link_pack(j, count));
    }
    return renorm / float(R);
  };

  /* Rows of a chunk of patches traced in parallel, then appended in patch order. */
  struct AltPatchRow {
    uint16_t group;
    float4 sky;
    float scale;
    std::vector<uint32_t> links;
  };
  struct PatchRow {
    float4 sky;
    float scale;
    std::vector<uint32_t> links;
    std::vector<AltPatchRow> alt;
  };
  AtomicRayCounts patch_counts;
  data.alt_patch_link_offset.push_back(0);
  constexpr uint32_t patch_chunk = 4096;
  std::vector<PatchRow> rows(patch_chunk);
  for (uint32_t chunk = 0; chunk < patch_count; chunk += patch_chunk) {
    const uint32_t chunk_end = std::min(patch_count, chunk + patch_chunk);
    if (!progress(0.2f + 0.45f * float(chunk) / float(patch_count))) {
      return false;
    }
    parallel_chunks(chunk_end - chunk, 16, [&](uint32_t b, uint32_t e) {
      PatchScratch sc;
      sc.hits.reserve(R);
      RayCounts counts;
      for (uint32_t k = b; k < e; k++) {
        const uint32_t i = chunk + k;
        PatchRow &row = rows[k];
        row.links.clear();
        row.alt.clear();
        const uint64_t groups_hit = trace_patch(i, 0, row.sky, sc.hits, counts);
        row.scale = emit_links(sc.hits, sc.runs, row.links);
        /* Open-state rows, only for the groups this patch actually sees. A door patch has no
         * open row for its own group: it is switched off instead. */
        for (uint32_t grp = 1; grp <= group_count; grp++) {
          if (!(groups_hit >> (grp - 1) & 1) || data.patch_group[i] == grp) {
            continue;
          }
          AltPatchRow alt;
          alt.group = uint16_t(grp);
          trace_patch(i, grp, alt.sky, sc.hits, counts);
          alt.scale = emit_links(sc.hits, sc.runs, alt.links);
          row.alt.push_back(std::move(alt));
        }
      }
      patch_counts.add(counts);
    });
    for (uint32_t i = chunk; i < chunk_end; i++) {
      PatchRow &row = rows[i - chunk];
      data.patch_sky[i] = row.sky;
      data.patch_link_scale[i] = row.scale;
      data.link.insert(data.link.end(), row.links.begin(), row.links.end());
      data.link_offset[i + 1] = uint32_t(data.link.size());
      for (AltPatchRow &alt : row.alt) {
        data.alt_patch_recv.push_back(i);
        data.alt_patch_group.push_back(alt.group);
        data.alt_patch_sky.push_back(alt.sky);
        data.alt_patch_scale.push_back(alt.scale);
        data.alt_link.insert(data.alt_link.end(), alt.links.begin(), alt.links.end());
        data.alt_patch_link_offset.push_back(uint32_t(data.alt_link.size()));
      }
    }
  }
  stats.rays += patch_counts.rays;
  stats.rays_backface += patch_counts.backface;
  stats.rays_unmapped += patch_counts.unmapped;

  /* ---- Probe grid and sparse bricks. ---- */
  const float sp = std::max(s.probe_spacing, 1e-3f);
  ProbeGridInfo &g = data.grid;
  g.spacing = sp;
  /* Probes at half-step offsets so they never sit on round-coordinate planes. */
  const v3 org{std::floor(bmin.x / sp) * sp - 1.5f * sp,
               std::floor(bmin.y / sp) * sp - 1.5f * sp,
               std::floor(bmin.z / sp) * sp - 1.5f * sp};
  g.origin[0] = org.x;
  g.origin[1] = org.y;
  g.origin[2] = org.z;
  for (int k = 0; k < 3; k++) {
    const float cells = (comp(bmax, k) - comp(org, k)) / sp + 2.0f;
    g.brick_grid[k] = std::max(1, int32_t(std::ceil(cells / float(BRICK_CELLS))));
  }
  const uint32_t brick_total = uint32_t(g.brick_grid[0] * g.brick_grid[1] * g.brick_grid[2]);
  data.brick_indirection.assign(brick_total, EMPTY_BRICK);
  std::vector<uint8_t> active(brick_total, 0);
  for (uint32_t i = 0; i < patch_count; i++) {
    const v3 q = (v3{data.patch_pos_area[i].x, data.patch_pos_area[i].y, data.patch_pos_area[i].z} - org) * (1.0f / sp);
    int32_t lo[3], hi[3];
    for (int k = 0; k < 3; k++) {
      lo[k] = std::clamp(int32_t(std::floor((comp(q, k) - 1.5f) / BRICK_CELLS)), 0, g.brick_grid[k] - 1);
      hi[k] = std::clamp(int32_t(std::floor((comp(q, k) + 1.5f) / BRICK_CELLS)), 0, g.brick_grid[k] - 1);
    }
    for (int32_t z = lo[2]; z <= hi[2]; z++) {
      for (int32_t y = lo[1]; y <= hi[1]; y++) {
        for (int32_t x = lo[0]; x <= hi[0]; x++) {
          active[(size_t(z) * g.brick_grid[1] + y) * g.brick_grid[0] + x] = 1;
        }
      }
    }
  }
  uint32_t brick_count = 0;
  for (uint32_t b = 0; b < brick_total; b++) {
    if (active[b]) {
      data.brick_indirection[b] = brick_count++;
    }
  }
  const int32_t ab = std::max(1, int32_t(std::ceil(std::cbrt(double(brick_count)))));
  g.atlas_bricks[0] = ab;
  g.atlas_bricks[1] = ab;
  g.atlas_bricks[2] = std::max(1, int32_t((brick_count + ab * ab - 1) / (ab * ab)));
  const uint32_t atlas_x = uint32_t(ab) * BRICK_PROBES, atlas_y = atlas_x;

  /* Unique probes and the atlas texels each one feeds. */
  std::unordered_map<uint64_t, uint32_t> probe_map;
  std::vector<v3> probe_pos;
  std::vector<int32_t> probe_grid;
  std::vector<std::vector<uint32_t>> probe_texels;
  for (int32_t bz = 0; bz < g.brick_grid[2]; bz++) {
    for (int32_t by = 0; by < g.brick_grid[1]; by++) {
      for (int32_t bx = 0; bx < g.brick_grid[0]; bx++) {
        const uint32_t slot = data.brick_indirection[(size_t(bz) * g.brick_grid[1] + by) * g.brick_grid[0] + bx];
        if (slot == EMPTY_BRICK) {
          continue;
        }
        const uint32_t ax0 = (slot % ab) * BRICK_PROBES;
        const uint32_t ay0 = ((slot / ab) % ab) * BRICK_PROBES;
        const uint32_t az0 = (slot / (ab * ab)) * BRICK_PROBES;
        for (uint32_t lz = 0; lz < BRICK_PROBES; lz++) {
          for (uint32_t ly = 0; ly < BRICK_PROBES; ly++) {
            for (uint32_t lx = 0; lx < BRICK_PROBES; lx++) {
              const int32_t gx = bx * BRICK_CELLS + lx, gy = by * BRICK_CELLS + ly, gz = bz * BRICK_CELLS + lz;
              const uint64_t key = uint64_t(uint32_t(gx)) | (uint64_t(uint32_t(gy)) << 21) | (uint64_t(uint32_t(gz)) << 42);
              auto [it, inserted] = probe_map.try_emplace(key, uint32_t(probe_pos.size()));
              if (inserted) {
                probe_pos.push_back(org + v3{float(gx), float(gy), float(gz)} * sp);
                probe_grid.insert(probe_grid.end(), {gx, gy, gz});
                probe_texels.emplace_back();
              }
              probe_texels[it->second].push_back(((az0 + lz) * atlas_y + (ay0 + ly)) * atlas_x + (ax0 + lx));
            }
          }
        }
      }
    }
  }

  /* Coarse lattice: one probe per brick corner over the whole volume. Points that already
   * have a fine probe just get one more texel to write; the rest become new probes. */
  const int32_t cx = g.brick_grid[0] + 1, cy = g.brick_grid[1] + 1, cz = g.brick_grid[2] + 1;
  for (int32_t kz = 0; kz < cz; kz++) {
    for (int32_t ky = 0; ky < cy; ky++) {
      for (int32_t kx = 0; kx < cx; kx++) {
        const int32_t gx = kx * BRICK_CELLS, gy = ky * BRICK_CELLS, gz = kz * BRICK_CELLS;
        const uint64_t key = uint64_t(uint32_t(gx)) | (uint64_t(uint32_t(gy)) << 21) | (uint64_t(uint32_t(gz)) << 42);
        auto [it, inserted] = probe_map.try_emplace(key, uint32_t(probe_pos.size()));
        if (inserted) {
          probe_pos.push_back(org + v3{float(gx), float(gy), float(gz)} * sp);
          probe_grid.insert(probe_grid.end(), {gx, gy, gz});
          probe_texels.emplace_back();
          stats.coarse_only_probes++;
        }
        probe_texels[it->second].push_back(TEXEL_COARSE_BIT | uint32_t((kz * cy + ky) * cx + kx));
      }
    }
  }
  const uint32_t probe_count = uint32_t(probe_pos.size());

  /* Face flags for the shader fade (see BRICK_SLOT_BITS). */
  for (int32_t bz = 0; bz < g.brick_grid[2]; bz++) {
    for (int32_t by = 0; by < g.brick_grid[1]; by++) {
      for (int32_t bx = 0; bx < g.brick_grid[0]; bx++) {
        auto at = [&](int32_t x, int32_t y, int32_t z) -> uint32_t {
          if (x < 0 || y < 0 || z < 0 || x >= g.brick_grid[0] || y >= g.brick_grid[1] || z >= g.brick_grid[2]) {
            return EMPTY_BRICK;
          }
          return data.brick_indirection[(size_t(z) * g.brick_grid[1] + y) * g.brick_grid[0] + x];
        };
        const uint32_t self = at(bx, by, bz);
        if (self == EMPTY_BRICK) {
          continue;
        }
        const uint32_t nb[6] = {at(bx - 1, by, bz), at(bx + 1, by, bz), at(bx, by - 1, bz),
                                at(bx, by + 1, bz), at(bx, by, bz - 1), at(bx, by, bz + 1)};
        uint32_t faces = 0;
        for (int k = 0; k < 6; k++) {
          faces |= (nb[k] == EMPTY_BRICK ? 1u : 0u) << k;
        }
        data.brick_indirection[(size_t(bz) * g.brick_grid[1] + by) * g.brick_grid[0] + bx] =
            (faces << BRICK_SLOT_BITS) | (self & BRICK_SLOT_MASK);
      }
    }
  }
  if (brick_count > BRICK_SLOT_MASK) {
    return false;
  }

  /* ---- Probe transfer: Fibonacci sphere rays. ----
   * Radiance from a front hit on patch j is B_j/pi with quadrature weight 4pi/M, so
   * c += (4/M) * Y(w) * B_j. Per patch only the hit count and the summed direction are
   * kept (see ProbeLink). Escaped rays build the sky transfer (4pi/M) Y Y^T. */
  const uint32_t M = std::clamp(s.probe_rays, 16u, 255u); /* count fits in uint8 */
  data.scalars.probe_ray_weight = 4.0f / float(M);
  struct ProbeRow {
    std::vector<ProbeLink> links;
    float sky[10] = {};
  };
  /* Open-state row as a difference to the base row: only rays whose first hit changes when
   * the group is removed. delta = added - removed (+ sky delta), so a door that covers a few
   * percent of the sphere costs a few percent of a full row. */
  struct AltProbeRow {
    uint16_t group;
    std::vector<ProbeLink> removed, added;
    float sky[10] = {};
  };
  struct ProbeTmp {
    ProbeRow row;
    std::vector<AltProbeRow> alt;
    bool valid;
  };
  std::vector<ProbeTmp> ptmp(probe_count);
  const float golden = PI * (3.0f - std::sqrt(5.0f));
  /* Per-ray outcome: miss (sky), hit of patch j, or nothing (back face, unmapped). */
  struct RayOut {
    uint32_t j;
    uint8_t kind; /* 0 miss, 1 hit, 2 none */
  };
  struct RawHit {
    uint32_t j;
    v3 d;
  };
  auto probe_dir = [&](uint32_t r) {
    const float z = 1.0f - (2.0f * r + 1.0f) / float(M);
    const float rad = std::sqrt(std::max(0.0f, 1.0f - z * z));
    const float phi = golden * float(r);
    return v3{rad * std::cos(phi), rad * std::sin(phi), z};
  };
  /* Traces the M rays of probe p with group `open_group` removed. Returns the mask of
   * groups hit first; r_backfaces counts rays that hit a back face. */
  auto trace_probe = [&](uint32_t p,
                         uint32_t open_group,
                         std::vector<RayOut> &r_out,
                         uint32_t &r_backfaces,
                         RayCounts &counts) -> uint64_t {
    r_out.assign(M, {0, 2});
    r_backfaces = 0;
    uint64_t groups_hit = 0;
    for (uint32_t r = 0; r < M; r++) {
      const v3 d = probe_dir(r);
      const Hit h = trace(scene, probe_pos[p], d, open_group);
      counts.rays++;
      if (h.group != 0) {
        groups_hit |= uint64_t(1) << (h.group - 1);
      }
      if (h.kind == HitKind::Miss) {
        r_out[r].kind = 0;
      }
      else if (h.kind == HitKind::Back) {
        r_backfaces++;
      }
      else {
        const uint32_t j = lookup.find(h.p, h.n, h.group);
        if (j != UINT32_MAX) {
          r_out[r] = {j, 1};
        }
      }
    }
    return groups_hit;
  };
  /* Sky transfer (4pi/M) Y Y^T of one escaped ray, added with a sign. */
  auto sky_add = [&](float sky[10], const v3 &d, float sign) {
    const float y[4] = {SH_Y0, SH_Y1 * d.x, SH_Y1 * d.y, SH_Y1 * d.z};
    const float w = sign * 4.0f * PI / float(M);
    for (int a = 0, k = 0; a < 4; a++) {
      for (int b = a; b < 4; b++) {
        sky[k++] += w * y[a] * y[b];
      }
    }
  };
  /* Merges rays per patch: count and mean direction (snorm8), see ProbeLink. */
  auto merge_links = [&](std::vector<RawHit> &raw, std::vector<ProbeLink> &r_links) {
    std::sort(raw.begin(), raw.end(), [](const RawHit &a, const RawHit &b) { return a.j < b.j; });
    for (size_t k = 0; k < raw.size();) {
      size_t e = k;
      v3 sum{0, 0, 0};
      while (e < raw.size() && raw[e].j == raw[k].j) {
        sum = sum + raw[e].d;
        e++;
      }
      const float n = float(e - k);
      auto q8 = [](float x) { return int8_t(std::lround(std::clamp(x, -1.0f, 1.0f) * 127.0f)); };
      r_links.push_back({raw[k].j, {q8(sum.x / n), q8(sum.y / n), q8(sum.z / n)}, uint8_t(e - k)});
      k = e;
    }
    raw.clear();
  };

  struct ProbeScratch {
    std::vector<RayOut> base_out, alt_out;
    std::vector<RawHit> raw;
  };
  AtomicRayCounts probe_counts;
  const bool traced = parallel_slices(probe_count, 64, 0.7f, 0.97f, [&](uint32_t p_begin, uint32_t p_end) {
  ProbeScratch scratch;
  std::vector<RayOut> &base_out = scratch.base_out;
  std::vector<RayOut> &alt_out = scratch.alt_out;
  std::vector<RawHit> &raw = scratch.raw;
  RayCounts counts;
  for (uint32_t p = p_begin; p < p_end; p++) {
    ProbeTmp &pt = ptmp[p];
    uint32_t backfaces;
    const uint64_t groups_hit = trace_probe(p, 0, base_out, backfaces, counts);
    /* Validity is decided with every group closed: a probe inside a closed door frame is
     * buried in both states. */
    pt.valid = float(backfaces) <= s.probe_invalid_backface * float(M);
    if (!pt.valid) {
      continue;
    }
    std::fill(pt.row.sky, pt.row.sky + 10, 0.0f);
    for (uint32_t r = 0; r < M; r++) {
      if (base_out[r].kind == 0) {
        sky_add(pt.row.sky, probe_dir(r), 1.0f);
      }
      else if (base_out[r].kind == 1) {
        raw.push_back({base_out[r].j, probe_dir(r)});
      }
    }
    merge_links(raw, pt.row.links);

    for (uint32_t grp = 1; grp <= group_count; grp++) {
      if (!(groups_hit >> (grp - 1) & 1)) {
        continue;
      }
      trace_probe(p, grp, alt_out, backfaces, counts);
      AltProbeRow alt;
      alt.group = uint16_t(grp);
      std::fill(alt.sky, alt.sky + 10, 0.0f);
      for (uint32_t r = 0; r < M; r++) {
        const RayOut &b = base_out[r], &a = alt_out[r];
        if (b.kind == a.kind && (b.kind != 1 || b.j == a.j)) {
          continue;
        }
        if (b.kind == 0) {
          sky_add(alt.sky, probe_dir(r), -1.0f);
        }
        else if (b.kind == 1) {
          raw.push_back({b.j, probe_dir(r)});
        }
      }
      merge_links(raw, alt.removed);
      for (uint32_t r = 0; r < M; r++) {
        const RayOut &b = base_out[r], &a = alt_out[r];
        if (b.kind == a.kind && (b.kind != 1 || b.j == a.j)) {
          continue;
        }
        if (a.kind == 0) {
          sky_add(alt.sky, probe_dir(r), 1.0f);
        }
        else if (a.kind == 1) {
          raw.push_back({a.j, probe_dir(r)});
        }
      }
      merge_links(raw, alt.added);
      pt.alt.push_back(std::move(alt));
    }
  }
  probe_counts.add(counts);
  });
  if (!traced) {
    return false;
  }
  stats.rays += probe_counts.rays;

  /* Valid probes first, buried last: the runtime fixes buried probes from neighbors that
   * were already gathered in the same cycle. */
  std::vector<uint32_t> porder;
  porder.reserve(probe_count);
  for (uint32_t p = 0; p < probe_count; p++) {
    if (ptmp[p].valid) {
      porder.push_back(p);
    }
  }
  const uint32_t valid_count = uint32_t(porder.size());
  for (uint32_t p = 0; p < probe_count; p++) {
    if (!ptmp[p].valid) {
      porder.push_back(p);
    }
  }
  std::vector<uint32_t> pnew(probe_count);
  for (uint32_t k = 0; k < probe_count; k++) {
    pnew[porder[k]] = k;
  }
  data.scalars.valid_probe_count = valid_count;
  stats.invalid_probes = probe_count - valid_count;

  data.probe_link_offset.assign(probe_count + 1, 0);
  data.probe_sky.assign(size_t(probe_count) * 10, 0.0f);
  data.probe_texel_offset.assign(probe_count + 1, 0);
  data.buried_nb_offset.assign(probe_count - valid_count + 1, 0);
  data.alt_probe_link_offset.push_back(0);
  for (uint32_t k = 0; k < probe_count; k++) {
    const uint32_t p = porder[k];
    const ProbeTmp &pt = ptmp[p];
    data.probe_link.insert(data.probe_link.end(), pt.row.links.begin(), pt.row.links.end());
    data.probe_link_offset[k + 1] = uint32_t(data.probe_link.size());
    std::copy(pt.row.sky, pt.row.sky + 10, data.probe_sky.begin() + size_t(k) * 10);
    for (const AltProbeRow &alt : pt.alt) {
      data.alt_probe_recv.push_back(k);
      data.alt_probe_group.push_back(alt.group);
      /* Two lists per row: removed, then added. */
      data.alt_probe_link.insert(data.alt_probe_link.end(), alt.removed.begin(), alt.removed.end());
      data.alt_probe_link_offset.push_back(uint32_t(data.alt_probe_link.size()));
      data.alt_probe_link.insert(data.alt_probe_link.end(), alt.added.begin(), alt.added.end());
      data.alt_probe_link_offset.push_back(uint32_t(data.alt_probe_link.size()));
      data.alt_probe_sky.insert(data.alt_probe_sky.end(), alt.sky, alt.sky + 10);
    }
    data.probe_texel.insert(data.probe_texel.end(), probe_texels[p].begin(), probe_texels[p].end());
    data.probe_texel_offset[k + 1] = uint32_t(data.probe_texel.size());
    if (k >= valid_count) {
      /* Valid neighbors on the fine ring first; coarse-only probes have none there, so
       * fall back to the coarse ring (3 fine steps). */
      const size_t first = data.buried_nb.size();
      for (const int32_t step : {1, int32_t(BRICK_CELLS)}) {
        for (int dz = -1; dz <= 1; dz++) {
          for (int dy = -1; dy <= 1; dy++) {
            for (int dx = -1; dx <= 1; dx++) {
              const int32_t gx = probe_grid[p * 3] + dx * step, gy = probe_grid[p * 3 + 1] + dy * step,
                            gz = probe_grid[p * 3 + 2] + dz * step;
              if ((dx | dy | dz) == 0 || gx < 0 || gy < 0 || gz < 0) {
                continue;
              }
              auto it = probe_map.find(uint64_t(uint32_t(gx)) | (uint64_t(uint32_t(gy)) << 21) |
                                       (uint64_t(uint32_t(gz)) << 42));
              if (it != probe_map.end() && ptmp[it->second].valid) {
                data.buried_nb.push_back(pnew[it->second]);
              }
            }
          }
        }
        if (data.buried_nb.size() != first) {
          break;
        }
      }
      data.buried_nb_offset[k - valid_count + 1] = uint32_t(data.buried_nb.size());
    }
  }

  if (!radiosity_serialize(data, r_blob)) {
    return false;
  }

  stats.patches = patch_count;
  stats.links = uint32_t(data.link.size());
  stats.probes = probe_count;
  stats.bricks = brick_count;
  stats.alt_patch_rows = uint32_t(data.alt_patch_recv.size());
  stats.alt_probe_rows = uint32_t(data.alt_probe_recv.size());
  stats.blob_bytes = r_blob.size();
  stats.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
  if (r_stats) {
    *r_stats = stats;
  }
  return true;
}

}  // namespace blender::eevee_game::gi
