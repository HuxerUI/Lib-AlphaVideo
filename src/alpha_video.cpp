#include <huxerui/alphavideo.h>
#include <huxerui/huxerui.h>

#include "compositor/layout_math.h"
#include "runtime/runtime_service.h"

#include <memory>
#include <optional>
#include <utility>

namespace huxerui::alphavideo {

namespace {

struct AlphaSurfaceSpec {
  class Extension;

  AlphaVideoController controller;
  std::shared_ptr<ExternalTexture> texture;
  std::optional<Size> output_size;
  AlphaVideoViewOptions options;
  bool reduced_motion = false;

  bool operator==(const AlphaSurfaceSpec&) const = default;
};

class AlphaSurfaceSpec::Extension final : public NodeExtension {
public:
  Extension(ViewNode& node, const AlphaSurfaceSpec& spec) { Update(node, spec); }

  ~Extension() override {
    if (suspended_for_rm_ && spec_.controller.IsOpen()) {
      detail::ControllerAccess::ResumeFromBackground(spec_.controller);
      suspended_for_rm_ = false;
    }
  }

  void Update(ViewNode&, const AlphaSurfaceSpec& spec) {
    const bool paint_changed =
        spec_.texture != spec.texture || spec_.output_size != spec.output_size || spec_.options != spec.options;
    const bool next_rm_block = spec.options.honor_reduced_motion && spec.reduced_motion;
    const bool controller_changed = spec_.controller != spec.controller;
    if (controller_changed && suspended_for_rm_ && spec_.controller.IsOpen()) {
      detail::ControllerAccess::ResumeFromBackground(spec_.controller);
      suspended_for_rm_ = false;
    }

    spec_ = spec;

    if (spec_.controller.IsOpen()) {
      if (next_rm_block && !suspended_for_rm_) {
        suspended_for_rm_ = detail::ControllerAccess::SuspendForBackground(spec_.controller);
      } else if (!next_rm_block && suspended_for_rm_) {
        suspended_for_rm_ = false;
        detail::ControllerAccess::ResumeFromBackground(spec_.controller);
      }
    }

    if (paint_changed) {
      InvalidatePaint(PaintInvalidation::Foreground);
    }
  }

  PaintInvalidation PrepareGeometry(ViewNode& node, TextMeasurer&) override {
    const Rect next_bounds = node.ContentBounds();
    if (bounds_ != next_bounds) {
      bounds_ = next_bounds;
      if (spec_.controller.IsOpen() && bounds_.width > 0.0F && bounds_.height > 0.0F) {
        spec_.controller.SetOrientationHint({bounds_.width, bounds_.height});
      }
      return PaintInvalidation::Foreground;
    }
    return PaintInvalidation::None;
  }

  bool HitTest(ViewNode& node, Point position) const override {
    if (spec_.options.hit_test != AlphaHitTestMode::Bounds || !node.IsEnabled()) {
      return false;
    }
    return position.x >= bounds_.x && position.y >= bounds_.y && position.x < bounds_.x + bounds_.width &&
           position.y < bounds_.y + bounds_.height;
  }

  bool HoverHitTest(ViewNode& node, Point position) const override {
    return HitTest(node, position);
  }

  void PaintAboveContent(const ViewNode&, PaintContext& paint) const override {
    if (!spec_.texture || bounds_.width <= 0.0F || bounds_.height <= 0.0F) {
      return;
    }
    const Size content_size = spec_.output_size.value_or(spec_.texture->IntrinsicSize());
    const Rect local_dest = detail::FitAlphaVideo(content_size, {bounds_.width, bounds_.height}, spec_.options);
    const Rect dest{bounds_.x + local_dest.x, bounds_.y + local_dest.y, local_dest.width, local_dest.height};
    if (spec_.options.clip_to_bounds) {
      paint.PushClip(bounds_);
      paint.DrawImage(spec_.texture, dest);
      paint.PopClip();
    } else {
      paint.DrawImage(spec_.texture, dest);
    }
  }

private:
  AlphaSurfaceSpec spec_{};
  Rect bounds_{};
  bool suspended_for_rm_ = false;
};

struct DeclarativeSyncRecord {
  std::optional<AlphaVideoSource> last_source;
  std::uint64_t last_restart_token = 0;
  bool prepared = false;
};

[[huxerui::composable]]
View BuildAlphaVideoSurface(
    const AlphaVideoController& controller,
    const AlphaVideoViewOptions& options,
    EventEmitter events) {
  Lifecycle(
      [controller, events] {
        if (controller == AlphaVideoController{}) {
          return std::function<void()>([] {});
        }
        auto sub_first = std::make_shared<AlphaVideoSubscription>(
            controller.SubscribeFirstFrame([events](const AlphaVideoMetadata& meta) {
              events.Emit<AlphaVideoEvents::FirstFrame>(meta);
            }));
        auto sub_completed = std::make_shared<AlphaVideoSubscription>(
            controller.SubscribeCompleted([events] { events.Emit<AlphaVideoEvents::Completed>(); }));
        auto sub_loop = std::make_shared<AlphaVideoSubscription>(
            controller.SubscribeLoopEnded([events](std::uint32_t pass) {
              events.Emit<AlphaVideoEvents::LoopEnded>(pass);
            }));
        auto sub_error = std::make_shared<AlphaVideoSubscription>(
            controller.SubscribeError([events](const AlphaVideoError& error) {
              events.Emit<AlphaVideoEvents::Failed>(error);
            }));
        return std::function<void()>([sub_first, sub_completed, sub_loop, sub_error] {
          sub_first->Cancel();
          sub_completed->Cancel();
          sub_loop->Cancel();
          sub_error->Cancel();
        });
      },
      controller);

  auto suspended_bg_state = UseState(std::make_shared<bool>(false));
  const std::shared_ptr<bool> suspended_bg = suspended_bg_state;
  const bool pause_in_background = options.pause_in_background;
  UseWindow().OnLifecycleChanged(
      [controller, suspended_bg, pause_in_background](WindowLifecycleState state) {
        if (!controller.IsOpen()) {
          return;
        }
        if (state == WindowLifecycleState::Background) {
          if (pause_in_background && !*suspended_bg) {
            *suspended_bg = detail::ControllerAccess::SuspendForBackground(controller);
          }
        } else {
          if (*suspended_bg) {
            *suspended_bg = false;
            detail::ControllerAccess::ResumeFromBackground(controller);
          } else {
            detail::ControllerAccess::NotifyForegroundResumed(controller);
          }
        }
      },
      controller, pause_in_background);

  Lifecycle(
      [controller, suspended_bg] {
        return std::function<void()>([controller, suspended_bg] {
          if (*suspended_bg && controller.IsOpen()) {
            *suspended_bg = false;
            detail::ControllerAccess::ResumeFromBackground(controller);
          }
        });
      },
      controller);

  const auto status = controller.Status();
  const auto texture = controller.OutputTexture();
  const std::optional<Size> output_size = status.metadata ? std::optional<Size>(status.metadata->output_size) : std::nullopt;
  const bool reduced_motion = UseTheme().motion.reduced_motion;

  return Canvas([](PaintContext&, Size) {}).With(AlphaSurfaceSpec{
      .controller = controller,
      .texture = texture,
      .output_size = output_size,
      .options = options,
      .reduced_motion = reduced_motion,
  });
}

} // namespace

namespace detail {

void InstallWithFactories(
    ApplicationContext& context,
    PlayerAdapterFactory player_factory,
    CompositorFactory compositor_factory) {
  context.Provide(std::make_shared<AlphaRuntimeService>(std::move(player_factory), std::move(compositor_factory)));
}

} // namespace detail

void Install(ApplicationContext& context) {
  context.Provide(std::make_shared<detail::AlphaRuntimeService>());
}

[[huxerui::composable]]
View AlphaVideoView(AlphaVideoController controller, AlphaVideoViewOptions options) {
  detail::ValidateViewOptions(options);
  return BuildAlphaVideoSurface(controller, options, UseEvents());
}

[[huxerui::composable]]
View AlphaVideo(
    AlphaVideoSource source,
    AlphaVideoPlayback playback,
    AlphaVideoViewOptions view_options) {
  detail::ValidatePlaybackOptions(playback);
  detail::ValidateViewOptions(view_options);

  auto controller = UseAlphaVideoController(AlphaVideoControllerOptions{
      .initial_muted = playback.muted,
      .keep_last_frame_on_end = playback.keep_last_frame_on_end,
  });
  auto sync_cell_state = UseState(std::make_shared<DeclarativeSyncRecord>());
  const std::shared_ptr<DeclarativeSyncRecord> sync_cell = sync_cell_state;

  Lifecycle(
      [controller, sync_cell, source, playback] {
        if (controller == AlphaVideoController{}) {
          return std::function<void()>([] {});
        }
        const bool source_changed = !sync_cell->prepared || !sync_cell->last_source || *sync_cell->last_source != source;
        if (source_changed) {
          sync_cell->last_source = source;
          sync_cell->last_restart_token = playback.restart_token;
          sync_cell->prepared = true;
          controller.SetMuted(playback.muted);
          controller.SetVolume(playback.volume);
          controller.SetPlaybackRate(playback.playback_rate);
          controller.SetKeepLastFrameOnEnd(playback.keep_last_frame_on_end);
          controller.Prepare(source);
          if (playback.playing) {
            controller.Play(playback.iterations);
          }
        } else {
          controller.SetMuted(playback.muted);
          controller.SetVolume(playback.volume);
          controller.SetPlaybackRate(playback.playback_rate);
          controller.SetKeepLastFrameOnEnd(playback.keep_last_frame_on_end);

          if (sync_cell->last_restart_token != playback.restart_token) {
            sync_cell->last_restart_token = playback.restart_token;
            controller.SeekTo(media::MediaTime{}, media::MediaSeekMode::Default);
            if (playback.playing) {
              controller.Play(playback.iterations);
            } else {
              controller.Pause();
            }
          } else if (playback.playing) {
            const auto st = controller.Status();
            if (st.phase == AlphaVideoPhase::Ready || st.phase == AlphaVideoPhase::Paused ||
                st.phase == AlphaVideoPhase::Preparing) {
              controller.Play(playback.iterations);
            }
          } else {
            controller.Pause();
          }
        }
        return std::function<void()>([] {});
      },
      controller, source, playback);

  return BuildAlphaVideoSurface(controller, view_options, UseEvents());
}

} // namespace huxerui::alphavideo
