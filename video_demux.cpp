#include "video/video_demux.h"

#include "core/foundation/diagnostics/log.h"
#include "core/foundation/serialization/asset_policy.h"
#include "core/foundation/vfs/vfs.h"

#include <cmath>
#include <limits>
#include <utility>

namespace nxm::video {
namespace {

[[nodiscard]] constexpr bool ends_with(const nx::string_view value,
                                       const nx::string_view suffix) noexcept {
  return value.size() >= suffix.size() &&
         value.substr(value.size() - suffix.size()) == suffix;
}

[[nodiscard]] ColourInfo classify_colour(const WebmTrack &track,
                                         const u32 height) {
  ColourInfo out;
  switch (track.matrix) {
  case 1:
    out.matrix = ColourMatrix::BT709;
    break;
  case 4:
  case 5:
  case 6:
    out.matrix = ColourMatrix::BT601;
    break;
  case 9:
  case 10:
    out.matrix = ColourMatrix::BT2020;
    break;
  default:
    out.matrix = height >= 720 ? ColourMatrix::BT709 : ColourMatrix::BT601;
    break;
  }
  out.full_range = track.range == 2;
  return out;
}

} // namespace

bool read_video_file(const nx::string_view path, EncodedVideo &out) noexcept {
  try {
    const bool explicit_cooked = ends_with(path, ".nxb");
    const nx::string cooked =
        explicit_cooked ? nx::string(path) : cooked_video_path(path);
    const nx::vfs::FileInfo cooked_info = nx::vfs::stat(cooked.view());
    if (cooked_info.exists) {
      if (cooked_info.is_directory ||
          cooked_info.size > MAX_COOKED_VIDEO_BYTES) {
        nx::logw("video: cooked media '{}' exceeds the size limit", cooked);
        return false;
      }
      auto bytes = nx::vfs::read(cooked.view());
      EncodedVideo decoded;
      if (!bytes || !decode_video_media(std::move(bytes.value()), decoded)) {
        nx::logw("video: cooked media '{}' is malformed", cooked);
        return false;
      }
      out = std::move(decoded);
      return true;
    }
    if (explicit_cooked || !nx::asset_policy::can_fallback_to_authored_source(
                               cooked_info.exists)) {
      nx::logw("video: no cooked media at '{}'", cooked);
      return false;
    }

    const nx::vfs::FileInfo info = nx::vfs::stat(path);
    if (!info.exists || info.is_directory) {
      nx::logw("video: cannot read authored media '{}'", path);
      return false;
    }
    if (info.size > MAX_ENCODED_VIDEO_BYTES) {
      nx::logw("video: authored media '{}' exceeds the size limit", path);
      return false;
    }
    auto bytes = nx::vfs::read(nx::vfs::path_view(path));
    if (!bytes) {
      nx::logw("video: cannot read '{}'", path);
      return false;
    }
    if (bytes->size() > MAX_ENCODED_VIDEO_BYTES) {
      nx::logw("video: '{}' exceeds the encoded-size limit", path);
      return false;
    }
    EncodedVideo decoded;
    decoded.storage = std::move(bytes.value());
    decoded.payload_size = decoded.storage.size();
    out = std::move(decoded);
    return true;
  } catch (...) {
    return false;
  }
}

nx::shared_ptr<const WebmFile> WebmFile::load(const nx::string_view path) noexcept {
  try {
    nx::shared_ptr<WebmFile> file = nx::make_shared<WebmFile>();
    if (!read_video_file(path, file->bytes))
      return nullptr;
    nx::string error;
    if (!index_webm(file->bytes.span(), file->index, error)) {
      nx::logw("video: '{}': {}", path, error);
      return nullptr;
    }
    return file;
  } catch (...) {
    nx::logw("video: '{}' exhausted resources while opening", path);
    return nullptr;
  }
}

bool WebmVideoDemux::open(const nx::string_view path,
                          const nx::string_view codec,
                          const nx::string_view alt) {
  nx::shared_ptr<const WebmFile> file = WebmFile::load(path);
  return file != nullptr && open(std::move(file), codec, alt);
}

bool WebmVideoDemux::open(nx::shared_ptr<const WebmFile> file,
                          const nx::string_view codec,
                          const nx::string_view alt) {
  m_file = {};
  m_track = nullptr;
  m_next = 0;
  m_width = 0;
  m_height = 0;
  m_fps = 30.0;
  m_colour = {};
  if (file == nullptr)
    return false;
  const WebmTrack *const video =
      file->index.find(WebmTrack::Kind::Video, codec, alt);
  if (video == nullptr)
    return false;
  if (video->width <= 0 || video->height <= 0 ||
      !valid_video_dimensions(nx::cast<u64>(video->width),
                              nx::cast<u64>(video->height))) {
    nx::logw("video: a clip has unusable dimensions or track metadata");
    return false;
  }
  const f64 fps = video->frame_rate;
  if (std::isfinite(fps) && fps > MAX_VIDEO_FRAME_RATE) {
    nx::logw("video: a clip declares an unusable frame rate ({})", fps);
    return false;
  }
  if (video->packets.empty())
    return false;
  m_width = nx::cast<u32>(video->width);
  m_height = nx::cast<u32>(video->height);
  m_fps = std::isfinite(fps) && fps > 0.0 ? fps : 30.0;
  m_colour = classify_colour(*video, m_height);
  m_track = video;
  m_file = std::move(file);
  return true;
}

f64 WebmVideoDemux::duration() const noexcept {
  return m_file != nullptr
             ? nx::max(nx::cast<f64>(m_file->index.duration_ns) / 1e9, 0.0)
             : 0.0;
}

bool WebmVideoDemux::seek(const f64 target_seconds) {
  if (m_track == nullptr || !std::isfinite(target_seconds) ||
      target_seconds < 0.0 ||
      target_seconds >
          nx::cast<f64>(std::numeric_limits<long long>::max()) / 1e9)
    return false;
  const usize at =
      m_track->seek(nx::cast<long long>(target_seconds * 1e9), true);
  m_next = at < m_track->packets.size() ? at : 0;
  return true;
}

bool WebmVideoDemux::next(const u8 *&data, long &len, f64 &pts) {
  data = nullptr;
  len = 0;
  pts = 0.0;
  if (m_track == nullptr || m_next >= m_track->packets.size())
    return false;
  const WebmPacket &packet = m_track->packets[m_next++];
  const std::span<const u8> bytes = m_file->packet(packet);
  data = bytes.data();
  len = nx::cast<long>(bytes.size());
  pts = nx::max(nx::cast<f64>(packet.time_ns) / 1e9, 0.0);
  return true;
}

} // namespace nxm::video
