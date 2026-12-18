#include "app/rendering/frame_capture_runtime.h"
#include "framework/nxtest.h"
#include "rendering/owned_device.h"

#include "engine/stub_platform.h"

#include "app/engine.h"
#if NX_WITH_EDITOR
#include "app/debug/editor_host.h"
#endif
#include "app/module_system/module.h"
#include "core/foundation/platform/filesystem.h"
#include "core/foundation/threading/thread.h"
#include "core/foundation/vfs/vfs.h"
#include "scene/scene.h"
#include "video/video_asset_preview.h"
#include "video/video_component.h"

#include <chrono>
#include <cmath>
#include <memory>
#include <optional>

std::unique_ptr<nxe::Module> nx_module_video();

namespace gfx = nx::gfx;

namespace {

using namespace nxe;
using nxm::video::VideoPlayer;

constexpr nx::string_view CLIP = "/test.webm";
constexpr nx::string_view DESCRIPTOR = "/test_clip.nxvid";

void quiet_configure(EngineConfig &config) {
  config.calibrate = false;
  config.action_map = {};
  config.physics_rules = {};
  config.audio = false;
  // The fixtures are mounted at /, so /data/engine.ini would land in them.
  config.settings_file = {};
  config.offscreen_render = true;
  config.swapchain_format = gfx::format::RGBA8_UNORM;
}

struct Harness {
  test::StubPlatform platform;
  std::unique_ptr<Engine> engine;
  nx::vfs::MountId fixture;
  bool ready = false;

  Harness() {
    engine = std::make_unique<Engine>(Game{.configure = quiet_configure});
    // Only this module, so another's startup cannot fail its tests.
    engine->add_module(nx_module_video());
    platform.set_assets_path(NX_TEST_RUNTIME_DIR);
    rt::AppConfig config;
    engine->configure(config);
    ready = engine->on_create(platform);
    if (ready)
      fixture = nx::vfs::mount(
          "/",
          nx::vfs::make_host_device(nx::fs::path_view(NX_VIDEO_FIXTURE_DIR)),
          100);
  }
  ~Harness() {
    if (fixture.valid())
      nx::vfs::unmount(fixture);
    if (engine && ready)
      engine->on_destroy();
  }

  Harness(const Harness &) = delete;
  Harness &operator=(const Harness &) = delete;

  void tick() {
    engine->on_tick(platform, 1.0 / 60.0);
    nx::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
};

/// @p window's next frame, once no pipeline has been compiling for a while:
/// a frame drawn before one compiles is missing its draws.
[[nodiscard]] std::optional<FrameCapture> capture(Harness &h,
                                                  const rt::WindowId window) {
  u32 quiet = 0;
  for (u32 tick = 0; tick < 5000 && quiet < 30u; ++tick) {
    h.tick();
    const GpuPipelineLoadStats loads =
        h.engine->graphics().pipeline_load_stats();
    quiet = loads.pending_pipelines == 0 && loads.pending_shader_sources == 0
                ? quiet + 1u
                : 0u;
  }
  const u64 token = h.engine->frame_captures().request(window);
  for (u32 frame = 0; frame < 600 && token != 0; ++frame) {
    h.tick();
    if (h.engine->frame_captures().status(token) == FrameCaptureStatus::Ready)
      return h.engine->frame_captures().take(token);
  }
  return std::nullopt;
}

/// Pixels of @p image that are not the clear colour.
[[nodiscard]] usize drawn(const FrameCapture &image) {
  usize count = 0;
  for (usize i = 0; i + 3 < image.pixels.size(); i += 4)
    count += image.pixels[i] > 40u || image.pixels[i + 1] > 40u ||
                     image.pixels[i + 2] > 40u
                 ? 1u
                 : 0u;
  return count;
}

#if NX_WITH_EDITOR
/// What @p window's preview shows once its asset is no longer loading.
[[nodiscard]] std::optional<AssetPreviews::Description>
settled(Harness &h, const rt::WindowId window) {
  std::optional<AssetPreviews::Description> seen;
  for (u32 frame = 0; frame < 3000; ++frame) {
    h.tick();
    seen = h.engine->editor().asset_previews().describe(window);
    if (!seen.has_value() ||
        seen->state.status != AssetPreviewState::Status::Loading)
      return seen;
  }
  return seen;
}

[[nodiscard]] f32 time_after(Harness &h, const rt::WindowId window,
                             const u32 frames) {
  for (u32 frame = 0; frame < frames; ++frame)
    h.tick();
  const std::optional<AssetPreviews::Description> seen =
      h.engine->editor().asset_previews().describe(window);
  REQUIRE(seen.has_value());
  return seen->state.time;
}
#endif

} // namespace

#if NX_WITH_EDITOR
TEST_CASE("video: an asset preview kind loads until the picture's size is "
          "known and sizes its player by it") {
  nxm::video::VideoStatus known;
  const AssetPreviewKind kind =
      nxm::video::asset_preview_kind(nxm::video::VideoStatusFn(
          [&known](const scene::Scene &, scene::Entity) { return known; }));
  REQUIRE(kind.suffixes.size() == 2u);
  CHECK(kind.suffixes[0] == ".nxvid");
  CHECK(kind.suffixes[1] == ".webm");

  scene::Scene scene;
  scene.registry().register_component<VideoPlayer>({.name = "VideoPlayer"});
  const scene::Entity e = kind.spawn(scene, CLIP);
  VideoPlayer &player = scene.registry().get<VideoPlayer>(e);
  CHECK(player.clip == CLIP);
  CHECK(player.world_space);
  CHECK(!player.fullscreen);
  CHECK(player.rect.z - player.rect.x == 0.f);

  AssetPreviewState state;
  kind.describe(scene, e, state);
  CHECK(state.status == AssetPreviewState::Status::Loading);
  CHECK(state.controls == AssetPreviewControls{});

  known.error = "no clip";
  state = {};
  kind.describe(scene, e, state);
  CHECK(state.status == AssetPreviewState::Status::Failed);
  CHECK(state.error == "no clip");

  // A reload that fails keeps the picture that shows, and says why.
  known.width = 320;
  known.height = 240;
  known.duration = 2.0;
  player.position = 2.5;
  state = {};
  kind.describe(scene, e, state);
  CHECK(state.status == AssetPreviewState::Status::Shown);
  CHECK(state.error == "no clip");
  CHECK(state.controls.has(AssetPreviewControl::Loop));
  CHECK(state.controls.has(AssetPreviewControl::Pause));
  CHECK(state.controls.has(AssetPreviewControl::Seek));
  CHECK(!state.controls.has(AssetPreviewControl::Speed));
  CHECK(state.hi.y - state.lo.y == nxtest::Approx(nxm::video::PREVIEW_HEIGHT));
  CHECK((state.hi.x - state.lo.x) / (state.hi.y - state.lo.y) ==
        nxtest::Approx(320.0 / 240.0));
  CHECK(player.rect.x == state.lo.x);
  CHECK(player.rect.w == state.hi.y);
  REQUIRE(state.duration.has_value());
  CHECK(*state.duration == nxtest::Approx(2.f));
  CHECK(state.time == nxtest::Approx(0.5f));
  player.looping = false;
  kind.describe(scene, e, state);
  CHECK(state.time == nxtest::Approx(2.f));

  AssetPreviewChoice choice;
  choice.loop = false;
  choice.paused = true;
  choice.seek = 1.25f;
  player.looping = true;
  kind.apply(scene, e, choice);
  CHECK(!player.looping);
  CHECK(player.paused);
  CHECK(player.seek_to == nxtest::Approx(1.25));

  player.seek_to = -1.0;
  choice.paused = false;
  choice.seek.reset();
  kind.apply(scene, e, choice);
  CHECK(!player.paused);
  CHECK(player.seek_to < 0.0);
}

TEST_CASE("video: an asset preview of a clip plays, pauses and seeks") {
  Harness h;
  if (!h.ready)
    SKIP_NO_DEVICE();
  REQUIRE(h.fixture.valid());
  AssetPreviews &previews = h.engine->editor().asset_previews();
  REQUIRE(previews.claim(CLIP) != nullptr);
  REQUIRE(previews.claim(DESCRIPTOR) != nullptr);

  for (const nx::string_view path : {CLIP, DESCRIPTOR}) {
    const rt::WindowId window =
        previews.open({.path = nx::string(path), .size = {64.f, 64.f}});
    REQUIRE(window.valid());
    std::optional<AssetPreviews::Description> seen = settled(h, window);
    REQUIRE(seen.has_value());
    REQUIRE(seen->state.status == AssetPreviewState::Status::Shown);
    CHECK(seen->state.error.empty());
    CHECK(seen->state.controls.has(AssetPreviewControl::Seek));
    CHECK(!seen->state.controls.has(AssetPreviewControl::Speed));
    CHECK((seen->state.hi.x - seen->state.lo.x) /
              (seen->state.hi.y - seen->state.lo.y) ==
          nxtest::Approx(320.0 / 240.0));
    REQUIRE(seen->state.duration.has_value());
    const f32 duration = *seen->state.duration;
    CHECK(duration > 0.1f);
    CHECK(previews.view_height(window) >= nxm::video::PREVIEW_HEIGHT);

    AssetPreviewChoice choice;
    choice.loop = false;
    choice.paused = true;
    choice.seek = duration * 0.5f;
    REQUIRE(previews.set(window, path, choice));
    const f32 paused_at = time_after(h, window, 2);
    CHECK(paused_at == nxtest::Approx(duration * 0.5f).epsilon(0.02));
    CHECK(time_after(h, window, 30) == nxtest::Approx(paused_at));
    seen = previews.describe(window);
    REQUIRE(seen.has_value());
    CHECK(seen->paused);
    CHECK(!seen->loop);

    // Playing again goes on from where it paused, as nothing seeks.
    choice.paused = false;
    choice.seek.reset();
    REQUIRE(previews.set(window, path, choice));
    CHECK(time_after(h, window, 10) > paused_at);

    // Without a loop it stops at its end.
    CHECK(time_after(h, window, nx::cast<u32>(duration * 60.f) + 30u) ==
          nxtest::Approx(duration));
    choice.seek = 0.f;
    REQUIRE(previews.set(window, path, choice));
    CHECK(time_after(h, window, 1) < duration * 0.25f);

    REQUIRE(previews.close(window));
    h.tick();
  }
}

TEST_CASE("video: an asset preview that does not open fails and says why") {
  Harness h;
  if (!h.ready)
    SKIP_NO_DEVICE();
  REQUIRE(h.fixture.valid());
  AssetPreviews &previews = h.engine->editor().asset_previews();
  for (const nx::string_view path :
       {nx::string_view("/missing.nxvid"), nx::string_view("/missing.webm")}) {
    const rt::WindowId window =
        previews.open({.path = nx::string(path), .size = {64.f, 64.f}});
    REQUIRE(window.valid());
    const std::optional<AssetPreviews::Description> seen = settled(h, window);
    REQUIRE(seen.has_value());
    CHECK(seen->state.status == AssetPreviewState::Status::Failed);
    CHECK(seen->state.error.find(path) != nx::string::npos);
    REQUIRE(previews.close(window));
    h.tick();
  }
}

TEST_CASE("video: an asset preview draws its clip's picture") {
  Harness h;
  if (!h.ready)
    SKIP_NO_DEVICE();
  REQUIRE(h.fixture.valid());
  AssetPreviews &previews = h.engine->editor().asset_previews();
  const rt::WindowId window =
      previews.open({.path = nx::string(CLIP), .size = {64.f, 64.f}});
  REQUIRE(window.valid());
  const std::optional<AssetPreviews::Description> seen = settled(h, window);
  REQUIRE(seen.has_value());
  REQUIRE(seen->state.status == AssetPreviewState::Status::Shown);
  usize seen_pixels = 0;
  for (u32 attempt = 0; attempt < 20 && seen_pixels < 400u; ++attempt) {
    const std::optional<FrameCapture> image = capture(h, window);
    REQUIRE(image.has_value());
    seen_pixels = drawn(*image);
  }
  CHECK(seen_pixels >= 400u);
  REQUIRE(previews.close(window));
  h.tick();
}
#endif

TEST_CASE("video: a window layer bound to a scene other than the game's "
          "presents its players") {
  Harness h;
  if (!h.ready)
    SKIP_NO_DEVICE();
  REQUIRE(h.fixture.valid());
  const scene::SceneId id = h.engine->scenes().create_preview();
  scene::Scene &other = *h.engine->scenes().find(id);
  const scene::Entity e = other.create_node("clip");
  VideoPlayer &player = other.registry().emplace<VideoPlayer>(e);
  player.clip = nx::string(CLIP);
  player.fullscreen = false;
  player.world_space = true;
  player.rect = {-1.f, -1.f, 1.f, 1.f};

  const rt::WindowId window =
      h.engine->windows().open({.title = "clip", .width = 64, .height = 64});
  REQUIRE(window.valid());
  REQUIRE(h.engine->windows().set_frame(window, WindowFrame::Preview));
  REQUIRE(h.engine->bind_layer_view(window, PREVIEW_LAYER, id,
                                    {.eye = {0.f, 0.f}, .ortho_height = 2.f}));
  usize seen = 0;
  for (u32 attempt = 0; attempt < 20 && seen < 1000u; ++attempt) {
    const std::optional<FrameCapture> image = capture(h, window);
    REQUIRE(image.has_value());
    seen = drawn(*image);
  }
  // The picture fills the window, and the clip plays on without the game.
  CHECK(seen >= 1000u);
  CHECK(other.registry().get<VideoPlayer>(e).position > 0.0);
  h.engine->windows().close(window);
  h.tick();
}

TEST_CASE("video: a player whose clip changes opens the new one") {
  Harness h;
  if (!h.ready)
    SKIP_NO_DEVICE();
  REQUIRE(h.fixture.valid());
  const scene::SceneId id = h.engine->scenes().create_preview();
  scene::Scene &other = *h.engine->scenes().find(id);
  const scene::Entity e = other.create_node("clip");
  VideoPlayer &player = other.registry().emplace<VideoPlayer>(e);
  player.clip = "/missing.nxvid";
  player.fullscreen = false;
  player.world_space = true;
  player.rect = {-1.f, -1.f, 1.f, 1.f};

  const rt::WindowId window =
      h.engine->windows().open({.title = "clip", .width = 64, .height = 64});
  REQUIRE(window.valid());
  REQUIRE(h.engine->windows().set_frame(window, WindowFrame::Preview));
  REQUIRE(h.engine->bind_layer_view(window, PREVIEW_LAYER, id,
                                    {.eye = {0.f, 0.f}, .ortho_height = 2.f}));
  std::optional<FrameCapture> image = capture(h, window);
  REQUIRE(image.has_value());
  CHECK(drawn(*image) < 1000u);

  other.registry().get<VideoPlayer>(e).clip = nx::string(DESCRIPTOR);
  usize seen = 0;
  for (u32 attempt = 0; attempt < 20 && seen < 1000u; ++attempt) {
    image = capture(h, window);
    REQUIRE(image.has_value());
    seen = drawn(*image);
  }
  CHECK(seen >= 1000u);
  h.engine->windows().close(window);
  h.tick();
}
