/* SPDX-FileCopyrightText: 2026 UPBGE Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/**
 * SSGI denoise, second stage: temporal accumulation at half resolution.
 *
 * The trace rotates its noise every frame, so successive frames see different rays. Each texel
 * blends the spatially filtered bounce of this frame with its history, reprojected through the
 * camera of the previous frame:
 * - the history is rejected where its depth does not match the reprojected one (disocclusion,
 *   or an object that moved: only the camera is reprojected);
 * - it is clamped to the spread of this frame's 3x3 neighbourhood, so a change of the lighting
 *   or a moving object does not leave a trail (not in F12: its samples are the same image, and
 *   the clamp to a noisy neighbourhood keeps part of the noise);
 * - the blend weight is 1 / n over the n frames accumulated, down to 1 / max_count: a plain
 *   average while the history builds up, then an exponential one.
 *
 * Writes the result twice: the output the lighting pass reads, and the history of the next
 * frame, with its linear depth and frame count.
 *
 * Local group 8x8.
 */

#include "infos/eevee_game_infos.hh"

COMPUTE_SHADER_CREATE_INFO(eevee_game_ssgi_temporal)

float linear_depth(float depth)
{
  return (z_planes.x * z_planes.y) / (z_planes.y - depth * (z_planes.y - z_planes.x));
}

void main()
{
  const int2 out_px = int2(gl_GlobalInvocationID.xy);
  const int2 out_res = imageSize(out_ssgi_img);
  if (any(greaterThanEqual(out_px, out_res))) {
    return;
  }

  /* Mip 1 of the pyramid: the half resolution opaque depth, conventional range. */
  const float depth = texelFetch(hiz_tx, out_px, 1).r;
  if (depth >= 1.0f) {
    imageStore(out_ssgi_img, out_px, float4(0.0f));
    imageStore(out_history_img, out_px, float4(0.0f));
    imageStore(out_meta_img, out_px, float4(0.0f));
    return;
  }
  const float lin = linear_depth(depth);

  const float4 cur = texelFetch(ssgi_cur_tx, out_px, 0);
  float4 m1 = float4(0.0f), m2 = float4(0.0f);
  for (int y = -1; y <= 1; y++) {
    for (int x = -1; x <= 1; x++) {
      const float4 v = texelFetch(ssgi_cur_tx, clamp(out_px + int2(x, y), int2(0), out_res - 1), 0);
      m1 += v;
      m2 += v * v;
    }
  }
  m1 *= 1.0f / 9.0f;
  m2 *= 1.0f / 9.0f;
  const float4 sigma = sqrt(max(m2 - m1 * m1, float4(0.0f)));

  float count = 0.0f;
  float4 history = cur;
  if (use_history != 0) {
    /* Where this texel's surface was on the previous frame's screen. */
    const float2 uv = (float2(out_px) + 0.5f) / float2(out_res);
    const float4 ws = viewprojinv * float4(uv * 2.0f - 1.0f, depth * 2.0f - 1.0f, 1.0f);
    const float4 clip = viewproj_prev * float4(ws.xyz / ws.w, 1.0f);
    const float3 prev = (clip.xyz / clip.w) * 0.5f + 0.5f;
    if (all(greaterThan(prev.xy, float2(0.0f))) && all(lessThan(prev.xy, float2(1.0f)))) {
      const int2 prev_px = clamp(int2(prev.xy * float2(out_res)), int2(0), out_res - 1);
      const float2 meta = texelFetch(history_meta_tx, prev_px, 0).xy;
      const float prev_lin = linear_depth(prev.z);
      if (meta.y > 0.0f && abs(meta.x - prev_lin) < 0.05f * prev_lin + 0.02f) {
        count = meta.y;
        history = textureLod(history_tx, prev.xy, 0.0f);
      }
    }
  }
  if (clamp_sigma > 0.0f) {
    history = clamp(history, m1 - sigma * clamp_sigma, m1 + sigma * clamp_sigma);
  }

  count = min(count + 1.0f, max_count);
  const float4 result = mix(history, cur, 1.0f / count);
  imageStore(out_ssgi_img, out_px, result);
  imageStore(out_history_img, out_px, result);
  imageStore(out_meta_img, out_px, float4(lin, count, 0.0f, 0.0f));
}
