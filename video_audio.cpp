#include "video/video_audio.h"
#include "video/video_demux.h"

#include "core/foundation/diagnostics/log.h"

#include <opus.h>
#include <vorbis/codec.h>

#include <cmath>
#include <cstring>
#include <limits>

namespace nxm::video {
namespace {

constexpr i32 OPUS_RATE = 48000;
constexpr u32 MAX_CHANNELS = 2;
// The most a single Opus packet can decode to, per channel: 120 ms at 48 kHz.
constexpr i32 OPUS_MAX_FRAME = 5760;
constexpr u64 NANOS_PER_SECOND = 1'000'000'000;

[[nodiscard]] u64 nanoseconds_to_frames(const long long nanoseconds,
                                        const u32 rate) noexcept {
  if (nanoseconds <= 0 || rate == 0)
    return 0;
  const u64 value = nx::cast<u64>(nanoseconds);
  return value / NANOS_PER_SECOND * rate +
         value % NANOS_PER_SECOND * rate / NANOS_PER_SECOND;
}

[[nodiscard]] bool frames_to_nanoseconds(const u64 frames, const u32 rate,
                                         long long &out) noexcept {
  if (rate == 0)
    return false;
  const u64 seconds = frames / rate;
  const u64 remainder = frames % rate;
  if (seconds >
      nx::cast<u64>(std::numeric_limits<long long>::max()) / NANOS_PER_SECOND)
    return false;
  const u64 nanoseconds =
      seconds * NANOS_PER_SECOND + remainder * NANOS_PER_SECOND / rate;
  if (nanoseconds > nx::cast<u64>(std::numeric_limits<long long>::max()))
    return false;
  out = nx::cast<long long>(nanoseconds);
  return true;
}

/// What the Opus and Vorbis decoders share: the track's packets in order,
/// seeking among them, and handing out what a packet decoded to.
class WebmAudioDecoder : public nxe::audio::IDecoder {
public:
  [[nodiscard]] const nxe::audio::SoundFormat &
  format() const noexcept override {
    return m_format;
  }

  u64 read(i16 *out, const u64 frames) noexcept override {
    if (!ready() || out == nullptr || frames == 0 || m_failed ||
        frames > std::numeric_limits<usize>::max() / m_format.channels)
      return 0;
    try {
      const u32 ch = m_format.channels;
      u64 produced = 0;
      while (produced < frames) {
        if (m_leftover_pos < m_leftover.size()) {
          const u64 have = (m_leftover.size() - m_leftover_pos) / ch;
          const u64 take = nx::min<u64>(have, frames - produced);
          std::memcpy(out + nx::cast<usize>(produced * ch),
                      m_leftover.data() + m_leftover_pos,
                      nx::cast<usize>(take * ch) * sizeof(i16));
          m_leftover_pos += nx::cast<usize>(take * ch);
          produced += take;
          continue;
        }
        if (m_next >= m_track->packets.size())
          break;
        m_leftover.clear();
        m_leftover_pos = 0;
        if (!decode(m_file->packet(m_track->packets[m_next++]))) {
          m_failed = true;
          break;
        }
      }
      return produced;
    } catch (...) {
      m_failed = true;
      m_resource_exhausted = true;
      return 0;
    }
  }

  [[nodiscard]] bool seek(const u64 frame) noexcept override {
    try {
      long long target_ns = 0;
      if (!ready() || (m_format.frames != 0 && frame > m_format.frames) ||
          !frames_to_nanoseconds(frame, m_format.sample_rate, target_ns))
        return false;
      restart();
      m_leftover.clear();
      m_leftover_pos = 0;
      m_failed = false;
      m_resource_exhausted = false;
      const usize at = frame != 0 ? m_track->seek(target_ns, false)
                                  : m_track->packets.size();
      if (at < m_track->packets.size()) {
        const u64 block_frame = nanoseconds_to_frames(
            m_track->packets[at].time_ns, m_format.sample_rate);
        m_next = at;
        m_drop = frame > block_frame ? frame - block_frame : 0;
      } else {
        m_next = 0;
        m_drop = m_priming;
      }
      return true;
    } catch (...) {
      m_failed = true;
      m_resource_exhausted = true;
      return false;
    }
  }

  [[nodiscard]] bool failed() const noexcept override { return m_failed; }

  [[nodiscard]] nxe::audio::DecodeError
  failure_reason() const noexcept override {
    return m_resource_exhausted ? nxe::audio::DecodeError::ResourceExhausted
                                : nxe::audio::DecodeError::Malformed;
  }

protected:
  /// The first track of @p file in @p codec with one or two channels.
  [[nodiscard]] bool find_track(nx::shared_ptr<const WebmFile> file,
                                const nx::string_view codec) {
    if (file == nullptr)
      return false;
    const WebmTrack *const track =
        file->index.find(WebmTrack::Kind::Audio, codec);
    if (track == nullptr)
      return false;
    if (track->channels < 1 || nx::cast<u64>(track->channels) > MAX_CHANNELS) {
      nx::logw("video: {} track has {} channels; the mixer takes at most {}",
               codec, track->channels, MAX_CHANNELS);
      return false;
    }
    m_file = std::move(file);
    m_track = track;
    return true;
  }

  /// Sets the format from @p channels and @p rate, and the frames dropped
  /// from the front of the track; false when the mixer cannot take it.
  [[nodiscard]] bool settle(const u32 channels, const u32 rate,
                            const u64 priming) {
    m_format.channels = channels;
    m_format.sample_rate = rate;
    m_format.frames = nanoseconds_to_frames(m_file->index.duration_ns, rate);
    m_priming = priming;
    m_drop = priming;
    return nxe::audio::is_mixable(m_format);
  }

  /// Appends @p count interleaved frames from @p pcm to what read() hands
  /// out, less those still to drop after a seek or for priming.
  template <typename Sample, typename Convert>
  void take(const Sample *pcm, u64 count, Convert &&convert) {
    const u64 drop = nx::min(m_drop, count);
    m_drop -= drop;
    pcm += nx::cast<usize>(drop) * m_format.channels;
    count -= drop;
    const usize base = m_leftover.size();
    m_leftover.resize(base + nx::cast<usize>(count) * m_format.channels);
    for (usize i = 0; i < nx::cast<usize>(count) * m_format.channels; ++i)
      m_leftover[base + i] = convert(pcm[i]);
  }

  [[nodiscard]] const WebmTrack &track() const noexcept { return *m_track; }

  [[nodiscard]] virtual bool ready() const noexcept = 0;
  /// Decodes one packet into take(); false for a packet it cannot.
  [[nodiscard]] virtual bool decode(std::span<const u8> packet) = 0;
  virtual void restart() noexcept = 0;

  nxe::audio::SoundFormat m_format;

private:
  nx::shared_ptr<const WebmFile> m_file;
  const WebmTrack *m_track = nullptr;
  usize m_next = 0;
  u64 m_priming = 0;
  u64 m_drop = 0;
  nx::vector<i16> m_leftover;
  usize m_leftover_pos = 0;
  bool m_failed = false;
  bool m_resource_exhausted = false;
};

class WebmOpusDecoder final : public WebmAudioDecoder {
public:
  ~WebmOpusDecoder() override {
    if (m_opus != nullptr)
      opus_decoder_destroy(m_opus);
  }

  [[nodiscard]] bool open(nx::shared_ptr<const WebmFile> file) {
    if (!find_track(std::move(file), "A_OPUS"))
      return false;
    const nx::vector<u8> &priv = track().codec_private;
    const u32 channels = nx::cast<u32>(track().channels);
    // OpusHead's pre-skip (bytes 10-11): encoder priming the decoder must
    // drop, which opusfile would do for us on the file path.
    if (priv.size() < 19 || std::memcmp(priv.data(), "OpusHead", 8) != 0 ||
        priv[9] != nx::cast<u8>(channels) || priv[18] != 0)
      return false;
    const u32 pre_skip =
        nx::cast<u32>(priv[10]) | (nx::cast<u32>(priv[11]) << 8);
    if (!settle(channels, nx::cast<u32>(OPUS_RATE), pre_skip))
      return false;

    int error = 0;
    m_opus = opus_decoder_create(OPUS_RATE, nx::cast<int>(channels), &error);
    if (m_opus == nullptr || error != OPUS_OK) {
      nx::logw("video: cannot init Opus decoder ({})", error);
      return false;
    }
    m_pcm.resize(nx::cast<usize>(OPUS_MAX_FRAME) * MAX_CHANNELS);
    return true;
  }

private:
  [[nodiscard]] bool ready() const noexcept override {
    return m_opus != nullptr;
  }

  void restart() noexcept override {
    opus_decoder_ctl(m_opus, OPUS_RESET_STATE);
  }

  [[nodiscard]] bool decode(const std::span<const u8> packet) override {
    const int got =
        opus_decode(m_opus, packet.data(), nx::cast<opus_int32>(packet.size()),
                    m_pcm.data(), OPUS_MAX_FRAME, 0);
    if (got < 0)
      return false;
    take(m_pcm.data(), nx::cast<u64>(got), [](const i16 s) { return s; });
    return true;
  }

  OpusDecoder *m_opus = nullptr;
  nx::vector<i16> m_pcm;
};

class WebmVorbisDecoder final : public WebmAudioDecoder {
public:
  ~WebmVorbisDecoder() override {
    if (m_synth_ready) {
      vorbis_block_clear(&m_vb);
      vorbis_dsp_clear(&m_vd);
    }
    if (m_headers_ready) {
      vorbis_comment_clear(&m_vc);
      vorbis_info_clear(&m_vi);
    }
  }

  [[nodiscard]] bool open(nx::shared_ptr<const WebmFile> file) {
    if (!find_track(std::move(file), "A_VORBIS"))
      return false;
    if (!read_headers() || m_vi.channels != track().channels ||
        m_vi.channels < 1 || nx::cast<u32>(m_vi.channels) > MAX_CHANNELS ||
        m_vi.rate <= 0 ||
        nx::cast<u64>(m_vi.rate) > std::numeric_limits<u32>::max())
      return false;
    if (!settle(nx::cast<u32>(m_vi.channels), nx::cast<u32>(m_vi.rate), 0))
      return false;

    if (vorbis_synthesis_init(&m_vd, &m_vi) != 0)
      return false;
    if (vorbis_block_init(&m_vd, &m_vb) != 0) {
      vorbis_dsp_clear(&m_vd);
      return false;
    }
    m_synth_ready = true;
    m_interleaved.resize(nx::cast<usize>(MAX_VORBIS_BLOCK) * MAX_CHANNELS);
    return true;
  }

private:
  // The most one vorbis_synthesis_pcmout hands out, per channel.
  static constexpr int MAX_VORBIS_BLOCK = 8192;

  [[nodiscard]] bool ready() const noexcept override { return m_synth_ready; }

  void restart() noexcept override { vorbis_synthesis_restart(&m_vd); }

  bool read_headers() {
    const nx::vector<u8> &priv = track().codec_private;
    const usize size = priv.size();
    if (size < 3 || priv[0] != 2) {
      nx::logw("video: Vorbis track carries no setup headers");
      return false;
    }
    usize at = 1;
    long len[2] = {0, 0};
    for (int i = 0; i < 2; ++i) {
      while (at < size && priv[at] == 255)
        len[i] += 255, ++at;
      if (at >= size)
        return false;
      len[i] += priv[at++];
    }
    const usize off0 = at;
    const usize off1 = off0 + nx::cast<usize>(len[0]);
    const usize off2 = off1 + nx::cast<usize>(len[1]);
    if (off2 > size)
      return false;

    vorbis_info_init(&m_vi);
    vorbis_comment_init(&m_vc);
    m_headers_ready = true;
    return header_in(priv.data() + off0, len[0], 1) &&
           header_in(priv.data() + off1, len[1], 0) &&
           header_in(priv.data() + off2, nx::cast<long>(size - off2), 0);
  }

  bool header_in(const unsigned char *data, const long bytes, const int bos) {
    ogg_packet op{};
    op.packet = const_cast<unsigned char *>(data);
    op.bytes = bytes;
    op.b_o_s = bos;
    op.packetno = m_packetno++;
    if (vorbis_synthesis_headerin(&m_vi, &m_vc, &op) != 0) {
      nx::logw("video: Vorbis setup header rejected");
      return false;
    }
    return true;
  }

  [[nodiscard]] bool decode(const std::span<const u8> packet) override {
    ogg_packet op{};
    op.packet = const_cast<unsigned char *>(packet.data());
    op.bytes = nx::cast<long>(packet.size());
    op.granulepos = -1;
    op.packetno = m_packetno++;
    if (vorbis_synthesis(&m_vb, &op) != 0 ||
        vorbis_synthesis_blockin(&m_vd, &m_vb) != 0)
      return false;

    const u32 ch = m_format.channels;
    float **pcm = nullptr;
    int total = 0;
    for (;;) {
      const int got = vorbis_synthesis_pcmout(&m_vd, &pcm);
      if (got < 0)
        return false;
      if (got == 0)
        return true;
      total += got;
      if (got > MAX_VORBIS_BLOCK || total > MAX_VORBIS_BLOCK || pcm == nullptr)
        return false;
      for (u32 c = 0; c < ch; ++c)
        if (pcm[c] == nullptr)
          return false;
      for (int i = 0; i < got; ++i)
        for (u32 c = 0; c < ch; ++c)
          m_interleaved[nx::cast<usize>(i) * ch + c] = pcm[c][i];
      take(m_interleaved.data(), nx::cast<u64>(got), [](const float raw) {
        const float s = std::isfinite(raw) ? nx::clamp(raw, -1.f, 1.f) : 0.f;
        return nx::cast<i16>(s * 32767.f);
      });
      if (vorbis_synthesis_read(&m_vd, got) != 0)
        return false;
    }
  }

  vorbis_info m_vi{};
  vorbis_comment m_vc{};
  vorbis_dsp_state m_vd{};
  vorbis_block m_vb{};
  bool m_headers_ready = false;
  bool m_synth_ready = false;
  ogg_int64_t m_packetno = 0;
  nx::vector<float> m_interleaved;
};

template <typename Decoder>
[[nodiscard]] nxe::audio::DecoderPtr
open_one(nx::shared_ptr<const WebmFile> file) {
  try {
    auto decoder = std::make_unique<Decoder>();
    if (!decoder->open(std::move(file)))
      return nullptr;
    return decoder;
  } catch (...) {
    return nullptr;
  }
}

} // namespace

nxe::audio::DecoderPtr open_webm_opus(const nx::string_view path) {
  return open_one<WebmOpusDecoder>(WebmFile::load(path));
}

nxe::audio::DecoderPtr open_webm_vorbis(const nx::string_view path) {
  return open_one<WebmVorbisDecoder>(WebmFile::load(path));
}

nxe::audio::DecoderPtr open_webm_audio(nx::shared_ptr<const WebmFile> file) {
  if (file == nullptr)
    return nullptr;
  if (nxe::audio::DecoderPtr opus = open_one<WebmOpusDecoder>(file))
    return opus;
  return open_one<WebmVorbisDecoder>(std::move(file));
}

nxe::audio::DecoderPtr open_webm_audio(const nx::string_view path) {
  return open_webm_audio(WebmFile::load(path));
}

nx::unique_ptr<nxe::audio::AudioStream>
open_video_audio(nx::shared_ptr<const WebmFile> file, const bool looping,
                 const f64 start_seconds) {
  nxe::audio::DecoderPtr codec = open_webm_audio(std::move(file));
  if (!codec)
    return nullptr;
  if (start_seconds > 0.0 && codec->format().sample_rate != 0)
    (void)codec->seek(
        nx::cast<u64>(start_seconds * codec->format().sample_rate));
  auto stream = nx::make_unique<nxe::audio::AudioStream>();
  if (!stream->open(std::move(codec), 1.f, looping))
    return nullptr;
  stream->pump();
  return stream;
}

nx::unique_ptr<nxe::audio::AudioStream>
open_video_audio(const nx::string_view path, const bool looping,
                 const f64 start_seconds) {
  return open_video_audio(WebmFile::load(path), looping, start_seconds);
}

} // namespace nxm::video
