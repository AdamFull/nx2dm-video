#include "video/video_webm.h"

#include "video/video_asset.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

namespace nxm::video {
namespace {

[[nodiscard]] bool fail(nx::string &error, const nx::string_view message) {
  error = nx::string(message);
  return false;
}

// A packet costs sizeof(WebmPacket) in the index whatever its own size; this
// bounds a document of tiny laced frames to an index of about 100 MiB.
constexpr usize MAX_WEBM_PACKETS = 1u << 22;

[[nodiscard]] bool supported_video_codec(const WebmTrack &track) noexcept {
  return track.is("V_VP9") || track.is("V_AV01") || track.is("V_AV1");
}

// The decoders take 8-bit 4:2:0 alone: AV1's av1C says so of a track.
[[nodiscard]] bool av1_config_decodes(const u8 *const config,
                                      const usize size) noexcept {
  if (config == nullptr || size < 4 || config[0] != 0x81)
    return false;
  const u8 format = config[2];
  const bool high_bitdepth = (format & 0x40) != 0;
  const bool monochrome = (format & 0x10) != 0;
  const bool subsampled = (format & 0x0C) == 0x0C;
  return !high_bitdepth && !monochrome && subsampled;
}

// VP9 profile 0, from a frame's first byte, is 8-bit 4:2:0 and nothing else.
[[nodiscard]] bool vp9_frame_decodes(const u8 first) noexcept {
  const u32 marker = first >> 6;
  const u32 profile = ((first >> 5) & 1u) | (((first >> 4) & 1u) << 1);
  return marker == 2 && profile == 0;
}

[[nodiscard]] bool vorbis_header(const u8 *const data, const usize size,
                                 const u8 kind) noexcept {
  return size >= 7 && data != nullptr && data[0] == kind &&
         std::memcmp(data + 1, "vorbis", 6) == 0;
}

[[nodiscard]] bool validate_audio_private(const WebmTrack &track,
                                          nx::string &error) {
  const usize size = track.codec_private.size();
  const u8 *const data = size != 0 ? track.codec_private.data() : nullptr;
  const long long channels = track.channels;
  if (track.is("A_OPUS")) {
    if (data == nullptr || size < 19 || std::memcmp(data, "OpusHead", 8) != 0 ||
        nx::cast<long long>(data[9]) != channels || data[18] != 0)
      return fail(error, "the WebM Opus setup header is invalid");
    return true;
  }
  if (!track.is("A_VORBIS"))
    return fail(error, "the WebM audio codec is not Opus or Vorbis");
  if (data == nullptr || size < 3 || data[0] != 2)
    return fail(error, "the WebM Vorbis setup headers are invalid");

  usize at = 1;
  usize lengths[2] = {};
  for (usize &length : lengths) {
    while (at < size && data[at] == 255) {
      if (length > MAX_VIDEO_CODEC_PRIVATE_BYTES - 255)
        return fail(error, "the WebM Vorbis setup headers are invalid");
      length += 255;
      ++at;
    }
    if (at >= size)
      return fail(error, "the WebM Vorbis setup headers are invalid");
    length += data[at++];
  }
  if (lengths[0] > size - at)
    return fail(error, "the WebM Vorbis setup headers are truncated");
  const usize second = at + lengths[0];
  if (lengths[1] > size - second)
    return fail(error, "the WebM Vorbis setup headers are truncated");
  const usize third = second + lengths[1];
  if (!vorbis_header(data + at, lengths[0], 1) ||
      !vorbis_header(data + second, lengths[1], 3) ||
      !vorbis_header(data + third, size - third, 5) || lengths[0] < 16 ||
      nx::cast<long long>(data[at + 11]) != channels)
    return fail(error, "the WebM Vorbis setup headers are invalid");
  const u32 sample_rate = nx::cast<u32>(data[at + 12]) |
                          (nx::cast<u32>(data[at + 13]) << 8) |
                          (nx::cast<u32>(data[at + 14]) << 16) |
                          (nx::cast<u32>(data[at + 15]) << 24);
  if (sample_rate == 0)
    return fail(error, "the WebM Vorbis sample rate is invalid");
  return true;
}

void read_track(const mkvparser::Track &track, WebmTrack &out) {
  out.kind = track.GetType() == mkvparser::Track::kVideo
                 ? WebmTrack::Kind::Video
                 : WebmTrack::Kind::Audio;
  out.number = track.GetNumber();
  if (const char *const codec = track.GetCodecId(); codec != nullptr)
    out.codec = nx::string(codec);
  size_t private_size = 0;
  const u8 *const priv = track.GetCodecPrivate(private_size);
  if (priv != nullptr && private_size != 0)
    out.codec_private.assign(priv, priv + private_size);
  if (out.kind == WebmTrack::Kind::Video) {
    const auto &video = static_cast<const mkvparser::VideoTrack &>(track);
    out.width = video.GetWidth();
    out.height = video.GetHeight();
    out.frame_rate = video.GetFrameRate();
    const mkvparser::Colour *const colour = video.GetColour();
    out.matrix = colour != nullptr ? colour->matrix_coefficients
                                   : mkvparser::Colour::kValueNotPresent;
    out.range =
        colour != nullptr ? colour->range : mkvparser::Colour::kValueNotPresent;
  } else {
    const auto &audio = static_cast<const mkvparser::AudioTrack &>(track);
    out.channels = audio.GetChannels();
    out.sample_rate = audio.GetSamplingRate();
  }
}

[[nodiscard]] WebmTrack *track_of(nx::vector<WebmTrack> &tracks,
                                  const long long number) noexcept {
  for (WebmTrack &track : tracks)
    if (track.number == number)
      return &track;
  return nullptr;
}

} // namespace

usize WebmTrack::seek(const long long time_ns, const bool key) const noexcept {
  const auto after = std::upper_bound(
      packets.begin(), packets.end(), time_ns,
      [](const long long t, const WebmPacket &p) { return t < p.time_ns; });
  usize at = nx::cast<usize>(after - packets.begin());
  if (at == 0)
    return packets.size();
  --at;
  while (key && !packets[at].key) {
    if (at == 0)
      return packets.size();
    --at;
  }
  while (at > 0 && packets[at - 1].time_ns == packets[at].time_ns &&
         packets[at - 1].key == packets[at].key)
    --at;
  return at;
}

const WebmTrack *WebmIndex::find(const WebmTrack::Kind kind,
                                 const nx::string_view codec,
                                 const nx::string_view alt) const noexcept {
  for (const WebmTrack &track : tracks)
    if (track.kind == kind &&
        (track.is(codec) || (!alt.empty() && track.is(alt))))
      return &track;
  return nullptr;
}

bool index_webm(const std::span<const u8> bytes, WebmIndex &out,
                nx::string &error) noexcept {
  out.duration_ns = -1;
  out.tracks.clear();
  error.clear();
  if (bytes.empty())
    return fail(error, "the WebM payload is empty");
  try {
    MemoryReader reader(bytes);
    mkvparser::EBMLHeader header;
    long long position = 0;
    if (header.Parse(&reader, position) < 0 || header.m_docType == nullptr ||
        std::strcmp(header.m_docType, "webm") != 0)
      return fail(error, "the payload is not a WebM document");

    mkvparser::Segment *raw_segment = nullptr;
    if (mkvparser::Segment::CreateInstance(&reader, position, raw_segment) <
            0 ||
        raw_segment == nullptr)
      return fail(error, "the WebM segment cannot be opened");
    const std::unique_ptr<mkvparser::Segment> segment(raw_segment);
    // mkvparser reads a segment cut short as one of unknown size, which only
    // a live stream writes.
    long size_length = 0;
    const long long declared =
        mkvparser::ReadUInt(&reader, segment->m_element_start + 4, size_length);
    if (declared >= 0 && size_length > 0 && size_length <= 8 &&
        declared != (1LL << (7 * size_length)) - 1 &&
        segment->m_start + declared > nx::cast<long long>(bytes.size()))
      return fail(error, "the WebM document ends before its segment does");
    if (segment->Load() < 0)
      return fail(error, "the WebM segment is truncated or malformed");
    out.duration_ns = segment->GetDuration();

    const mkvparser::Tracks *const tracks = segment->GetTracks();
    if (tracks == nullptr)
      return fail(error, "the WebM document has no tracks");
    for (unsigned long i = 0; i < tracks->GetTracksCount(); ++i) {
      const mkvparser::Track *const track = tracks->GetTrackByIndex(i);
      if (track == nullptr || track->GetNumber() <= 0)
        return fail(error, "the WebM document has invalid track metadata");
      size_t private_size = 0;
      (void)track->GetCodecPrivate(private_size);
      if (private_size > MAX_VIDEO_CODEC_PRIVATE_BYTES)
        return fail(error, "a WebM codec-private payload is too large");
      if (track->GetType() != mkvparser::Track::kVideo &&
          track->GetType() != mkvparser::Track::kAudio)
        continue;
      if (track_of(out.tracks, track->GetNumber()) != nullptr)
        return fail(error, "two WebM tracks share a number");
      WebmTrack read;
      read_track(*track, read);
      out.tracks.push_back(std::move(read));
    }

    usize packets = 0;
    for (const mkvparser::Cluster *cluster = segment->GetFirst();
         cluster != nullptr && !cluster->EOS();
         cluster = segment->GetNext(cluster)) {
      const mkvparser::BlockEntry *entry = nullptr;
      long status = cluster->GetFirst(entry);
      while (status >= 0 && entry != nullptr && !entry->EOS()) {
        const mkvparser::Block *const block = entry->GetBlock();
        WebmTrack *const track =
            block != nullptr ? track_of(out.tracks, block->GetTrackNumber())
                             : nullptr;
        if (track != nullptr) {
          const int count = block->GetFrameCount();
          if (count <= 0)
            return fail(error, "a WebM block has no frames");
          // seek() searches by time, so a block stamped before its
          // predecessor keeps the predecessor's time.
          const long long time = track->packets.empty()
                                     ? block->GetTime(cluster)
                                     : nx::max(block->GetTime(cluster),
                                               track->packets.back().time_ns);
          packets += nx::cast<usize>(count);
          if (packets > MAX_WEBM_PACKETS)
            return fail(error, "the WebM document has too many packets");
          for (int i = 0; i < count; ++i) {
            const mkvparser::Block::Frame &frame = block->GetFrame(i);
            if (frame.len <= 0 ||
                nx::cast<usize>(frame.len) > MAX_VIDEO_PACKET_BYTES)
              return fail(error, "a WebM packet has an invalid size");
            if (frame.pos < 0 || nx::cast<u64>(frame.pos) > bytes.size() ||
                nx::cast<u64>(frame.len) >
                    bytes.size() - nx::cast<u64>(frame.pos))
              return fail(error, "a WebM packet is truncated");
            track->packets.push_back({.offset = nx::cast<u64>(frame.pos),
                                      .size = nx::cast<u32>(frame.len),
                                      .key = block->IsKey(),
                                      .time_ns = time});
            track->largest_packet =
                nx::max(track->largest_packet, nx::cast<usize>(frame.len));
          }
        }
        const mkvparser::BlockEntry *next = nullptr;
        status = cluster->GetNext(entry, next);
        entry = next;
      }
      if (status < 0)
        return fail(error, "the WebM cluster structure is malformed");
    }
    return true;
  } catch (...) {
    return fail(error, "resource exhaustion while reading WebM");
  }
}

bool validate_webm(const std::span<const u8> bytes,
                   nx::string &error) noexcept {
  error.clear();
  if (bytes.empty())
    return fail(error, "the WebM payload is empty");
  if (bytes.size() > MAX_ENCODED_VIDEO_BYTES)
    return fail(error, "the WebM payload exceeds the encoded-size limit");

  try {
    WebmIndex index;
    if (!index_webm(bytes, index, error))
      return false;
    const WebmTrack *video = nullptr;
    bool found_media_packet = false;
    for (const WebmTrack &track : index.tracks) {
      found_media_packet = found_media_packet || !track.packets.empty();
      if (track.kind == WebmTrack::Kind::Audio) {
        if (!track.is("A_OPUS") && !track.is("A_VORBIS"))
          return fail(error, "the WebM audio codec is not Opus or Vorbis");
        if (track.channels < 1 || track.channels > 2)
          return fail(error,
                      "the WebM audio track must have one or two channels");
        if (!validate_audio_private(track, error))
          return false;
        continue;
      }
      if (!supported_video_codec(track))
        return fail(error, "the WebM video codec is not VP9 or AV1");
      if (video != nullptr)
        return fail(error, "the WebM document has more than one video track");
      if (!track.is("V_VP9") && !av1_config_decodes(track.codec_private.data(),
                                                    track.codec_private.size()))
        return fail(error,
                    "the WebM AV1 track is not 8-bit 4:2:0, or does not say");
      if (track.width <= 0 || track.height <= 0 ||
          !valid_video_dimensions(nx::cast<u64>(track.width),
                                  nx::cast<u64>(track.height)))
        return fail(error, "the WebM video dimensions are invalid");
      if (std::isfinite(track.frame_rate) &&
          track.frame_rate > MAX_VIDEO_FRAME_RATE)
        return fail(error, "the WebM frame rate exceeds the runtime limit");
      video = &track;
    }
    if (video == nullptr)
      return fail(error, "the WebM document has no video track");
    if (!found_media_packet)
      return fail(error, "the WebM media tracks have no packets");
    if (video->is("V_VP9"))
      for (const WebmPacket &packet : video->packets)
        if (!vp9_frame_decodes(bytes[nx::cast<usize>(packet.offset)]))
          return fail(error, "the WebM VP9 stream is not profile 0 "
                             "(8-bit 4:2:0)");
    return true;
  } catch (...) {
    return fail(error, "resource exhaustion while validating WebM");
  }
}

} // namespace nxm::video
