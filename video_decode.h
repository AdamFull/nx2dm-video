#pragma once

#include "video/video_demux.h"
#include "video/video_source.h"

#include "core/foundation/strings/utf8_string_view.h"

namespace nxm::video {

[[nodiscard]] SourcePtr open_webm(nx::string_view path);

/// A CPU decoder for @p file's VP9 or AV1 track; @p path names it in logs.
[[nodiscard]] SourcePtr open_webm(const nx::shared_ptr<const WebmFile> &file,
                                  nx::string_view path);

[[nodiscard]] bool webm_is_vp9(nx::string_view path);

}
