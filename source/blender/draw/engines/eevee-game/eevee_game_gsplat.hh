/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup eevee_game
 *
 * Gaussian splats. EEVEE draws them as a stochastic transparency, in the order of the points;
 * here they are alpha blended, so they are drawn far to near: a counting sort of the depth of
 * their centers, run on the GPU for every view that draws them (eevee_game_gsplat_sort.bsl.hh).
 */

#include "BLI_map.hh"
#include "BLI_math_matrix_types.hh"
#include "BLI_vector.hh"

#include "GPU_vertex_buffer.hh"

#include <memory>

namespace blender {
struct Object;
struct PointCloud;

namespace gpu {
class StorageBuf;
}

namespace eevee_game {

class GameInstance;

class GSplatSortModule {
 public:
  explicit GSplatSortModule(GameInstance &inst) : inst_(inst) {}
  ~GSplatSortModule();

  void begin_sync();
  void end_sync();

  /**
   * The draw order of a splat object: `order[rank]` is the splat drawn at that rank. Allocated
   * here, filled by `sort()`. Valid for the frame; the pointer to the pointer stays valid as
   * long as the object is synced.
   */
  gpu::VertBuf **order_get(Object *ob, uint64_t key);

  /** Sorts the splat objects of the frame for the view of `viewmat`, far to near. */
  void sort(const float4x4 &viewmat);

 private:
  struct Entry {
    Object *ob = nullptr;
    gpu::VertBufPtr order;
    /* What the draw binds: a pointer to the pointer, that the entry keeps. */
    gpu::VertBuf *order_ptr = nullptr;
    int capacity = 0;
    int last_sync = -1;
    bool synced = false;
  };

  GameInstance &inst_;
  Map<uint64_t, std::unique_ptr<Entry>> entries_;
  gpu::StorageBuf *histogram_ = nullptr;
  int sync_index_ = 0;
};

}  // namespace eevee_game
}  // namespace blender
