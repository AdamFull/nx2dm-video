#pragma once

#include "video/video_asset.h"

#include "core/foundation/core/foundation.h"
#include "core/foundation/strings/utf8_string.h"
#include "core/foundation/strings/utf8_string_view.h"

#include "mkvparser/mkvparser.h"

#include <cstring>
#include <span>

namespace nxm::video {

class MemoryReader final : public mkvparser::IMkvReader {
public:
  explicit MemoryReader(const std::span<const u8> bytes) noexcept
      : m_data(bytes.data()), m_size(nx::cast<long long>(bytes.size())) {}
  MemoryReader(const u8 *data, const long long size) noexcept
      : m_data(data), m_size(nx::max(size, 0ll)) {}

  int Read(const long long pos, const long len,
           unsigned char *const buffer) override {
    if (pos < 0 || len < 0 || pos > m_size || len > m_size - pos)
      return -1;
    if (len == 0)
      return 0;
    if (buffer == nullptr || m_data == nullptr)
      return -1;
    std::memcpy(buffer, m_data + pos, nx::cast<usize>(len));
    return 0;
  }

  int Length(long long *const total, long long *const available) override {
    if (total != nullptr)
      *total = m_size;
    if (available != nullptr)
      *available = m_size;
    return 0;
  }

private:
  const u8 *m_data = nullptr;
  long long m_size = 0;
};

/// One frame of a track: its bytes in the file and the time of its block.
struct WebmPacket {
  u64 offset = 0;
  u32 size = 0;
  bool key = false;
  long long time_ns = 0;
};

struct WebmTrack {
  enum class Kind : u8 { Video, Audio };
  Kind kind = Kind::Video;
  long long number = 0;
  nx::string codec;
  nx::vector<u8> codec_private;
  long long width = 0;
  long long height = 0;
  /// 0 where the track does not say.
  f64 frame_rate = 0.0;
  /// The Colour element's values; mkvparser::Colour::kValueNotPresent where
  /// absent.
  long long matrix = -1;
  long long range = -1;
  long long channels = 0;
  f64 sample_rate = 0.0;
  /// In file order, never going back in time.
  nx::vector<WebmPacket> packets;
  usize largest_packet = 0;

  [[nodiscard]] bool is(nx::string_view id) const noexcept {
    return codec.view() == id;
  }
  /// The first packet of the last block at or before @p time_ns, or of the
  /// last key block when @p key; packets.size() when there is none.
  [[nodiscard]] usize seek(long long time_ns, bool key) const noexcept;
};

/// A WebM document's video and audio tracks with every packet located, so
/// whoever reads it walks a list instead of the container.
struct WebmIndex {
  /// Below zero where the segment does not say.
  long long duration_ns = -1;
  nx::vector<WebmTrack> tracks;

  [[nodiscard]] const WebmTrack *find(WebmTrack::Kind kind,
                                      nx::string_view codec,
                                      nx::string_view alt = {}) const noexcept;
};

/// Indexes @p bytes, failing with @p error for a document that is not WebM,
/// a track without a number, or a video or audio packet that is empty, larger
/// than MAX_VIDEO_PACKET_BYTES or outside the bytes.
[[nodiscard]] bool index_webm(std::span<const u8> bytes, WebmIndex &out,
                              nx::string &error) noexcept;

/// Performs host-side structural validation of a WebM asset. It accepts the
/// codecs the runtime can decode (VP9/AV1 video and optional Opus/Vorbis audio)
/// and reads every relevant packet so truncated or oversized sources fail cook.
[[nodiscard]] bool validate_webm(std::span<const u8> bytes,
                                 nx::string &error) noexcept;

} // namespace nxm::video
