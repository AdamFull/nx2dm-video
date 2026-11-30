
#include "core/foundation/math/names.h"
#include "framework/nxtest.h"

#include "video/video_place.h"

#include <cmath>

using nxm::video::view_box_to_ndc;
using nxm::video::world_box_to_ndc;

namespace {

constexpr f32 EPS = 1e-5f;

[[nodiscard]] bool near4(const float4 &a, const float4 &b) {
  return std::fabs(a.x - b.x) < EPS && std::fabs(a.y - b.y) < EPS &&
         std::fabs(a.z - b.z) < EPS && std::fabs(a.w - b.w) < EPS;
}
}

TEST_CASE("place: a box the size of the view fills NDC") {
  const float4 ndc =
      world_box_to_ndc({-10.f, -5.f, 10.f, 5.f}, {0.f, 0.f}, 5.f, 2.f);
  CHECK(near4(ndc, {-1.f, -1.f, 1.f, 1.f}));
}

TEST_CASE("place: a corner box lands in a corner, aspect included") {
  const float4 ndc =
      world_box_to_ndc({0.f, 0.f, 10.f, 5.f}, {0.f, 0.f}, 5.f, 2.f);
  CHECK(near4(ndc, {0.f, 0.f, 1.f, 1.f}));
}

TEST_CASE("place: the camera's eye recentres the box") {
  const float4 ndc =
      world_box_to_ndc({10.f, 20.f, 16.f, 24.f}, {10.f, 20.f}, 4.f, 1.5f);
  CHECK(near4(ndc, {0.f, 0.f, 1.f, 1.f}));
}

TEST_CASE("place: y keeps its sign so the clip is not flipped or offset") {
  const float4 below =
      world_box_to_ndc({-1.f, -5.f, 1.f, -1.f}, {0.f, 0.f}, 5.f, 1.f);
  CHECK(below.y < 0.f);
  CHECK(below.w < 0.f);
  const float4 above =
      world_box_to_ndc({-1.f, 1.f, 1.f, 5.f}, {0.f, 0.f}, 5.f, 1.f);
  CHECK(above.y > 0.f);
  CHECK(above.w > 0.f);
}

TEST_CASE("place: a layer camera's view-projection places a box as its eye "
          "and height do") {
  const float2 eye{3.f, -2.f};
  const f32 half_h = 4.f;
  const f32 aspect = 1.5f;
  const f32 half_w = half_h * aspect;
  float4x4 view_proj = float4x4::identity();
  view_proj.columns[0][0] = 1.f / half_w;
  view_proj.columns[1][1] = 1.f / half_h;
  view_proj.columns[3][0] = -eye.x / half_w;
  view_proj.columns[3][1] = -eye.y / half_h;
  const float4 box{-1.f, -3.f, 5.f, 1.f};
  CHECK(near4(view_box_to_ndc(box, view_proj),
              world_box_to_ndc(box, eye, half_h, aspect)));
}

TEST_CASE("place: a degenerate camera collapses rather than dividing by zero") {
  const float4 ndc =
      world_box_to_ndc({-1.f, -1.f, 1.f, 1.f}, {0.f, 0.f}, 0.f, 1.f);
  CHECK(ndc.y == 0.f);
  CHECK(ndc.w == 0.f);
}
