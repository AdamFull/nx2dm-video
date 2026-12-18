#pragma once

#include "video/video_asset.h"
#include "video/video_source.h"
#include "video/video_webm.h"

#include "core/foundation/strings/utf8_string_view.h"

#include <span>

namespace nxm::video {

[[nodiscard]] bool read_video_file(nx::string_view path,
                                   EncodedVideo &out) noexcept;

/// A clip's bytes and their index, read and parsed once and shared by every
/// decoder of the clip; immutable, so any thread may read it.
struct WebmFile {
  EncodedVideo bytes;
  WebmIndex index;

  /// Null, having said why, when the clip cannot be read or is not WebM.
  [[nodiscard]] static nx::shared_ptr<const WebmFile>
  load(nx::string_view path) noexcept;

  [[nodiscard]] std::span<const u8>
  packet(const WebmPacket &packet) const noexcept {
    return bytes.span().subspan(nx::cast<usize>(packet.offset), packet.size);
  }
};

/// Walks the video track of a .webm, yielding each frame's compressed bytes in
/// presentation order. Demux only: no codec, so every decode path can drive it.
class WebmVideoDemux {
public:
  [[nodiscard]] bool open(nx::string_view path, nx::string_view codec,
                          nx::string_view alt = {});
  [[nodiscard]] bool open(nx::shared_ptr<const WebmFile> file,
                          nx::string_view codec, nx::string_view alt = {});

  [[nodiscard]] u32 width() const noexcept { return m_width; }
  [[nodiscard]] u32 height() const noexcept { return m_height; }
  [[nodiscard]] f64 frame_rate() const noexcept { return m_fps; }
  [[nodiscard]] f64 duration() const noexcept;
  [[nodiscard]] usize max_frame_size() const noexcept {
    return m_track != nullptr ? m_track->largest_packet : 0;
  }
  [[nodiscard]] ColourInfo colour() const noexcept { return m_colour; }
  [[nodiscard]] std::span<const u8> codec_private() const noexcept {
    return m_track != nullptr ? std::span<const u8>(m_track->codec_private.data(),
                                                    m_track->codec_private.size())
                              : std::span<const u8>{};
  }

  void restart() noexcept { m_next = 0; }

  [[nodiscard]] bool seek(f64 target_seconds);
  /// @p data stays valid while this demux holds its file.
  [[nodiscard]] bool next(const u8 *&data, long &len, f64 &pts);

private:
  nx::shared_ptr<const WebmFile> m_file;
  const WebmTrack *m_track = nullptr;
  usize m_next = 0;
  u32 m_width = 0;
  u32 m_height = 0;
  f64 m_fps = 30.0;
  ColourInfo m_colour;
};

} // namespace nxm::video
