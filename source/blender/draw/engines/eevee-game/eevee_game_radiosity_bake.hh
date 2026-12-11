/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * Radiosity bake of a scene (SCENE_OT_eevee_game_gi_bake): the static geometry of the evaluated
 * depsgraph with the diffuse albedo and the emission of its materials, baked into the blob the
 * RadiosityModule loads, stored on the scene as a byte ID property.
 *
 * Static: visible meshes whose game physics is neither dynamic, rigid body, soft body, character
 * nor sensor, whose material is not blended (transparent), and without a `gi_exclude` custom
 * property set on the object.
 */

#include <functional>
#include <string>

namespace blender {
struct Depsgraph;
struct Main;
struct Scene;
}  // namespace blender

namespace blender::eevee_game {

struct RadiosityBakeJob;

/** Main thread: collects the geometry. Null, with the reason in r_report, when there is none. */
RadiosityBakeJob *radiosity_bake_job_create(Depsgraph *depsgraph,
                                            Scene *scene,
                                            std::string &r_report);
/** Main thread: estimates the size of the bake before running it. r_report gets the estimate, or,
 * when it does not fit the limits or the memory of this computer (false), why and which sizes do. */
bool radiosity_bake_job_check(RadiosityBakeJob *job, std::string &r_report);
/** Any thread: the bake itself. `progress` gets the done fraction, false cancels the bake. */
void radiosity_bake_job_run(RadiosityBakeJob *job,
                            const std::function<bool(float)> &progress = {});
/** Main thread: stores the blob on the original scene. r_report gets the summary of the bake, or
 * why it failed (false). */
bool radiosity_bake_job_finish(RadiosityBakeJob *job, Scene *scene, std::string &r_report);
void radiosity_bake_job_free(RadiosityBakeJob *job);

/** Removes the bake of the scene. */
void radiosity_bake_clear(Scene *scene);

}  // namespace blender::eevee_game
