#include "video/video_asset_preview.h"

#if NX_WITH_EDITOR
#include "video/video_component.h"

#include "scene/scene.h"

#include <cmath>
#include <utility>

namespace nxm::video {

namespace {

void describe(const VideoStatusFn &status, nxe::scene::Scene &scene,
              const nxe::scene::Entity e, nxe::AssetPreviewState &out) {
  VideoPlayer *const player = scene.registry().try_get<VideoPlayer>(e);
  if (player == nullptr)
    return;
  const VideoStatus known = status(scene, e);
  out.error = known.error;
  if (known.width == 0 || known.height == 0) {
    if (!out.error.empty())
      out.status = nxe::AssetPreviewState::Status::Failed;
    return;
  }
  out.status = nxe::AssetPreviewState::Status::Shown;
  out.controls = nxe::AssetPreviewControl::Loop |
                 nxe::AssetPreviewControl::Pause |
                 nxe::AssetPreviewControl::Seek;
  player->rect = preview_rect(known.width, known.height);
  out.lo = {player->rect.x, player->rect.y};
  out.hi = {player->rect.z, player->rect.w};
  f64 time = nx::max(player->position, 0.0);
  if (known.duration > 0.0) {
    out.duration = nx::cast<f32>(known.duration);
    time = player->looping ? std::fmod(time, known.duration)
                           : nx::min(time, known.duration);
  }
  out.time = nx::cast<f32>(time);
}

void apply(nxe::scene::Scene &scene, const nxe::scene::Entity e,
           const nxe::AssetPreviewChoice &choice) {
  VideoPlayer *const player = scene.registry().try_get<VideoPlayer>(e);
  if (player == nullptr)
    return;
  player->looping = choice.loop;
  player->paused = choice.paused;
  if (choice.seek.has_value())
    player->seek_to = nx::cast<f64>(*choice.seek);
}

} // namespace

float4 preview_rect(const u32 width, const u32 height) noexcept {
  const f32 half_h = PREVIEW_HEIGHT * 0.5f;
  const f32 half_w = height != 0
                         ? half_h * nx::cast<f32>(width) / nx::cast<f32>(height)
                         : half_h;
  return {-half_w, -half_h, half_w, half_h};
}

nxe::AssetPreviewKind asset_preview_kind(VideoStatusFn status) {
  nxe::AssetPreviewKind kind;
  kind.suffixes.push_back(nx::string(".nxvid"));
  kind.suffixes.push_back(nx::string(".webm"));
  kind.spawn = nxe::AssetPreviewKind::Spawn(
      [](nxe::scene::Scene &scene, const nx::string_view path) {
        const nxe::scene::Entity e = scene.create_node("video preview");
        VideoPlayer &player = scene.registry().emplace<VideoPlayer>(e);
        player.clip = nx::string(path);
        player.fullscreen = false;
        player.world_space = true;
        // Nothing shows until the picture's aspect sizes it.
        player.rect = float4{0.f};
        return e;
      });
  kind.describe = nxe::AssetPreviewKind::Describe(
      [status = std::move(status)](
          nxe::scene::Scene &scene, const nxe::scene::Entity e,
          nxe::AssetPreviewState &out) { describe(status, scene, e, out); });
  kind.apply = nxe::AssetPreviewKind::Apply(apply);
  return kind;
}

} // namespace nxm::video
#endif
