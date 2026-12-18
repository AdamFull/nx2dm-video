#include "video/video_hw.h"

#include "core/foundation/diagnostics/log.h"

#include <cmath>
#include <limits>

namespace nxm::video {

#if defined(NX_RHI_VULKAN)
}

#include "nx/gfx/video/client.h"
#include "nx/gfx/video/decoder.h"

#include "video/video_demux.h"

namespace gfx = nx::gfx;

namespace nxm::video {
namespace {

// The decoder's submission ring: one more would wait on the GPU.
constexpr i32 HW_CATCH_UP_DECODES_PER_FRAME = 4;

} // namespace

struct HwVideoSource::Impl {
  nx::gfx::video::video_decoder decoder;
  std::unique_ptr<WebmVideoDemux> demux;
  nx::vector<u8> next_bytes;
  f64 next_pts = 0.0;
  f64 next_due = 0.0;
  f64 timeline_offset = 0.0;
  f64 loop_duration = 0.0;
  f64 last_local_pts = 0.0;
  bool have_next = false;
  f64 current_pts = -1.0;
  GpuFrame frame;
  bool valid = false;
  bool finished = false;
  /// Set by a seek until the decode reaches the target; meanwhile the last
  /// picture stays.
  bool catching_up = false;

  bool demux_next() {
    const u8 *data = nullptr;
    long len = 0;
    if (!demux->next(data, len, next_pts))
      return false;
    if (data == nullptr || len <= 0 || !std::isfinite(next_pts) ||
        next_pts < 0.0 ||
        timeline_offset > std::numeric_limits<f64>::max() - next_pts)
      return false;
    last_local_pts = next_pts;
    next_due = timeline_offset + next_pts;
    try {
      next_bytes.assign(data, data + len);
      return true;
    } catch (...) {
      return false;
    }
  }

  void pull_next(const bool looping) {
    if (demux_next()) {
      have_next = true;
      return;
    }
    if (looping) {
      const f64 frame_time = 1.0 / nx::max(demux->frame_rate(), 1.0);
      const f64 cycle = loop_duration > last_local_pts
                            ? loop_duration
                            : last_local_pts + frame_time;
      if (!std::isfinite(cycle) || cycle <= 0.0 ||
          timeline_offset > std::numeric_limits<f64>::max() - cycle) {
        have_next = false;
        return;
      }
      timeline_offset += cycle;
      demux->restart();
      if (demux_next()) {
        have_next = true;
        return;
      }
    }
    have_next = false;
  }
};

bool hw_decode_available(gfx::device &device) {
  return gfx::native(device, nx::gfx::video::video_decode_client()).valid();
}

HwVideoSource::HwVideoSource() : m(std::make_unique<Impl>()) {}
HwVideoSource::~HwVideoSource() = default;

bool HwVideoSource::open(gfx::device &device,
                         std::unique_ptr<WebmVideoDemux> demux) {
  if (demux == nullptr)
    return false;
  m->demux = std::move(demux);
  if (!m->decoder.init(device, nx::gfx::video::video_codec::VP9,
                       m->demux->width(), m->demux->height())) {
    nx::logw("video: hw decoder init failed for a {}x{} clip",
             m->demux->width(), m->demux->height());
    return false;
  }
  m->timeline_offset = 0.0;
  m->loop_duration = m->demux->duration();
  m->last_local_pts = 0.0;
  m->current_pts = -1.0;
  m->finished = false;
  m->pull_next(false);
  m->valid = m->have_next;
  return m->valid;
}

bool HwVideoSource::valid() const noexcept { return m->valid; }
u32 HwVideoSource::width() const noexcept {
  return m->demux != nullptr ? m->demux->width() : 0;
}
u32 HwVideoSource::height() const noexcept {
  return m->demux != nullptr ? m->demux->height() : 0;
}
f64 HwVideoSource::frame_rate() const noexcept {
  return m->demux != nullptr ? m->demux->frame_rate() : 0.0;
}
f64 HwVideoSource::duration() const noexcept { return m->loop_duration; }
f64 HwVideoSource::position() const noexcept { return m->current_pts; }
bool HwVideoSource::finished() const noexcept { return m->finished; }

bool HwVideoSource::seek(const f64 target_seconds, const bool looping) {
  if (!std::isfinite(target_seconds))
    return false;
  const f64 target = nx::max(target_seconds, 0.0);
  const f64 local = looping && m->loop_duration > 0.0
                        ? std::fmod(target, m->loop_duration)
                        : target;
  if (!m->valid || !m->demux->seek(local))
    return false;
  m->decoder.reset_stream();
  m->timeline_offset = looping ? target - local : 0.0;
  m->last_local_pts = 0.0;
  m->current_pts = -1.0;
  m->finished = false;
  m->have_next = false;
  m->catching_up = true;
  m->pull_next(false);
  return m->have_next;
}

GpuFrame HwVideoSource::frame_at(const f64 target_seconds, const bool looping) {
  if (!std::isfinite(target_seconds))
    return m->frame;
  if (target_seconds + 1e-6 < m->current_pts) {
    (void)seek(target_seconds, looping);
  }
  if (looping && !m->have_next) {
    m->finished = false;
    m->pull_next(true);
  }

  bool advanced = false;
  u32 shown_w = 0;
  u32 shown_h = 0;
  i32 steps = m->catching_up ? HW_CATCH_UP_DECODES_PER_FRAME
                             : MAX_VIDEO_DECODE_STEPS_PER_ADVANCE;
  while (steps-- > 0 && m->have_next && m->next_due <= target_seconds) {
    bool shown = false;
    u32 w = 0;
    u32 h = 0;
    if (m->decoder.decode_frame(m->next_bytes.data(),
                                nx::cast<u32>(m->next_bytes.size()), shown, w,
                                h)) {
      if (shown) {
        advanced = true;
        shown_w = w;
        shown_h = h;
        m->current_pts = m->next_due;
      }
    }
    m->pull_next(looping);
    if (!m->have_next && !looping)
      m->finished = true;
  }

  if (m->catching_up &&
      (!m->have_next || m->next_due > target_seconds))
    m->catching_up = false;
  if (advanced && !m->catching_up && m->decoder.show_last()) {
    m->frame.luma = m->decoder.luma_texture();
    m->frame.chroma = m->decoder.chroma_texture();
    m->frame.colour = m->demux->colour();
    const gfx::extent2d coded = m->decoder.coded_extent();
    m->frame.uv_scale = {
        coded.width != 0 ? nx::cast<f32>(shown_w) / coded.width : 1.f,
        coded.height != 0 ? nx::cast<f32>(shown_h) / coded.height : 1.f};
  }
  return m->frame;
}

#else

bool hw_decode_available(gfx::device &) { return false; }

struct HwVideoSource::Impl {};
HwVideoSource::HwVideoSource() = default;
HwVideoSource::~HwVideoSource() = default;
bool HwVideoSource::open(gfx::device &, std::unique_ptr<WebmVideoDemux>) {
  return false;
}
bool HwVideoSource::valid() const noexcept { return false; }
u32 HwVideoSource::width() const noexcept { return 0; }
u32 HwVideoSource::height() const noexcept { return 0; }
f64 HwVideoSource::frame_rate() const noexcept { return 0.0; }
f64 HwVideoSource::duration() const noexcept { return 0.0; }
bool HwVideoSource::seek(f64, bool) { return false; }
f64 HwVideoSource::position() const noexcept { return 0.0; }
bool HwVideoSource::finished() const noexcept { return true; }
GpuFrame HwVideoSource::frame_at(f64, bool) { return {}; }

#endif

} // namespace nxm::video
