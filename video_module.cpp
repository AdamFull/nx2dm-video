
#include "core/foundation/math/names.h"
#include "video/video_asset_preview.h"
#include "video/video_audio.h"
#include "video/video_clip.h"
#include "video/video_component.h"
#include "video/video_gpu.h"
#include "video/video_pass.h"
#include "video/video_place.h"
#include "video/video_scripting.h"
#if defined(NX_RHI_VULKAN)
#include "nx/gfx/video/client.h"
#endif

#include "app/engine.h"
#include "app/module_system/module.h"
#include "app/rendering/gpu_pipelines.h"
#include "app/rendering/render_context.h"
#include "audio/mixer.h"
#include "audio/stream.h"
#include "rendering/render2d/frame_packet.h"
#include "scene/components.h"
#include "scene/sampler.h"
#include "scene/scene_json.h"

#include "core/foundation/containers/blob.h"
#include "core/foundation/containers/small_vector.h"
#include "core/foundation/core/foundation.h"
#include "core/foundation/core/hash.h"
#include "core/foundation/diagnostics/log.h"
#include "core/foundation/strings/format.h"
#include "core/foundation/threading/thread_pool.h"
#include "core/foundation/vfs/async_io.h"
#include "core/foundation/vfs/vfs.h"

#include <atomic>
#include <span>
#include <utility>

namespace gfx = nx::gfx;

namespace nxm::video {
namespace {

constexpr nx::string_view COMPONENT = "VideoPlayer";
constexpr nx::string_view PRESENT_SYSTEM = "video.present";
constexpr nx::string_view DRAW_PASS = "video.draw";
constexpr nx::string_view MODULE_SLOT = "video";
constexpr nx::string_view WORLD_SLOT = "world";
constexpr nx::string_view SHADER = "video/video";

struct ResolvedClip {
  nx::string source;
  bool loop = true;
  bool valid = false;
};

[[nodiscard]] ResolvedClip resolve_clip(const nx::string_view player_clip,
                                        const bool looping) {
  if (player_clip.ends_with(".nxvid")) {
    VideoClip clip;
    if (load_video_clip(player_clip, clip))
      return {clip.source, clip.loop, true};
    return {{}, looping, false};
  }
  return {nx::string(player_clip), looping, !player_clip.empty()};
}

[[nodiscard]] u64 file_stamp(const nx::string_view path) noexcept {
  return nx::vfs::file_generation(path);
}

[[nodiscard]] nx::string selected_video_file(const nx::string_view path) {
  if (path.ends_with(".nxb"))
    return nx::string(path);
  nx::string cooked = cooked_video_path(path);
  if (nx::vfs::stat(cooked.view()).exists)
    return cooked;
  return nx::string(path);
}

[[nodiscard]] u64 dependency_stamp(const nx::string_view player_clip,
                                   const nx::string_view source) noexcept {
  nx::fnv1a64 stamp;
  if (player_clip.ends_with(".nxvid")) {
    const nx::string selected = selected_video_file(player_clip);
    stamp.combine(file_stamp(selected.view()));
  }
  const nx::string selected_source = selected_video_file(source);
  return stamp.combine(file_stamp(selected_source.view())).value();
}

/// A player's clip as its descriptor names it, and the stamp of the files it
/// came from: read off the frame, since both touch storage.
struct Resolution {
  ResolvedClip clip;
  u64 stamp = 0;
};

[[nodiscard]] Resolution resolve(const nx::string_view player_clip,
                                 const bool looping,
                                 const nx::string_view kept_source) {
  Resolution out{resolve_clip(player_clip, looping)};
  out.stamp = dependency_stamp(
      player_clip, out.clip.valid ? out.clip.source.view() : kept_source);
  return out;
}

enum class Resolve : u8 { None, Open, Reload };

/// What the render job learns of a decoder's clip, for the frame to read.
struct ClipState {
  std::atomic<bool> finished{false};
  std::atomic<u32> width{0};
  std::atomic<u32> height{0};
  std::atomic<f64> duration{0.0};
  /// The generation drawing, and the newest that did not open; 0 for none.
  std::atomic<u64> shown{0};
  std::atomic<u64> failed{0};
};

struct VideoItem {
  /// The player's scene (Scene::runtime_id) and node.
  u32 scene = 0;
  nxe::scene::Entity owner{};
  float4 rect{-1.f, -1.f, 1.f, 1.f};
  bool world_space = false;
  float2 eye{0.f, 0.f};
  f32 half_h = 1.f;
  f64 pts = 0.0;
  bool looping = false;
  nx::string clip;
  u64 generation = 0;
  /// Counts the player's seeks, so the source seeks once for each.
  u64 seeks = 0;
  nx::shared_ptr<ClipState> state;
};

struct VideoChannel {
  nx::vector<VideoItem> items;
  void clear() { items.clear(); }
};

struct Active {
  nxe::scene::Entity entity{};
  VideoPlayer *player = nullptr;
};

/// The video decode lives render-side now (see Source), so this never touches
/// the device - it advances the clock the render thread paces the picture
/// against, and reads end-of-stream back through the atomic the render thread
/// writes.
/// A clip's audio track, opened and primed, with the file it reads.
struct OpenedAudio {
  nx::shared_ptr<const WebmFile> file;
  nx::unique_ptr<nxe::audio::AudioStream> stream;
};

struct Decoder {
  u32 scene = 0;
  nxe::scene::Entity owner{};
  nx::unique_ptr<nxe::audio::AudioStream> audio;
  /// The audio track being opened and primed off the frame; the clock holds
  /// until it plays, so picture and sound start together.
  nx::future<OpenedAudio> audio_opening;
  /// The parsed file the audio track last opened from, reopened from by a seek
  /// or loop change; dropped when the source changes.
  nx::shared_ptr<const WebmFile> audio_file;
  /// The player's clip being resolved, and whether it opens or reloads it.
  nx::future<Resolution> resolving;
  Resolve resolving_for = Resolve::None;
  /// A resolve not yet accepted by the I/O service.
  Resolve due = Resolve::None;
  /// A resolved clip has been opened; nothing draws or plays before it.
  bool opened = false;
  nxe::audio::VoiceHandle voice;
  u64 last_dsp = 0;
  bool audio_started = false;
  /// The I/O service had no room for the audio open: asked again next tick.
  bool audio_refused = false;
  bool paused = false;
  bool initialized = false;
  f64 clock = 0.0;
  nx::string source;
  nx::string player_clip;
  /// Why the player's descriptor did not load; empty when it did.
  nx::string error;
  bool player_looping = true;
  bool loop = true;
  u64 source_stamp = 0;
  u64 checked_epoch = 0;
  u64 generation = 1;
  u64 seeks = 0;
  nx::shared_ptr<ClipState> state = nx::make_shared<ClipState>();
};

struct DyingStream {
  nx::unique_ptr<nxe::audio::AudioStream> stream;
  nxe::audio::VoiceHandle voice;
};

struct Source {
  u32 scene = 0;
  nxe::scene::Entity owner{};
  /// What draws: the newest generation that opened, kept while a newer one
  /// opens and when it does not.
  GpuSourcePtr source;
  /// The clip being read and demuxed off the render job.
  nx::future<OpenedVideo> opening;
  nx::string clip;
  /// The generation drawing, and the newest asked for.
  u64 generation = 0;
  u64 wanted = 0;
  u64 seeks = 0;
  /// The last frame that drew it.
  u64 drawn = 0;
};

class VideoModule final : public nxe::Module {
public:
  [[nodiscard]] nxe::ModuleDescriptor descriptor() const noexcept override {
    nxe::ModuleDescriptor out{};
    out.id = "video";
    out.version = {1, 0, 0};
    return out;
  }

#if defined(NX_RHI_VULKAN)
  [[nodiscard]] gfx::native_device_client *native_device_client() override {
    return &nx::gfx::video::video_decode_client();
  }
#endif

  bool on_register(nxe::ModuleContext &ctx) override {
    register_in(ctx.scene());
    return true;
  }

  void on_scene_created(nxe::ModuleContext &,
                        nxe::scene::Scene &scene) override {
    register_in(scene);
  }

  void on_expose_scripts(nxe::script::Host &host,
                         nxe::ModuleContext &ctx) override {
    expose_video_services(host, ctx);
  }

  bool on_attach(nxe::ModuleContext &ctx) override {
    if (m_attached)
      return true;

    m_audio_enabled = ctx.config().audio;
    m_can_draw = true;
    m_sampler = ctx.samplers().index(nxe::scene::sampler_bilinear());

    if (!ctx.schedule().try_define(
            PRESENT_SYSTEM,
            nxe::sys::SystemFn([this, &ctx](const nxe::sys::Context &c) {
              present(ctx, c.simulating ? nx::cast<f64>(c.dt) : 0.0);
            }))) {
      nx::logw("video: system '{}' is already owned by another module",
               PRESENT_SYSTEM);
      m_can_draw = false;
      return false;
    }
    ctx.schedule().add(nxe::sys::Stage::Present, PRESENT_SYSTEM);
    // The mixer is not a component: a declared system driving it names the
    // same resource, so two never run side by side.
    ctx.schedule()
        .declare<VideoPlayer, const nxe::scene::Camera2D,
                 const nxe::scene::WorldTransform2D>(PRESENT_SYSTEM);
    ctx.schedule().declare_exclusive(PRESENT_SYSTEM, "audio.mixer");
    // Other scenes, an editor's previews among them, play here as the
    // primary one does in its present system.
    ctx.add_scene_update(nxe::SceneUpdateFn(
        [this, &ctx](nxe::scene::Scene &scene, const f32 dt) {
          advance(ctx, scene, nx::cast<f64>(dt));
        }));
    ctx.add_layer_extract(nxe::LayerExtractFn(
        [this](nxe::scene::Scene &scene, nxe::r2d::FramePacket &layer) {
          emit_layer(scene, layer);
        }));

    const void *const pass_owner = ctx.passes().owner_of(DRAW_PASS);
    if (pass_owner != nullptr && pass_owner != this) {
      nx::logw("video: pass '{}' is already owned by another module",
               DRAW_PASS);
      m_can_draw = false;
      return false;
    }

    // A clip decodes and uploads only when its time moves on, so a second
    // node drawing it in the same frame draws the same picture.
    ctx.passes().define(DRAW_PASS,
                        nxe::PassFn([this, &ctx](nxe::rg::RenderGraph &graph,
                                                 nxe::RenderContext &context) {
                          record(ctx, graph, context);
                        }),
                        nxe::PassTraits{.scope = nxe::PassScope::Node,
                                        .needs = nxe::PassNeed::View});

    static constexpr nx::string_view MINE[] = {DRAW_PASS};
    const nx::string_view slot =
        ctx.has_pass_slot(MODULE_SLOT) ? MODULE_SLOT : WORLD_SLOT;
    if (!ctx.fill_pass_slot(slot, MINE, name()))
      nx::logw("video: nothing to fill; the frame has no '{}' slot", slot);
    ctx.add_preview_passes(MINE);
#if NX_WITH_EDITOR
    ctx.add_asset_preview(asset_preview_kind(VideoStatusFn(
        [this](const nxe::scene::Scene &scene, const nxe::scene::Entity e) {
          return status(scene, e);
        })));
#endif

    m_attached = true;
    nx::logi("video: attached");
    return true;
  }

  void on_detach(nxe::ModuleContext &ctx) override {
    if (!m_attached)
      return;
    if (ctx.mixer().valid()) {
      for (nx::unique_ptr<Decoder> &d : m_decoders)
        if (d->audio_started)
          ctx.mixer().stop(d->voice);
      for (nx::unique_ptr<Decoder> &d : m_dying)
        ctx.mixer().stop(d->voice);
      for (DyingStream &d : m_dying_streams)
        ctx.mixer().stop(d.voice);
    }
    for (usize i = m_decoders.size(); i-- > 0;)
      if (!m_decoders[i]->audio_started) {
        if (i != m_decoders.size() - 1)
          m_decoders[i] = std::move(m_decoders.back());
        m_decoders.pop_back();
      }
    m_sources.clear();
    m_pipelines.release([&ctx](const nxe::PipelineLoadRequest request) {
      (void)ctx.release_pipeline_load(request);
    });
    m_sampler = 0;
    m_can_draw = false;
    m_attached = false;
  }

  void on_suspend(nxe::ModuleContext &) override {
    if (!m_attached)
      return;
    m_sources.clear();
  }

  void on_hot_reload(nxe::ModuleContext &ctx) override {
    ++m_reload_epoch;
    if (!ctx.shader_reloaded(SHADER))
      return;
    m_pipelines.release([&ctx](const nxe::PipelineLoadRequest request) {
      (void)ctx.release_pipeline_load(request);
    });
  }

private:
  /// The primary scene's players, drawn through its active camera; every
  /// scene's that has gone stop.
  void present(nxe::ModuleContext &ctx, const f64 dt) {
    nxe::r2d::FramePacket *const packet = ctx.frame_packet();
    if (packet == nullptr)
      return;
    advance(ctx, ctx.scene(), dt);
    reap_decoders(ctx);
    sweep_dying(ctx);
    sweep_dying_streams(ctx);

    VideoChannel &channel = packet->channel<VideoChannel>();
    channel.clear();
    float2 cam_eye{0.f, 0.f};
    f32 cam_half_h = 1.f;
    if (const nxe::scene::Entity cam = ctx.scene().active_camera();
        cam.valid()) {
      auto &reg = ctx.scene().registry();
      if (const auto *const c = reg.try_get<nxe::scene::Camera2D>(cam)) {
        const f32 zoom = c->zoom > 0.f ? c->zoom : 1.f;
        cam_half_h = c->ortho_height * 0.5f / zoom;
      }
      if (const auto *const w = reg.try_get<nxe::scene::WorldTransform2D>(cam))
        cam_eye = float2(w->world.columns[2][0], w->world.columns[2][1]);
    }
    emit(ctx.scene(), channel, [&](VideoItem &item, const VideoPlayer &player) {
      item.world_space = player.world_space;
      if (player.world_space) {
        item.rect = player.rect;
        item.eye = cam_eye;
        item.half_h = cam_half_h;
      } else {
        item.rect =
            player.fullscreen ? float4{-1.f, -1.f, 1.f, 1.f} : player.rect;
      }
      return true;
    });
  }

  /// @p scene's players in @p layer, a layer bound to it, through the
  /// layer's camera.
  void emit_layer(nxe::scene::Scene &scene, nxe::r2d::FramePacket &layer) {
    VideoChannel &channel = layer.channel<VideoChannel>();
    channel.clear();
    const GpuCamera2D *const camera = layer.active_camera < layer.cameras.size()
                                          ? &layer.cameras[layer.active_camera]
                                          : nullptr;
    emit(scene, channel, [camera](VideoItem &item, const VideoPlayer &player) {
      if (player.world_space) {
        if (camera == nullptr)
          return false;
        item.rect = view_box_to_ndc(player.rect, camera->view_proj);
      } else {
        item.rect =
            player.fullscreen ? float4{-1.f, -1.f, 1.f, 1.f} : player.rect;
      }
      return true;
    });
  }

  /// An item for each of @p scene's playing players, @p place saying where
  /// it draws or that it does not.
  template <typename Place>
  void emit(nxe::scene::Scene &scene, VideoChannel &channel, Place &&place) {
    const u32 id = scene.runtime_id();
    scene.registry().view<VideoPlayer>().each(
        [&](const nxe::scene::Entity entity, const VideoPlayer &player) {
          if (!player.autoplay)
            return;
          const Decoder *const decoder = find_decoder(id, entity);
          if (decoder == nullptr || !decoder->opened ||
              (decoder->source.empty() && !decoder->error.empty()))
            return;
          VideoItem item;
          item.scene = id;
          item.owner = entity;
          if (!place(item, player))
            return;
          item.pts = decoder->clock;
          item.clip = decoder->source;
          item.generation = decoder->generation;
          item.seeks = decoder->seeks;
          item.looping = decoder->loop;
          item.state = decoder->state;
          channel.items.push_back(std::move(item));
        });
  }

  /// Brings @p scene's players forward by @p dt: their clips open, reload,
  /// seek, pause and play their sound.
  void advance(nxe::ModuleContext &ctx, nxe::scene::Scene &scene,
               const f64 dt) {
    const u32 id = scene.runtime_id();
    nx::small_vector<Active, 8> active;
    scene.registry().view<VideoPlayer>().each(
        [&](const nxe::scene::Entity entity, VideoPlayer &player) {
          if (!player.autoplay) {
            player.finished = false;
            return;
          }
          active.push_back({entity, &player});
        });

    for (const Active &a : active) {
      VideoPlayer &player = *a.player;
      Decoder &decoder = decoder_for(id, a.entity);
      if (!decoder.initialized || player.clip != decoder.player_clip) {
        decoder.initialized = true;
        decoder.player_clip = player.clip;
        decoder.checked_epoch = m_reload_epoch;
        decoder.due = Resolve::Open;
      } else if (decoder.checked_epoch != m_reload_epoch) {
        decoder.checked_epoch = m_reload_epoch;
        if (decoder.due == Resolve::None)
          decoder.due = Resolve::Reload;
      }
      if (decoder.due == Resolve::Open ||
          (decoder.due == Resolve::Reload && !decoder.resolving.valid()))
        start_resolve(ctx, decoder, player);
      if (decoder.resolving.valid() && decoder.resolving.ready()) {
        const Resolve why = decoder.resolving_for;
        Resolution resolution =
            decoder.resolving.failed() ? Resolution{} : decoder.resolving.get();
        decoder.resolving = {};
        if (why == Resolve::Open)
          open_clip(ctx, decoder, player, resolution);
        else
          reload_clip(ctx, decoder, player, resolution);
      }
      if (!decoder.opened) {
        player.position = 0.0;
        player.finished = false;
        continue;
      }

      if (player.looping != decoder.player_looping) {
        decoder.player_looping = player.looping;
        decoder.loop = player.looping;
        decoder.state->finished.store(false, std::memory_order_relaxed);
        if (has_audio(decoder))
          reseat_audio(ctx, decoder, decoder.clock);
      }

      if (player.seek_to >= 0.0) {
        decoder.clock = player.seek_to;
        ++decoder.seeks;
        decoder.state->finished.store(false, std::memory_order_relaxed);
        if (has_audio(decoder))
          reseat_audio(ctx, decoder, player.seek_to);
        player.seek_to = -1.0;
      }

      if (decoder.audio_refused && m_audio_enabled)
        start_audio(ctx, decoder, decoder.clock);
      take_audio(ctx, decoder);
      if (player.paused) {
        if (decoder.audio_started && !decoder.paused) {
          if (ctx.mixer().valid())
            ctx.mixer().set_paused(decoder.voice, true);
          decoder.paused = true;
        }
      } else {
        if (decoder.audio_started && decoder.paused) {
          if (ctx.mixer().valid())
            ctx.mixer().set_paused(decoder.voice, false);
          decoder.paused = false;
          decoder.last_dsp = ctx.mixer().dsp_frame();
        }
        decoder.clock += advance_clock(ctx, decoder, dt);
      }

      player.position = decoder.clock;
      // End-of-stream comes back through the atomic the render thread wrote
      // last tick - the one clean render->simulation signal the packet model
      // lacks.
      player.finished = decoder.state->finished.load(std::memory_order_relaxed);
    }
  }

  [[nodiscard]] static nx::string
  descriptor_error(const nx::string_view player_clip,
                   const ResolvedClip &clip) {
    if (clip.valid || !player_clip.ends_with(".nxvid"))
      return {};
    return nx::format("the video descriptor '{}' did not load", player_clip);
  }

  void start_resolve(nxe::ModuleContext &ctx, Decoder &decoder,
                     const VideoPlayer &player) {
    const Resolve why = decoder.due;
    auto job = [clip = player.clip, looping = player.looping,
                kept = why == Resolve::Reload ? decoder.source : nx::string{}] {
      return resolve(clip.view(), looping, kept.view());
    };
    nx::vfs::AsyncIoService *const io = ctx.async_io();
    decoder.resolving =
        io != nullptr
            ? io->async({.priority = nx::task_priority::Normal},
                        [job](nx::vfs::AsyncIoContext &) { return job(); })
            : ctx.threads().async(nx::task_priority::Normal, job);
    if (!decoder.resolving.valid())
      return;
    decoder.resolving_for = why;
    decoder.due = Resolve::None;
  }

  void open_clip(nxe::ModuleContext &ctx, Decoder &decoder, VideoPlayer &player,
                 const Resolution &resolution) {
    if (decoder.opened) {
      decoder.audio_opening = {};
      if (decoder.audio_started) {
        if (ctx.mixer().valid())
          ctx.mixer().stop(decoder.voice);
        m_dying_streams.push_back({std::move(decoder.audio), decoder.voice});
        decoder.voice = {};
        decoder.audio_started = false;
      }
      ++decoder.generation;
      decoder.clock = 0.0;
      decoder.state->finished.store(false, std::memory_order_relaxed);
    }
    decoder.opened = true;
    decoder.error =
        descriptor_error(decoder.player_clip.view(), resolution.clip);
    decoder.source = resolution.clip.source;
    decoder.audio_file = {};
    decoder.loop = resolution.clip.loop;
    player.looping = resolution.clip.loop;
    decoder.player_looping = player.looping;
    decoder.source_stamp = resolution.stamp;
    if (m_audio_enabled)
      start_audio(ctx, decoder);
  }

  void reload_clip(nxe::ModuleContext &ctx, Decoder &decoder,
                   VideoPlayer &player, const Resolution &resolution) {
    if (resolution.stamp == decoder.source_stamp)
      return;
    decoder.source_stamp = resolution.stamp;
    if (!resolution.clip.valid) {
      // The decoder keeps playing; the next save changes the stamp and retries.
      decoder.error =
          descriptor_error(decoder.player_clip.view(), resolution.clip);
      return;
    }
    decoder.error.clear();
    decoder.source = resolution.clip.source;
    decoder.audio_file = {};
    decoder.loop = resolution.clip.loop;
    player.looping = resolution.clip.loop;
    decoder.player_looping = resolution.clip.loop;
    decoder.state->finished.store(false, std::memory_order_relaxed);
    ++decoder.generation;
    if (has_audio(decoder))
      reseat_audio(ctx, decoder, decoder.clock);
    else if (m_audio_enabled)
      start_audio(ctx, decoder, decoder.clock);
    nx::logd("video: reloaded '{}' at {:.3f}s", player.clip, decoder.clock);
  }

#if NX_WITH_EDITOR
  /// What the render job has made of @p e's clip in @p scene.
  [[nodiscard]] VideoStatus status(const nxe::scene::Scene &scene,
                                   const nxe::scene::Entity e) const {
    VideoStatus out;
    const Decoder *const decoder = find_decoder(scene.runtime_id(), e);
    if (decoder == nullptr)
      return out;
    const ClipState &state = *decoder->state;
    if (!decoder->error.empty())
      out.error = decoder->error;
    else if (state.failed.load(std::memory_order_relaxed) ==
             decoder->generation)
      out.error = nx::format("'{}' did not open as a video", decoder->source);
    if (state.shown.load(std::memory_order_relaxed) != 0) {
      out.width = state.width.load(std::memory_order_relaxed);
      out.height = state.height.load(std::memory_order_relaxed);
      out.duration = state.duration.load(std::memory_order_relaxed);
    }
    return out;
  }
#endif

  [[nodiscard]] f64 advance_clock(nxe::ModuleContext &ctx, Decoder &decoder,
                                  const f64 dt) {
    if (decoder.audio_opening.valid())
      return 0.0;
    if (!decoder.audio_started || !ctx.mixer().valid())
      return dt;
    decoder.audio->pump();
    const u32 rate = ctx.mixer().config().sample_rate;
    const u64 now = ctx.mixer().dsp_frame();
    const u64 prev = decoder.last_dsp;
    decoder.last_dsp = now;
    return rate != 0 ? nx::cast<f64>(now - prev) / rate : dt;
  }

  void record(nxe::ModuleContext &ctx, nxe::rg::RenderGraph &graph,
              nxe::RenderContext &context) {
    if (context.packet == nullptr)
      return;
    // Each window, and each layer in one, records its own packet: a source
    // goes once a whole frame has passed without drawing it.
    const u64 frame = context.packet->frame_index;
    reap_sources(frame);
    const VideoChannel *const channel =
        context.packet->find_channel<VideoChannel>();
    if (channel == nullptr || channel->items.empty())
      return;

    gfx::device &device = ctx.device();

    const f32 aspect = context.extent.height != 0
                           ? nx::cast<f32>(context.extent.width) /
                                 nx::cast<f32>(context.extent.height)
                           : 1.f;

    nx::vector<VideoDraw> draws;
    draws.reserve(channel->items.size());
    for (const VideoItem &item : channel->items) {
      const float4 rect =
          item.world_space
              ? world_box_to_ndc(item.rect, item.eye, item.half_h, aspect)
              : item.rect;

      Source &clip = source_for(item.scene, item.owner, frame);
      if (clip.clip != item.clip) {
        clip.source.reset();
        clip.opening = {};
        clip.clip = item.clip;
        clip.generation = 0;
        clip.wanted = 0;
      }
      if (clip.wanted != item.generation) {
        clip.wanted = item.generation;
        clip.opening = {};
        start_open(ctx, clip, hw_decode_available(device));
      }
      if (clip.opening.valid() && clip.opening.ready())
        take_opened(ctx, device, clip, item);
      if (clip.source == nullptr)
        continue;
      if (clip.seeks != item.seeks) {
        clip.seeks = item.seeks;
        (void)clip.source->seek(item.pts, item.looping);
      }

      const GpuFrame picture = clip.source->frame_at(item.pts, item.looping);
      if (item.state != nullptr)
        item.state->finished.store(clip.source->finished(),
                                   std::memory_order_relaxed);
      if (!picture.valid())
        continue;

      VideoDraw draw;
      draw.rect = rect;
      draw.uv_scale = picture.uv_scale;
      draw.luma = picture.luma;
      draw.chroma = picture.chroma;
      draw.sampler_index = m_sampler;
      draw.colour = picture.colour;
      draws.push_back(draw);
    }

    if (context.light_only())
      return;
    const nxe::rg::TextureId target = context.target(nxe::TARGET_SCENE_COLOR);
    const nxe::PipelineLoadRequest request = m_pipelines.request(
        graph.format(target), 1u, [&ctx](const gfx::format color, u32) {
          gfx::graphics_pipeline_desc desc;
          desc.name = "video";
          desc.vertex.entry_point = "vs_main";
          desc.fragment.entry_point = "fs_main";
          desc.color_formats[0] = color;
          desc.color_count = 1;
          return ctx.load_graphics_pipeline_async(SHADER, desc);
        });
    m_renderer.draw(device, graph, target, ctx.loaded_pipeline(request),
                    std::span<const VideoDraw>(draws.data(), draws.size()),
                    context.light());
  }

  /// Makes the GPU half of what @p clip finished opening. It draws from then
  /// on, at @p item's place; when it does not open, the generation before
  /// keeps drawing.
  void take_opened(nxe::ModuleContext &ctx, gfx::device &device, Source &clip,
                   const VideoItem &item) {
    OpenedVideo opened =
        clip.opening.failed() ? OpenedVideo{} : clip.opening.get();
    clip.opening = {};
    const bool hardware = opened.vp9 != nullptr;
    GpuSourcePtr made =
        create_video_source(device, std::move(opened), &ctx.threads());
    if (made == nullptr && hardware) {
      // The hardware decoder would not take it: the CPU one may.
      start_open(ctx, clip, false);
      return;
    }
    if (made == nullptr) {
      if (item.state != nullptr)
        item.state->failed.store(clip.wanted, std::memory_order_relaxed);
      return;
    }
    if (item.pts > 0.0)
      (void)made->seek(item.pts, item.looping);
    clip.source = std::move(made);
    clip.generation = clip.wanted;
    clip.seeks = item.seeks;
    if (item.state != nullptr) {
      ClipState &state = *item.state;
      state.width.store(clip.source->width(), std::memory_order_relaxed);
      state.height.store(clip.source->height(), std::memory_order_relaxed);
      state.duration.store(clip.source->duration(), std::memory_order_relaxed);
      state.shown.store(clip.generation, std::memory_order_relaxed);
    }
  }

  /// Reads and demuxes @p clip's file on the I/O service's blocking threads,
  /// which also suit a platform media API, leaving the GPU half to record.
  static void start_open(nxe::ModuleContext &ctx, Source &clip,
                         const bool hardware) {
    nx::vfs::AsyncIoService *const io = ctx.async_io();
    if (io == nullptr) {
      clip.opening = ctx.threads().async(
          nx::task_priority::Normal, [path = clip.clip, hardware] {
            return open_video(path.view(), hardware);
          });
      return;
    }
    clip.opening =
        io->async({.priority = nx::task_priority::Normal},
                  [path = clip.clip, hardware](nx::vfs::AsyncIoContext &) {
                    return open_video(path.view(), hardware);
                  });
    // Refused while the service is full: the next frame asks again.
    if (!clip.opening.valid())
      clip.wanted = 0;
  }

  [[nodiscard]] const Decoder *
  find_decoder(const u32 scene, const nxe::scene::Entity entity) const {
    for (const nx::unique_ptr<Decoder> &d : m_decoders)
      if (d->scene == scene && d->owner == entity)
        return d.get();
    return nullptr;
  }

  [[nodiscard]] Decoder &decoder_for(const u32 scene,
                                     const nxe::scene::Entity entity) {
    for (nx::unique_ptr<Decoder> &d : m_decoders)
      if (d->scene == scene && d->owner == entity)
        return *d;
    m_decoders.push_back(nx::make_unique<Decoder>());
    m_decoders.back()->scene = scene;
    m_decoders.back()->owner = entity;
    return *m_decoders.back();
  }

  [[nodiscard]] Source &source_for(const u32 scene,
                                   const nxe::scene::Entity entity,
                                   const u64 frame) {
    for (nx::unique_ptr<Source> &s : m_sources)
      if (s->scene == scene && s->owner == entity) {
        s->drawn = frame;
        return *s;
      }
    m_sources.push_back(nx::make_unique<Source>());
    m_sources.back()->scene = scene;
    m_sources.back()->owner = entity;
    m_sources.back()->drawn = frame;
    return *m_sources.back();
  }

  void reap_sources(const u64 frame) {
    for (usize i = m_sources.size(); i-- > 0;)
      if (m_sources[i]->drawn + 1 < frame) {
        if (i != m_sources.size() - 1)
          m_sources[i] = std::move(m_sources.back());
        m_sources.pop_back();
      }
  }

  void start_audio(nxe::ModuleContext &ctx, Decoder &decoder,
                   const f64 start_seconds = 0.0) {
    decoder.audio_opening = {};
    decoder.audio_refused = false;
    if (decoder.source.empty() || !ctx.config().audio || !ctx.mixer().valid())
      return;
    // Reading the file and decoding its first second waits on storage and
    // costs a frame's worth of CPU; the I/O service's blocking threads take it.
    auto open = [path = decoder.source, file = decoder.audio_file,
                 loop = decoder.loop, start_seconds] {
      nx::shared_ptr<const WebmFile> read =
          file != nullptr ? file : WebmFile::load(path.view());
      nx::unique_ptr<nxe::audio::AudioStream> stream =
          open_video_audio(read, loop, start_seconds);
      return OpenedAudio{std::move(read), std::move(stream)};
    };
    nx::vfs::AsyncIoService *const io = ctx.async_io();
    decoder.audio_opening =
        io != nullptr
            ? io->async({.priority = nx::task_priority::Normal},
                        [open](nx::vfs::AsyncIoContext &) { return open(); })
            : ctx.threads().async(nx::task_priority::Normal, open);
    decoder.audio_refused =
        !decoder.audio_opening.valid() && io != nullptr && io->accepting();
  }

  [[nodiscard]] static bool has_audio(const Decoder &decoder) noexcept {
    return decoder.audio_started || decoder.audio_opening.valid();
  }

  /// Plays the audio track once its open is done.
  void take_audio(nxe::ModuleContext &ctx, Decoder &decoder) {
    if (!decoder.audio_opening.valid() || !decoder.audio_opening.ready())
      return;
    OpenedAudio opened = decoder.audio_opening.failed()
                             ? OpenedAudio{}
                             : decoder.audio_opening.get();
    decoder.audio_opening = {};
    decoder.audio_file = std::move(opened.file);
    nx::unique_ptr<nxe::audio::AudioStream> stream = std::move(opened.stream);
    if (stream == nullptr || !ctx.mixer().valid())
      return;
    const nxe::audio::VoiceHandle voice = ctx.mixer().play(*stream, {});
    if (!voice.valid())
      return;
    decoder.audio = std::move(stream);
    decoder.voice = voice;
    decoder.audio_started = true;
    decoder.paused = false;
    decoder.last_dsp = ctx.mixer().dsp_frame();
  }

  void reseat_audio(nxe::ModuleContext &ctx, Decoder &decoder,
                    const f64 seek_seconds) {
    if (ctx.mixer().valid())
      ctx.mixer().stop(decoder.voice);
    m_dying_streams.push_back({std::move(decoder.audio), decoder.voice});
    decoder.voice = {};
    decoder.audio_started = false;
    start_audio(ctx, decoder, seek_seconds);
  }

  /// Whether @p decoder's player is still in one of @p scenes and plays.
  [[nodiscard]] static bool
  playing(const std::span<nxe::scene::Scene *const> scenes,
          const Decoder &decoder) {
    for (nxe::scene::Scene *const scene : scenes)
      if (scene->runtime_id() == decoder.scene) {
        if (!scene->alive(decoder.owner))
          return false;
        const VideoPlayer *const player =
            scene->registry().try_get<VideoPlayer>(decoder.owner);
        return player != nullptr && player->autoplay;
      }
    return false;
  }

  static void register_in(nxe::scene::Scene &scene) {
    scene.registry().register_component<VideoPlayer>({.name = COMPONENT});
    scene.formats().add(
        nxe::scene::described<VideoPlayer>("video", "video_players"));
  }

  /// Stops the decoders whose player, node or scene has gone.
  void reap_decoders(nxe::ModuleContext &ctx) {
    nx::small_vector<nxe::scene::Scene *, 8> scenes;
    ctx.for_each_scene(
        [&scenes](nxe::scene::Scene &scene) { scenes.push_back(&scene); });
    for (usize i = m_decoders.size(); i-- > 0;) {
      if (playing({scenes.data(), scenes.size()}, *m_decoders[i]))
        continue;
      if (m_decoders[i]->audio_started && ctx.mixer().valid()) {
        ctx.mixer().stop(m_decoders[i]->voice);
        m_dying.push_back(std::move(m_decoders[i]));
      }
      if (i != m_decoders.size() - 1)
        m_decoders[i] = std::move(m_decoders.back());
      m_decoders.pop_back();
    }
  }

  void sweep_dying(nxe::ModuleContext &ctx) {
    const bool mixer_gone = !ctx.mixer().valid();
    for (usize i = m_dying.size(); i-- > 0;)
      if (mixer_gone || !ctx.mixer().is_playing(m_dying[i]->voice)) {
        if (i != m_dying.size() - 1)
          m_dying[i] = std::move(m_dying.back());
        m_dying.pop_back();
      }
  }

  void sweep_dying_streams(nxe::ModuleContext &ctx) {
    const bool mixer_gone = !ctx.mixer().valid();
    for (usize i = m_dying_streams.size(); i-- > 0;)
      if (mixer_gone || !ctx.mixer().is_playing(m_dying_streams[i].voice)) {
        if (i != m_dying_streams.size() - 1)
          m_dying_streams[i] = std::move(m_dying_streams.back());
        m_dying_streams.pop_back();
      }
  }

  VideoRenderer m_renderer;
  /// For each format a clip has drawn into.
  nxe::FormatPipelines m_pipelines;
  nx::vector<nx::unique_ptr<Decoder>> m_decoders;
  nx::vector<nx::unique_ptr<Decoder>> m_dying;
  nx::vector<DyingStream> m_dying_streams;
  nx::vector<nx::unique_ptr<Source>> m_sources;
  u32 m_sampler = 0;
  bool m_can_draw = false;
  bool m_audio_enabled = true;
  bool m_attached = false;
  u64 m_reload_epoch = 1;
};

} // namespace
} // namespace nxm::video

NX_DECLARE_MODULE(video, nxm::video::VideoModule)
