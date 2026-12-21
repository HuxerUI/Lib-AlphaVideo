#pragma once

#include <functional>
#include <memory>

#include <huxerui/alphavideo.h>
#include <huxerui/external_texture.h>
#include <huxerui/media_player.h>
#include "compositor/compositor.h"
#include "metadata/resource_stager.h"

namespace huxerui::alphavideo::detail {

/// Move-only RAII subscription handle used internally by PlayerAdapter implementations.
class PlayerSubscription final {
public:
  PlayerSubscription() noexcept = default;
  explicit PlayerSubscription(std::function<void()> cancel) noexcept : cancel_(std::move(cancel)) {}
  PlayerSubscription(const PlayerSubscription&) = delete;
  PlayerSubscription& operator=(const PlayerSubscription&) = delete;
  PlayerSubscription(PlayerSubscription&& other) noexcept : cancel_(std::exchange(other.cancel_, {})) {}
  PlayerSubscription& operator=(PlayerSubscription&& other) noexcept {
    if (this != &other) {
      Cancel();
      cancel_ = std::exchange(other.cancel_, {});
    }
    return *this;
  }
  ~PlayerSubscription() { Cancel(); }

  void Cancel() noexcept {
    if (auto cancel = std::exchange(cancel_, {})) {
      cancel();
    }
  }

private:
  std::function<void()> cancel_;
};

/// Thin internal adapter over Lib-Media's MediaPlayer enabling deterministic headless UI tests without mocking
/// platform decoders. Production runtime wraps media::MediaPlayer::Create() directly with zero overhead.
class PlayerAdapter {
public:
  virtual ~PlayerAdapter() = default;

  virtual bool IsOpen() const noexcept = 0;
  virtual void Close() noexcept = 0;
  virtual media::MediaPlayerStatus Status() const = 0;
  virtual media::MediaTime EstimatedPosition() const = 0;
  virtual std::shared_ptr<ExternalTexture> VideoTexture() const = 0;

  virtual bool Prepare(media::MediaSource source, media::MediaPrepareOptions options) = 0;
  virtual bool Clear() = 0;
  virtual bool Play() = 0;
  virtual bool Pause() = 0;
  virtual bool SeekTo(media::MediaTime position, media::MediaSeekMode mode) = 0;
  virtual bool SetMuted(bool muted) = 0;
  virtual bool SetVolume(double volume) = 0;
  virtual bool SetPlaybackRate(double rate) = 0;
  virtual bool SetLooping(bool looping) = 0;

  virtual PlayerSubscription SubscribeStatus(std::function<void(const media::MediaPlayerStatus&)> handler) = 0;
  virtual PlayerSubscription SubscribeFirstFrame(std::function<void()> handler) = 0;
  virtual PlayerSubscription SubscribeEnded(std::function<void()> handler) = 0;
  virtual PlayerSubscription SubscribeError(std::function<void(const media::MediaError&)> handler) = 0;
};

using PlayerAdapterFactory = std::function<std::unique_ptr<PlayerAdapter>(const media::MediaPlayerOptions&)>;
using CompositorFactory = std::function<std::unique_ptr<AlphaCompositor>()>;

/// Application-scoped service registered by huxerui::alphavideo::Install().
class AlphaRuntimeService final {
public:
  AlphaRuntimeService();
  AlphaRuntimeService(PlayerAdapterFactory player_factory, CompositorFactory compositor_factory);

  std::unique_ptr<PlayerAdapter> CreatePlayer(const media::MediaPlayerOptions& options) const;
  std::unique_ptr<AlphaCompositor> CreateCompositor() const;
  const std::shared_ptr<ResourceStager>& Stager() const noexcept { return stager_; }

private:
  PlayerAdapterFactory player_factory_;
  CompositorFactory compositor_factory_;
  std::shared_ptr<ResourceStager> stager_;
};

/// Creates the production MediaPlayer-backed adapter.
std::unique_ptr<PlayerAdapter> CreateMediaPlayerAdapter(const media::MediaPlayerOptions& options);

/// Internal test hook installing custom player/compositor factories into an ApplicationContext.
void InstallWithFactories(
    ApplicationContext& context,
    PlayerAdapterFactory player_factory,
    CompositorFactory compositor_factory);

/// Internal bridge exposing controller helpers to AlphaVideoView and AlphaVideoQueue without widening public API.
struct ControllerAccess {
  static void NotifyForegroundResumed(const AlphaVideoController& controller);
  static bool SuspendForBackground(const AlphaVideoController& controller);
  static void ResumeFromBackground(const AlphaVideoController& controller);
  static bool ForceRecomposite(const AlphaVideoController& controller);
  static std::shared_ptr<AlphaVideoController::Impl> GetImpl(const AlphaVideoController& controller) noexcept;
};

} // namespace huxerui::alphavideo::detail
