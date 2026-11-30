#include "assetc/cooker_registry.h"

#include "video/video_asset.h"
#include "video/video_clip.h"

#include "core/foundation/platform/filesystem.h"
#include "core/foundation/serialization/json_document.h"
#include "core/foundation/strings/format.h"

namespace assetc {
namespace {

namespace fs = nx::fs;

inline constexpr nx::asset_contract::Format VIDEO_FORMATS[] = {
    {".nxvid", ".nxvid.nxb", nxm::video::CLIP_FORMAT},
    {".webm", nxm::video::MEDIA_SUFFIX, nxm::video::MEDIA_FORMAT},
};

[[nodiscard]] bool write(const CookContext &context,
                         const nx::vector<u8> &bytes) {
  return !bytes.empty() && static_cast<bool>(fs::file_write_atomic(
                               context.output, {bytes.data(), bytes.size()}));
}

[[nodiscard]] bool cook_clip(const CookContext &context, CookOutputs &) {
  const auto text = read_source_text(context, context.source);
  if (!text)
    return false;
  const auto normalized = nx::json::normalize_asset_document(text->view());
  if (!normalized)
    return false;
  nxm::video::VideoClip clip;
  nx::string error;
  if (!nxm::video::parse_video_clip(normalized->view(), clip, &error)) {
    context.report(
        nx::format("video clip '{}' is invalid: {}", context.source, error));
    return false;
  }
  return write(context, nxm::video::encode_video_clip(clip));
}

[[nodiscard]] bool cook_media(const CookContext &context, CookOutputs &) {
  const auto encoded = read_source(context, context.source);
  if (!encoded)
    return false;
  nx::string error;
  const auto cooked =
      nxm::video::encode_video_media({encoded->data(), encoded->size()}, error);
  if (!cooked) {
    context.report(
        nx::format("WebM '{}' is invalid: {}", context.source, error));
    return false;
  }
  return write(context, cooked.value());
}

[[nodiscard]] bool cook_video(const CookContext &context,
                              CookOutputs &outputs) {
  if (context.source.ends_with(".nxvid"))
    return cook_clip(context, outputs);
  if (context.source.ends_with(".webm"))
    return cook_media(context, outputs);
  return false;
}

[[nodiscard]] nx::json::value describe_video(const nx::string_view extension) {
  return extension == ".nxvid" ? nxm::video::video_clip_schema()
                               : nx::json::value();
}

} // namespace

bool nx_assetc_register_video(CookerRegistry &registry, nx::string &error) {
  return registry.add({.name = "video",
                       .formats = VIDEO_FORMATS,
                       .version = 1,
                       .cook = cook_video,
                       .describe = describe_video},
                      error);
}

} // namespace assetc
