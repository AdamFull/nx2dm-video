#pragma once

#include "video/video_asset.h"

#include "core/foundation/serialization/json.h"

namespace nxm::video {

/// Parses the authored versioned JSON schema. Source paths are canonical VFS
/// paths to `.webm` assets; relative paths and traversal are rejected.
[[nodiscard]] bool parse_video_clip(nx::string_view text, VideoClip &out,
                                    nx::string *error = nullptr);

/// Prefers `<path>.nxb`. Development builds fall back to authored JSON only
/// when the cooked sibling is absent; Shipping builds never fall back.
[[nodiscard]] bool load_video_clip(nx::string_view path, VideoClip &out);

/// What parse_video_clip takes, for a form to edit a clip by: the fields of
/// its "document" (docs/systems/asset-daemon.md, `assetc/formatSchema`).
[[nodiscard]] nx::json::value video_clip_schema();

} // namespace nxm::video
