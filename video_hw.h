#pragma once

#include "video/video_gpu.h"

#include "core/foundation/strings/utf8_string_view.h"

#include <memory>

namespace nxm::video {

class HwVideoSource final : public GpuVideoSource {
public:
  HwVideoSource();
  ~HwVideoSource() override;
  HwVideoSource(const HwVideoSource &) = delete;
  HwVideoSource &operator=(const HwVideoSource &) = delete;

  /// Makes the hardware decoder for @p demux, a clip's opened VP9 track.
  [[nodiscard]] bool open(nx::gfx::device &device,
                          std::unique_ptr<WebmVideoDemux> demux);
  [[nodiscard]] bool valid() const noexcept override;
  [[nodiscard]] u32 width() const noexcept override;
  [[nodiscard]] u32 height() const noexcept override;
  [[nodiscard]] f64 frame_rate() const noexcept override;
  [[nodiscard]] f64 duration() const noexcept override;
  [[nodiscard]] bool seek(f64 target_seconds, bool looping) override;

  [[nodiscard]] GpuFrame frame_at(f64 target_seconds, bool looping) override;

  [[nodiscard]] f64 position() const noexcept override;
  [[nodiscard]] bool finished() const noexcept override;

private:
  struct Impl;
  std::unique_ptr<Impl> m;
};

}
