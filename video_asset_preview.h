#pragma once

#if NX_WITH_EDITOR
#include "app/debug/asset_previews.h"

#include "core/foundation/core/callable.h"
#include "core/foundation/strings/utf8_string.h"

#include "core/foundation/math/names.h"

namespace nxm::video {

/// What the video module knows of a player's clip.
struct VideoStatus {
  /// Why the clip, or its newest reload, did not open; empty when it did.
  nx::string error;
  /// The picture's size once a frame of the clip shows; 0 until then.
  u32 width = 0;
  u32 height = 0;
  /// Seconds the clip lasts; 0 when unknown.
  f64 duration = 0.0;
};

using VideoStatusFn =
    nx::function<VideoStatus(const nxe::scene::Scene &, nxe::scene::Entity)>;

/// How tall a preview's picture stands in its scene.
inline constexpr f32 PREVIEW_HEIGHT = 2.f;

/// The world rect, centred on the origin and PREVIEW_HEIGHT tall, that a
/// @p width by @p height picture fills.
[[nodiscard]] float4 preview_rect(u32 width, u32 height) noexcept;

/// Previews `.nxvid` descriptors and `.webm` clips (docs/systems/editor.md,
/// "Asset previews") as a world-space player, through @p status: it loops,
/// pauses and seeks, but has no speed, as the clock follows its sound.
[[nodiscard]] nxe::AssetPreviewKind asset_preview_kind(VideoStatusFn status);

} // namespace nxm::video
#endif
