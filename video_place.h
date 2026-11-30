#pragma once

#include "core/foundation/core/foundation.h"

#include "core/foundation/math/names.h"

namespace nxm::video {

[[nodiscard]] inline float4 world_box_to_ndc(const float4 &world,
                                             const float2 &eye,
                                             const f32 half_h,
                                             const f32 aspect) noexcept {
  const f32 half_w = half_h * aspect;
  const f32 inv_w = half_w != 0.f ? 1.f / half_w : 0.f;
  const f32 inv_h = half_h != 0.f ? 1.f / half_h : 0.f;
  return float4((world.x - eye.x) * inv_w, (world.y - eye.y) * inv_h,
                (world.z - eye.x) * inv_w, (world.w - eye.y) * inv_h);
}

/// @p world's corners through a 2D camera's @p view_proj, as a layer's
/// packet holds it, in NDC.
[[nodiscard]] inline float4
view_box_to_ndc(const float4 &world, const float4x4 &view_proj) noexcept {
  const auto at = [&view_proj](const f32 x, const f32 y) {
    return float2(view_proj.columns[0][0] * x + view_proj.columns[1][0] * y +
                      view_proj.columns[3][0],
                  view_proj.columns[0][1] * x + view_proj.columns[1][1] * y +
                      view_proj.columns[3][1]);
  };
  const float2 lo = at(world.x, world.y);
  const float2 hi = at(world.z, world.w);
  return float4(lo.x, lo.y, hi.x, hi.y);
}
}
