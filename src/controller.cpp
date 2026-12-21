#include <huxerui/alphavideo.h>

#include <huxerui/lifecycle.h>
#include <huxerui/state.h>
#include <huxerui/task.h>

#include "compositor/compositor.h"
#include "compositor/layout_math.h"
#include "metadata/alpha_config_parser.h"
#include "metadata/mp4_vapc_scanner.h"
#include "metadata/resource_stager.h"
#include "runtime/runtime_service.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace huxerui::alphavideo {

namespace {

constexpr int kMaxBusyRetries = 50;
constexpr auto kBusyRetryDelay = std::chrono::milliseconds(2);

class MediaPlayerAdapterImpl final : public detail::PlayerAdapter {
public:
  explicit MediaPlayerAdapterImpl(const media::MediaPlayerOptions& options)
      : player_(media::MediaPlayer::Create(options)) {}

  bool IsOpen() const noexcept override { return player_.IsOpen(); }
  void Close() noexcept override { player_.Close(); }
  media::MediaPlayerStatus Status() const override { return player_.Status(); }
  media::MediaTime EstimatedPosition() const override { return player_.EstimatedPosition(); }
  std::shared_ptr<ExternalTexture> VideoTexture() const override { return player_.VideoTexture(); }

  bool Prepare(media::MediaSource source, media::MediaPrepareOptions options) override {
    return player_.Prepare(std::move(source), options);
  }
  bool Clear() override { return player_.Clear(); }
  bool Play() override { return player_.Play(); }
  bool Pause() override { return player_.Pause(); }
  bool SeekTo(media::MediaTime position, media::MediaSeekMode mode) override {
    return player_.SeekTo(position, mode);
  }
  bool SetMuted(bool muted) override { return player_.SetMuted(muted); }
  bool SetVolume(double volume) override { return player_.SetVolume(volume); }
  bool SetPlaybackRate(double rate) override { return player_.SetPlaybackRate(rate); }
  bool SetLooping(bool looping) override { return player_.SetLooping(looping); }

  detail::PlayerSubscription SubscribeStatus(std::function<void(const media::MediaPlayerStatus&)> handler) override {
    auto sub = std::make_shared<media::MediaSubscription>(player_.SubscribeStatus(std::move(handler)));
    return detail::PlayerSubscription([sub] { sub->Cancel(); });
  }
  detail::PlayerSubscription SubscribeFirstFrame(std::function<void()> handler) override {
    auto sub = std::make_shared<media::MediaSubscription>(player_.SubscribeFirstFrame(std::move(handler)));
    return detail::PlayerSubscription([sub] { sub->Cancel(); });
  }
  detail::PlayerSubscription SubscribeEnded(std::function<void()> handler) override {
    auto sub = std::make_shared<media::MediaSubscription>(player_.SubscribeEnded(std::move(handler)));
    return detail::PlayerSubscription([sub] { sub->Cancel(); });
  }
  detail::PlayerSubscription SubscribeError(std::function<void(const media::MediaError&)> handler) override {
    auto sub = std::make_shared<media::MediaSubscription>(player_.SubscribeError(std::move(handler)));
    return detail::PlayerSubscription([sub] { sub->Cancel(); });
  }

private:
  media::MediaPlayer player_;
};

std::optional<std::string> ReadFileUtf8(const File& file, std::string& error) {
  auto result = file.ReadString();
  if (!result.Succeeded()) {
    error = "Failed to read file '" + file.Path() + "': " + result.Error().message;
    return std::nullopt;
  }
  return std::move(result).Value();
}

File ResolveAlphaPlayerConfigFile(const File& config_or_dir) {
  auto info = config_or_dir.Stat();
  if (info.Succeeded() && info.Value().type == FileType::Directory) {
    return config_or_dir.Child("config.json");
  }
  return config_or_dir;
}

} // namespace

namespace detail {

std::unique_ptr<PlayerAdapter> CreateMediaPlayerAdapter(const media::MediaPlayerOptions& options) {
  return std::make_unique<MediaPlayerAdapterImpl>(options);
}

AlphaRuntimeService::AlphaRuntimeService()
    : player_factory_([](const media::MediaPlayerOptions& opts) { return CreateMediaPlayerAdapter(opts); }),
      compositor_factory_([] { return CreatePlatformCompositor(); }),
      stager_(std::make_shared<ResourceStager>()) {}

AlphaRuntimeService::AlphaRuntimeService(PlayerAdapterFactory player_factory, CompositorFactory compositor_factory)
    : player_factory_(std::move(player_factory)),
      compositor_factory_(std::move(compositor_factory)),
      stager_(std::make_shared<ResourceStager>()) {}

std::unique_ptr<PlayerAdapter> AlphaRuntimeService::CreatePlayer(const media::MediaPlayerOptions& options) const {
  return player_factory_(options);
}

std::unique_ptr<AlphaCompositor> AlphaRuntimeService::CreateCompositor() const {
  return compositor_factory_();
}

} // namespace detail

class AlphaVideoController::Impl final : public std::enable_shared_from_this<Impl> {
public:
  Impl(
      std::shared_ptr<detail::AlphaRuntimeService> service,
      TaskScope tasks,
      std::shared_ptr<Resources> resources,
      std::optional<File> temp_dir,
      AlphaVideoControllerOptions options)
      : service_(std::move(service)),
        tasks_(std::move(tasks)),
        resources_(std::move(resources)),
        temp_dir_(std::move(temp_dir)),
        options_(std::move(options)),
        owner_thread_(std::this_thread::get_id()) {
    status_.muted = options_.initial_muted;
    published_status_ = status_;
  }

  ~Impl() { Close(); }

  void CheckThread() const {
    if (std::this_thread::get_id() != owner_thread_) {
      throw std::logic_error("HuxerUI AlphaVideoController requires its owning UI thread");
    }
  }

  bool HasOpenedOnce() const noexcept { return opened_once_; }

  void EnsureOpen() {
    CheckThread();
    if (!open_ && !closed_ && !opened_once_) {
      Open(true);
    }
  }

  void Open(bool bind_states_later) {
    CheckThread();
    if (open_ || closed_ || opened_once_) {
      return;
    }
    opened_once_ = true;
    media::MediaPlayerOptions media_opts{
        .buffer_profile = options_.buffer_profile,
        .audio_policy = options_.audio_policy,
        .cache = options_.cache,
    };
    player_ = service_->CreatePlayer(media_opts);
    compositor_ = service_->CreateCompositor();
    if (!player_ || !compositor_) {
      throw std::runtime_error("HuxerUI AlphaVideoController failed to create backend services");
    }
    player_->SetMuted(status_.muted);
    player_->SetVolume(status_.volume);
    player_->SetPlaybackRate(status_.playback_rate);
    player_->SetLooping(false);

    if (!bind_states_later) {
      observed_status_ = State<AlphaVideoStatus>(status_);
      observed_output_texture_ = State<std::shared_ptr<ExternalTexture>>(std::shared_ptr<ExternalTexture>{});
    }

    open_ = true;
    AttachPlayerSubscriptions();
  }

  void BindObservedStates(State<AlphaVideoStatus> status_state, State<std::shared_ptr<ExternalTexture>> texture_state) {
    observed_status_ = std::move(status_state);
    observed_output_texture_ = std::move(texture_state);
  }

  bool IsOpen() const noexcept { return open_ && player_ && player_->IsOpen(); }

  void Close() noexcept {
    closed_ = true;
    if (!open_) {
      return;
    }
    open_ = false;
    ++generation_;
    CancelBusyRetry();
    source_frame_sub_.Cancel();
    source_texture_.reset();
    status_sub_.Cancel();
    first_frame_sub_.Cancel();
    ended_sub_.Cancel();
    error_sub_.Cancel();
    if (player_) {
      player_->Close();
      player_.reset();
    }
    if (compositor_) {
      compositor_->Reset();
      compositor_.reset();
    }
    current_source_.reset();
    parsed_metadata_.reset();
    play_intent_ = false;
    paused_by_background_ = false;
    status_ = AlphaVideoStatus{.muted = options_.initial_muted};
    published_status_ = status_;
    SetVisibleOutputTexture(nullptr);
    PublishStatusIfChanged(false);
  }

  AlphaVideoStatus Status() const {
    CheckThread();
    if (observed_status_.IsValid()) {
      AlphaVideoStatus current = observed_status_;
      return current;
    }
    return status_;
  }

  media::MediaTime EstimatedPosition() const {
    CheckThread();
    if (!IsOpen()) {
      return {};
    }
    return player_->EstimatedPosition();
  }

  std::shared_ptr<ExternalTexture> OutputTexture() const {
    CheckThread();
    if (observed_output_texture_.IsValid()) {
      std::shared_ptr<ExternalTexture> current = observed_output_texture_;
      return current;
    }
    return visible_output_texture_;
  }

  bool Prepare(AlphaVideoSource source) {
    CheckThread();
    EnsureOpen();
    if (!IsOpen()) {
      return false;
    }
    ++generation_;
    CancelBusyRetry();
    source_frame_sub_.Cancel();
    source_texture_.reset();
    last_composited_revision_ = 0;
    busy_retry_count_ = 0;
    force_recomposite_ = false;
    play_intent_ = false;
    paused_by_background_ = false;
    first_frame_emitted_ = false;
    loop_seek_pending_ = false;
    if (compositor_) {
      compositor_->Reset();
    }
    SetVisibleOutputTexture(nullptr);

    current_source_ = std::move(source);
    parsed_metadata_.reset();
    status_.phase = AlphaVideoPhase::Preparing;
    status_.first_frame_rendered = false;
    status_.metadata.reset();
    status_.completed_passes = 0;
    status_.error.reset();
    PublishStatusIfChanged(true);

    std::optional<media::MediaSource> resolved_media;
    std::optional<std::string> metadata_text = current_source_->metadata_json;
    std::string stage_error;
    AlphaVideoError::Stage error_stage = AlphaVideoError::Stage::Source;

    const auto& input = current_source_->input;
    if (const auto* file = std::get_if<File>(&input)) {
      if (!metadata_text && current_source_->packing == AlphaPacking::Auto) {
        auto scan = detail::ScanMp4VapcBox(*file);
        if (!scan.error.empty()) {
          stage_error = scan.error;
          error_stage = AlphaVideoError::Stage::Metadata;
        } else if (scan.json) {
          metadata_text = std::move(scan.json);
        }
      }
      if (stage_error.empty()) {
        resolved_media.emplace(*file);
      }
    } else if (const auto* ref = std::get_if<AlphaFileReference>(&input)) {
      if (!ref->HasValue()) {
        stage_error = "AlphaVideoSource FileReference is empty";
      } else {
        if (!metadata_text && current_source_->packing == AlphaPacking::Auto) {
          auto scan = detail::ScanMp4VapcBox(ref->Value());
          if (!scan.error.empty()) {
            stage_error = scan.error;
            error_stage = AlphaVideoError::Stage::Metadata;
          } else if (scan.json) {
            metadata_text = std::move(scan.json);
          }
        }
        if (stage_error.empty()) {
          resolved_media.emplace(ref->Value());
        }
      }
    } else if (const auto* http = std::get_if<media::MediaHttpSource>(&input)) {
      try {
        resolved_media.emplace(*http);
      } catch (const std::exception& ex) {
        stage_error = ex.what();
      }
    } else if (const auto* pkg = std::get_if<AlphaPlayerPackageSource>(&input)) {
      const File config_file = ResolveAlphaPlayerConfigFile(pkg->config_or_directory);
      std::string read_err;
      auto config_text = ReadFileUtf8(config_file, read_err);
      if (!config_text) {
        stage_error = read_err;
      } else {
        auto parsed = detail::ParseAlphaPlayerConfigJson(*config_text, pkg->orientation, orientation_hint_);
        if (!parsed.Succeeded()) {
          stage_error = parsed.error;
          error_stage = AlphaVideoError::Stage::Metadata;
        } else if (!parsed.descriptor->relative_media_path || parsed.descriptor->relative_media_path->empty()) {
          stage_error = "AlphaPlayer config.json entry is missing 'path'";
          error_stage = AlphaVideoError::Stage::Metadata;
        } else {
          auto parent = config_file.Parent();
          if (!parent) {
            stage_error = "Cannot resolve parent directory of AlphaPlayer config.json";
          } else {
            try {
              File mp4 = parent->Resolve(*parsed.descriptor->relative_media_path);
              parsed_metadata_ = std::move(*parsed.descriptor);
              resolved_media.emplace(std::move(mp4));
            } catch (const std::exception& ex) {
              stage_error = std::string("Invalid media path in AlphaPlayer config.json: ") + ex.what();
              error_stage = AlphaVideoError::Stage::Metadata;
            }
          }
        }
      }
    } else if (const auto* res = std::get_if<RawResource>(&input)) {
      if (!resources_) {
        stage_error = "RawResource alpha video source requires a live HuxerUI Resources service";
      } else {
        try {
          RawAsset asset = resources_->GetRawResource(*res);
          Bytes bytes = asset.ReadBytes(false);
          auto staged = service_->Stager()->StageBytes(bytes, temp_dir_);
          if (!staged.Succeeded()) {
            stage_error = staged.error;
          } else {
            resolved_media = std::move(staged.media_source);
            if (!metadata_text && staged.extracted_metadata_json) {
              metadata_text = std::move(staged.extracted_metadata_json);
            }
          }
        } catch (const std::exception& ex) {
          stage_error = ex.what();
        }
      }
    } else if (const auto* asset = std::get_if<RawAsset>(&input)) {
      if (!asset->HasValue()) {
        stage_error = "AlphaVideoSource RawAsset is empty";
      } else {
        try {
          Bytes bytes = asset->ReadBytes(false);
          auto staged = service_->Stager()->StageBytes(bytes, temp_dir_);
          if (!staged.Succeeded()) {
            stage_error = staged.error;
          } else {
            resolved_media = std::move(staged.media_source);
            if (!metadata_text && staged.extracted_metadata_json) {
              metadata_text = std::move(staged.extracted_metadata_json);
            }
          }
        } catch (const std::exception& ex) {
          stage_error = ex.what();
        }
      }
    }

    if (stage_error.empty() && metadata_text && !parsed_metadata_) {
      auto parsed = detail::ParseAnyAlphaMetadataJson(*metadata_text, AlphaOrientationPreference::Auto, orientation_hint_);
      if (!parsed.Succeeded()) {
        stage_error = parsed.error;
        error_stage = AlphaVideoError::Stage::Metadata;
      } else {
        parsed_metadata_ = std::move(*parsed.descriptor);
      }
    }

    if (!stage_error.empty() || !resolved_media) {
      Fail(AlphaVideoError{
          .stage = error_stage,
          .message = stage_error.empty() ? "Failed to resolve AlphaVideoSource" : std::move(stage_error),
          .fatal = true,
      });
      return true;
    }

    media::MediaPrepareOptions prepare_opts{};
    prepare_opts.use_cache = options_.cache.has_value();
    if (!player_->Prepare(std::move(*resolved_media), prepare_opts)) {
      Fail(AlphaVideoError{
          .stage = AlphaVideoError::Stage::Decode,
          .message = "Underlying Lib-Media player rejected Prepare()",
          .fatal = true,
      });
      return false;
    }
    return true;
  }

  bool Play(std::uint32_t iterations) {
    CheckThread();
    EnsureOpen();
    if (!IsOpen() || status_.phase == AlphaVideoPhase::Empty || status_.phase == AlphaVideoPhase::Failed) {
      return false;
    }
    status_.target_iterations = iterations;
    status_.looping = (iterations == 0);
    paused_by_background_ = false;
    play_intent_ = true;

    if (status_.phase == AlphaVideoPhase::Ended) {
      status_.completed_passes = 0;
      loop_seek_pending_ = false;
      player_->SeekTo(media::MediaTime{}, media::MediaSeekMode::Default);
      player_->Play();
    } else {
      // Always forward Play() even during Preparing so MediaPlayer records play_when_ready = true
      // immediately; otherwise an async Paused event emitted while resetting a previous source can
      // override Ready before OnMediaStatus runs.
      player_->Play();
    }
    PublishStatusIfChanged(true);
    return true;
  }

  bool Pause() {
    CheckThread();
    EnsureOpen();
    if (!IsOpen() || status_.phase == AlphaVideoPhase::Empty || status_.phase == AlphaVideoPhase::Failed) {
      return false;
    }
    play_intent_ = false;
    paused_by_background_ = false;
    loop_seek_pending_ = false;
    player_->Pause();
    if (status_.phase == AlphaVideoPhase::Playing) {
      status_.phase = AlphaVideoPhase::Paused;
    }
    PublishStatusIfChanged(true);
    return true;
  }

  bool Stop(bool clear_frame) {
    CheckThread();
    EnsureOpen();
    if (!IsOpen()) {
      return false;
    }
    play_intent_ = false;
    paused_by_background_ = false;
    loop_seek_pending_ = false;
    player_->Pause();
    if (clear_frame) {
      SetVisibleOutputTexture(nullptr);
    }
    if (status_.phase == AlphaVideoPhase::Playing || status_.phase == AlphaVideoPhase::Preparing) {
      status_.phase = AlphaVideoPhase::Paused;
    }
    PublishStatusIfChanged(true);
    return true;
  }

  bool Clear() {
    CheckThread();
    EnsureOpen();
    if (!IsOpen()) {
      return false;
    }
    ++generation_;
    CancelBusyRetry();
    source_frame_sub_.Cancel();
    source_texture_.reset();
    last_composited_revision_ = 0;
    play_intent_ = false;
    paused_by_background_ = false;
    first_frame_emitted_ = false;
    loop_seek_pending_ = false;
    current_source_.reset();
    parsed_metadata_.reset();
    player_->Clear();
    if (compositor_) {
      compositor_->Reset();
    }
    SetVisibleOutputTexture(nullptr);
    status_.phase = AlphaVideoPhase::Empty;
    status_.first_frame_rendered = false;
    status_.metadata.reset();
    status_.completed_passes = 0;
    status_.error.reset();
    PublishStatusIfChanged(true);
    return true;
  }

  bool SeekTo(media::MediaTime position, media::MediaSeekMode mode) {
    CheckThread();
    if (!std::isfinite(position.count()) || position.count() < 0.0) {
      throw std::invalid_argument("HuxerUI AlphaVideo seek position must be finite and nonnegative");
    }
    EnsureOpen();
    if (!IsOpen() || status_.phase == AlphaVideoPhase::Empty || status_.phase == AlphaVideoPhase::Preparing ||
        status_.phase == AlphaVideoPhase::Failed) {
      return false;
    }
    if (status_.phase == AlphaVideoPhase::Ended) {
      status_.phase = AlphaVideoPhase::Paused;
      PublishStatusIfChanged(true);
    }
    return player_->SeekTo(position, mode);
  }

  bool SetMuted(bool muted) {
    CheckThread();
    EnsureOpen();
    if (!IsOpen()) {
      return false;
    }
    status_.muted = muted;
    player_->SetMuted(muted);
    PublishStatusIfChanged(true);
    return true;
  }

  bool SetVolume(double volume) {
    CheckThread();
    if (!std::isfinite(volume) || volume < 0.0 || volume > 1.0) {
      throw std::invalid_argument("HuxerUI AlphaVideo volume must be finite and in [0, 1]");
    }
    EnsureOpen();
    if (!IsOpen()) {
      return false;
    }
    status_.volume = volume;
    player_->SetVolume(volume);
    PublishStatusIfChanged(true);
    return true;
  }

  bool SetPlaybackRate(double rate) {
    CheckThread();
    if (!std::isfinite(rate) || rate <= 0.0 || rate > 4.0) {
      throw std::invalid_argument("HuxerUI AlphaVideo playback_rate must be finite and in (0, 4]");
    }
    EnsureOpen();
    if (!IsOpen()) {
      return false;
    }
    status_.playback_rate = rate;
    player_->SetPlaybackRate(rate);
    PublishStatusIfChanged(true);
    return true;
  }

  bool SetKeepLastFrameOnEnd(bool keep_last_frame) {
    CheckThread();
    EnsureOpen();
    if (!IsOpen()) {
      return false;
    }
    options_.keep_last_frame_on_end = keep_last_frame;
    return true;
  }

  void SetOrientationHint(Size viewport_size) {
    CheckThread();
    if (viewport_size.width > 0.0F && viewport_size.height > 0.0F) {
      orientation_hint_ = viewport_size;
    }
  }

  bool SuspendForBackground() {
    CheckThread();
    if (!IsOpen() || !play_intent_ || paused_by_background_) {
      return false;
    }
    paused_by_background_ = true;
    player_->Pause();
    return true;
  }

  void ResumeFromBackground() {
    CheckThread();
    if (!IsOpen()) {
      return;
    }
    if (source_texture_) {
      force_recomposite_ = true;
      DrainCompositeOnUiThread();
    }
    if (paused_by_background_) {
      paused_by_background_ = false;
      if (play_intent_) {
        player_->Play();
      }
    }
  }

  void NotifyForegroundResumed() {
    CheckThread();
    if (!IsOpen() || !source_texture_) {
      return;
    }
    force_recomposite_ = true;
    DrainCompositeOnUiThread();
  }

  bool ForceRecomposite() {
    CheckThread();
    if (!IsOpen() || !source_texture_) {
      return false;
    }
    force_recomposite_ = true;
    DrainCompositeOnUiThread();
    return visible_output_texture_ != nullptr;
  }

  AlphaVideoSubscription SubscribeStatus(std::function<void(const AlphaVideoStatus&)> handler) {
    CheckThread();
    if (!handler) {
      throw std::invalid_argument("HuxerUI AlphaVideo status handler must not be empty");
    }
    const auto id = ++next_subscription_;
    status_handlers_.emplace(id, std::move(handler));
    std::weak_ptr<Impl> weak = shared_from_this();
    tasks_.Post([weak, id] {
      if (auto self = weak.lock(); self && self->open_) {
        if (auto it = self->status_handlers_.find(id); it != self->status_handlers_.end()) {
          auto fn = it->second;
          fn(self->status_);
        }
      }
    });
    return AlphaVideoSubscription([weak, id] {
      if (auto self = weak.lock()) {
        self->status_handlers_.erase(id);
      }
    });
  }

  AlphaVideoSubscription SubscribeFirstFrame(std::function<void(const AlphaVideoMetadata&)> handler) {
    CheckThread();
    if (!handler) {
      throw std::invalid_argument("HuxerUI AlphaVideo first-frame handler must not be empty");
    }
    const auto id = ++next_subscription_;
    first_frame_handlers_.emplace(id, std::move(handler));
    std::weak_ptr<Impl> weak = shared_from_this();
    return AlphaVideoSubscription([weak, id] {
      if (auto self = weak.lock()) {
        self->first_frame_handlers_.erase(id);
      }
    });
  }

  AlphaVideoSubscription SubscribeCompleted(std::function<void()> handler) {
    CheckThread();
    if (!handler) {
      throw std::invalid_argument("HuxerUI AlphaVideo completed handler must not be empty");
    }
    const auto id = ++next_subscription_;
    completed_handlers_.emplace(id, std::move(handler));
    std::weak_ptr<Impl> weak = shared_from_this();
    return AlphaVideoSubscription([weak, id] {
      if (auto self = weak.lock()) {
        self->completed_handlers_.erase(id);
      }
    });
  }

  AlphaVideoSubscription SubscribeLoopEnded(std::function<void(std::uint32_t)> handler) {
    CheckThread();
    if (!handler) {
      throw std::invalid_argument("HuxerUI AlphaVideo loop-ended handler must not be empty");
    }
    const auto id = ++next_subscription_;
    loop_ended_handlers_.emplace(id, std::move(handler));
    std::weak_ptr<Impl> weak = shared_from_this();
    return AlphaVideoSubscription([weak, id] {
      if (auto self = weak.lock()) {
        self->loop_ended_handlers_.erase(id);
      }
    });
  }

  AlphaVideoSubscription SubscribeError(std::function<void(const AlphaVideoError&)> handler) {
    CheckThread();
    if (!handler) {
      throw std::invalid_argument("HuxerUI AlphaVideo error handler must not be empty");
    }
    const auto id = ++next_subscription_;
    error_handlers_.emplace(id, std::move(handler));
    std::weak_ptr<Impl> weak = shared_from_this();
    return AlphaVideoSubscription([weak, id] {
      if (auto self = weak.lock()) {
        self->error_handlers_.erase(id);
      }
    });
  }

private:
  void AttachPlayerSubscriptions() {
    std::weak_ptr<Impl> weak = shared_from_this();
    status_sub_ = player_->SubscribeStatus([weak](const media::MediaPlayerStatus& ms) {
      if (auto self = weak.lock()) {
        self->OnMediaStatus(ms);
      }
    });
    first_frame_sub_ = player_->SubscribeFirstFrame([weak] {
      if (auto self = weak.lock()) {
        self->OnMediaFirstFrame();
      }
    });
    ended_sub_ = player_->SubscribeEnded([weak] {
      if (auto self = weak.lock()) {
        self->OnMediaEnded();
      }
    });
    error_sub_ = player_->SubscribeError([weak](const media::MediaError& err) {
      if (auto self = weak.lock()) {
        self->OnMediaError(err);
      }
    });
  }

  void BindSourceTexture(std::shared_ptr<ExternalTexture> next) {
    if (next == source_texture_) {
      return;
    }
    CancelBusyRetry();
    source_frame_sub_.Cancel();
    source_texture_ = std::move(next);
    last_composited_revision_ = 0;
    busy_retry_count_ = 0;

    if (!source_texture_) {
      return;
    }

    // Subscribe FIRST, then check Revision() so no concurrent frame publication between them can be missed.
    std::weak_ptr<Impl> weak = shared_from_this();
    source_frame_sub_ = source_texture_->SubscribeFrameAvailable([weak] {
      if (auto self = weak.lock()) {
        self->ScheduleCompositeFromAnyThread();
      }
    });

    if (source_texture_->Revision() != last_composited_revision_) {
      DrainCompositeOnUiThread();
    }
  }

  void ScheduleCompositeFromAnyThread() {
    if (!composite_scheduled_.exchange(true, std::memory_order_acq_rel)) {
      std::weak_ptr<Impl> weak = shared_from_this();
      tasks_.Post([weak] {
        if (auto self = weak.lock()) {
          self->DrainCompositeOnUiThread();
        }
      });
    }
  }

  void DrainCompositeOnUiThread() {
    if (!open_ || !source_texture_ || !current_source_ || !compositor_) {
      composite_scheduled_.store(false, std::memory_order_release);
      return;
    }
    // Clear the coalescing flag BEFORE reading Revision() to close any race with a concurrent publisher.
    composite_scheduled_.store(false, std::memory_order_seq_cst);

    const std::uint64_t target_rev = source_texture_->Revision();
    if (!force_recomposite_ && target_rev == last_composited_revision_) {
      return;
    }

    const bool was_forced = std::exchange(force_recomposite_, false);
    auto result = compositor_->Composite(*source_texture_, *current_source_, parsed_metadata_);

    if (result.status == detail::CompositeStatus::Published) {
      busy_retry_count_ = 0;
      last_composited_revision_ = target_rev;
      if (result.resolved) {
        UpdateMetadataFromResolved(*result.resolved);
      }
      if (status_.phase != AlphaVideoPhase::Ended || options_.keep_last_frame_on_end) {
        SetVisibleOutputTexture(result.output);
      }
      if (!status_.first_frame_rendered) {
        status_.first_frame_rendered = true;
        if (status_.phase == AlphaVideoPhase::Preparing) {
          status_.phase = play_intent_ ? AlphaVideoPhase::Playing : AlphaVideoPhase::Ready;
        }
        PublishStatusIfChanged(true);
        EmitFirstFrameIfReady();
      } else {
        PublishStatusIfChanged(true);
      }
      // If another frame landed while compositing this one, queue one coalesced follow-up pass.
      if (source_texture_ && source_texture_->Revision() != last_composited_revision_) {
        ScheduleCompositeFromAnyThread();
      }
      return;
    }

    if (result.status == detail::CompositeStatus::BusyRetry) {
      if (was_forced) {
        force_recomposite_ = true;
      }
      ScheduleBusyRetry();
      return;
    }

    if (result.status == detail::CompositeStatus::Failed) {
      Fail(AlphaVideoError{
          .stage = AlphaVideoError::Stage::Composite,
          .message = result.error.empty() ? "Alpha video GPU compositing failed" : std::move(result.error),
          .fatal = true,
      });
    }
  }

  void ScheduleBusyRetry() {
    if (busy_retry_active_ || !open_) {
      return;
    }
    if (++busy_retry_count_ > kMaxBusyRetries) {
      busy_retry_count_ = 0;
      EmitError(AlphaVideoError{
          .stage = AlphaVideoError::Stage::Composite,
          .message = "Source GPU frame remained busy across retries",
          .fatal = false,
      });
      return;
    }
    busy_retry_active_ = true;
    const auto gen = generation_;
    std::weak_ptr<Impl> weak = shared_from_this();
    busy_retry_handle_ = tasks_.Launch([weak, gen]() -> Task<void> {
      co_await Delay(kBusyRetryDelay);
      if (auto self = weak.lock(); self && self->open_ && self->generation_ == gen) {
        self->busy_retry_active_ = false;
        self->DrainCompositeOnUiThread();
      }
    });
  }

  void CancelBusyRetry() noexcept {
    busy_retry_active_ = false;
    busy_retry_handle_.Cancel();
  }

  void UpdateMetadataFromResolved(const detail::ResolvedCompositeParams& resolved) {
    AlphaVideoMetadata meta = status_.metadata.value_or(AlphaVideoMetadata{});
    meta.output_size = Size{static_cast<float>(resolved.output_width), static_cast<float>(resolved.output_height)};
    meta.coded_video_size = Size{static_cast<float>(resolved.source_width), static_cast<float>(resolved.source_height)};
    meta.resolved_layout = AlphaRegionLayout{
        .rgb_rect = resolved.rgb_uv,
        .alpha_rect = resolved.alpha_uv,
        .output_size = meta.output_size,
        .normalized = true,
    };
    if (parsed_metadata_) {
      if (parsed_metadata_->fps) {
        meta.fps = parsed_metadata_->fps;
      }
      meta.has_vapx_fusion = parsed_metadata_->has_vapx_fusion;
      meta.suggested_align = parsed_metadata_->align;
    }
    if (player_) {
      const auto ms = player_->Status();
      if (ms.duration) {
        meta.duration = ms.duration;
      }
      if (ms.has_audio) {
        meta.has_audio = *ms.has_audio;
      }
    }
    status_.metadata = std::move(meta);
  }

  void OnMediaStatus(const media::MediaPlayerStatus& ms) {
    if (!open_ || !current_source_ || status_.phase == AlphaVideoPhase::Failed) {
      return;
    }

    if (auto tex = player_->VideoTexture()) {
      BindSourceTexture(std::move(tex));
    }

    if (status_.metadata) {
      if (ms.duration) {
        status_.metadata->duration = ms.duration;
      }
      if (ms.has_audio) {
        status_.metadata->has_audio = *ms.has_audio;
      }
    }

    switch (ms.phase) {
    case media::MediaPlaybackPhase::Ready:
      if (play_intent_ && !paused_by_background_ && !ms.play_when_ready) {
        player_->Play();
      }
      if (status_.phase == AlphaVideoPhase::Preparing && status_.first_frame_rendered) {
        status_.phase = play_intent_ ? AlphaVideoPhase::Playing : AlphaVideoPhase::Ready;
      } else if (status_.phase == AlphaVideoPhase::Preparing && ms.has_video == false) {
        Fail(AlphaVideoError{
            .stage = AlphaVideoError::Stage::Decode,
            .media_code = media::MediaErrorCode::InvalidSource,
            .message = "Alpha video source does not contain a video track",
            .fatal = true,
        });
        return;
      }
      break;
    case media::MediaPlaybackPhase::Playing:
      loop_seek_pending_ = false;
      if (status_.first_frame_rendered) {
        status_.phase = AlphaVideoPhase::Playing;
      }
      break;
    case media::MediaPlaybackPhase::Paused:
      if (play_intent_ && !paused_by_background_ && !ms.play_when_ready) {
        player_->Play();
      } else if (!play_intent_ && status_.phase != AlphaVideoPhase::Ended && status_.phase != AlphaVideoPhase::Empty) {
        status_.phase = status_.first_frame_rendered ? AlphaVideoPhase::Paused : AlphaVideoPhase::Preparing;
      }
      break;
    default:
      break;
    }
    PublishStatusIfChanged(true);
  }

  void OnMediaFirstFrame() {
    if (!open_ || !current_source_ || status_.phase == AlphaVideoPhase::Failed) {
      return;
    }
    auto tex = player_->VideoTexture();
    if (!tex) {
      Fail(AlphaVideoError{
          .stage = AlphaVideoError::Stage::Composite,
          .message = "MediaPlayer reported first frame without a readable VideoTexture (on Web, check HTTPS and CORS)",
          .fatal = true,
      });
      return;
    }
    BindSourceTexture(std::move(tex));
    if (!status_.first_frame_rendered) {
      // Force one synchronous attempt on first-frame callback if Revision() is already nonzero.
      if (source_texture_ && source_texture_->Revision() > 0) {
        DrainCompositeOnUiThread();
      }
    }
  }

  void OnMediaEnded() {
    if (!open_ || !current_source_ || status_.phase == AlphaVideoPhase::Failed || status_.phase == AlphaVideoPhase::Ended) {
      return;
    }
    if (loop_seek_pending_) {
      return;
    }
    ++status_.completed_passes;
    const std::uint32_t pass = status_.completed_passes;
    EmitLoopEnded(pass);

    const bool should_repeat = (status_.target_iterations == 0) || (pass < status_.target_iterations);
    if (should_repeat && play_intent_ && !paused_by_background_) {
      loop_seek_pending_ = true;
      if (player_->SeekTo(media::MediaTime{}, media::MediaSeekMode::Default)) {
        player_->Play();
        PublishStatusIfChanged(true);
        return;
      }
      loop_seek_pending_ = false;
    }

    play_intent_ = false;
    status_.phase = AlphaVideoPhase::Ended;
    if (!options_.keep_last_frame_on_end) {
      SetVisibleOutputTexture(nullptr);
    }
    PublishStatusIfChanged(true);
    EmitCompleted();
  }

  void OnMediaError(const media::MediaError& err) {
    if (!open_ || !current_source_) {
      return;
    }
    AlphaVideoError mapped{
        .stage = AlphaVideoError::Stage::Decode,
        .media_code = err.code,
        .message = err.message,
        .fatal = err.fatal,
    };
    if (err.fatal) {
      Fail(std::move(mapped));
    } else {
      EmitError(std::move(mapped));
    }
  }

  void Fail(AlphaVideoError error) {
    play_intent_ = false;
    paused_by_background_ = false;
    loop_seek_pending_ = false;
    CancelBusyRetry();
    status_.phase = AlphaVideoPhase::Failed;
    status_.error = error;
    PublishStatusIfChanged(true);
    EmitError(std::move(error));
  }

  void SetVisibleOutputTexture(std::shared_ptr<ExternalTexture> next) {
    if (visible_output_texture_ == next) {
      return;
    }
    visible_output_texture_ = std::move(next);
    if (observed_output_texture_.IsValid()) {
      try {
        observed_output_texture_ = visible_output_texture_;
      } catch (...) {
      }
    }
  }

  void PublishStatusIfChanged(bool notify_subscribers) {
    if (status_ == published_status_) {
      return;
    }
    published_status_ = status_;
    if (observed_status_.IsValid()) {
      try {
        observed_status_ = status_;
      } catch (...) {
      }
    }
    if (!notify_subscribers || status_handlers_.empty()) {
      return;
    }
    const auto snapshot = status_;
    std::vector<std::uint64_t> ids;
    ids.reserve(status_handlers_.size());
    for (const auto& [id, fn] : status_handlers_) {
      (void)fn;
      ids.push_back(id);
    }
    std::weak_ptr<Impl> weak = shared_from_this();
    tasks_.Post([weak, ids = std::move(ids), snapshot] {
      for (auto id : ids) {
        auto self = weak.lock();
        if (!self || !self->open_) {
          return;
        }
        if (auto it = self->status_handlers_.find(id); it != self->status_handlers_.end()) {
          auto fn = it->second;
          fn(snapshot);
        }
      }
    });
  }

  void EmitFirstFrameIfReady() {
    if (first_frame_emitted_ || !status_.metadata || first_frame_handlers_.empty()) {
      first_frame_emitted_ = true;
      return;
    }
    first_frame_emitted_ = true;
    const auto meta = *status_.metadata;
    const auto gen = generation_;
    std::vector<std::uint64_t> ids;
    ids.reserve(first_frame_handlers_.size());
    for (const auto& [id, fn] : first_frame_handlers_) {
      (void)fn;
      ids.push_back(id);
    }
    std::weak_ptr<Impl> weak = shared_from_this();
    tasks_.Post([weak, gen, ids = std::move(ids), meta] {
      for (auto id : ids) {
        auto self = weak.lock();
        if (!self || !self->open_ || self->generation_ != gen) {
          return;
        }
        if (auto it = self->first_frame_handlers_.find(id); it != self->first_frame_handlers_.end()) {
          auto fn = it->second;
          fn(meta);
        }
      }
    });
  }

  void EmitCompleted() {
    if (completed_handlers_.empty()) {
      return;
    }
    const auto gen = generation_;
    std::vector<std::uint64_t> ids;
    ids.reserve(completed_handlers_.size());
    for (const auto& [id, fn] : completed_handlers_) {
      (void)fn;
      ids.push_back(id);
    }
    std::weak_ptr<Impl> weak = shared_from_this();
    tasks_.Post([weak, gen, ids = std::move(ids)] {
      for (auto id : ids) {
        auto self = weak.lock();
        if (!self || !self->open_ || self->generation_ != gen) {
          return;
        }
        if (auto it = self->completed_handlers_.find(id); it != self->completed_handlers_.end()) {
          auto fn = it->second;
          fn();
        }
      }
    });
  }

  void EmitLoopEnded(std::uint32_t pass) {
    if (loop_ended_handlers_.empty()) {
      return;
    }
    const auto gen = generation_;
    std::vector<std::uint64_t> ids;
    ids.reserve(loop_ended_handlers_.size());
    for (const auto& [id, fn] : loop_ended_handlers_) {
      (void)fn;
      ids.push_back(id);
    }
    std::weak_ptr<Impl> weak = shared_from_this();
    tasks_.Post([weak, gen, ids = std::move(ids), pass] {
      for (auto id : ids) {
        auto self = weak.lock();
        if (!self || !self->open_ || self->generation_ != gen) {
          return;
        }
        if (auto it = self->loop_ended_handlers_.find(id); it != self->loop_ended_handlers_.end()) {
          auto fn = it->second;
          fn(pass);
        }
      }
    });
  }

  void EmitError(AlphaVideoError error) {
    if (error_handlers_.empty()) {
      return;
    }
    const auto gen = generation_;
    std::vector<std::uint64_t> ids;
    ids.reserve(error_handlers_.size());
    for (const auto& [id, fn] : error_handlers_) {
      (void)fn;
      ids.push_back(id);
    }
    std::weak_ptr<Impl> weak = shared_from_this();
    tasks_.Post([weak, gen, ids = std::move(ids), error = std::move(error)] {
      for (auto id : ids) {
        auto self = weak.lock();
        if (!self || !self->open_ || self->generation_ != gen) {
          return;
        }
        if (auto it = self->error_handlers_.find(id); it != self->error_handlers_.end()) {
          auto fn = it->second;
          fn(error);
        }
      }
    });
  }

  std::shared_ptr<detail::AlphaRuntimeService> service_;
  TaskScope tasks_;
  std::shared_ptr<Resources> resources_;
  std::optional<File> temp_dir_;
  AlphaVideoControllerOptions options_;
  std::thread::id owner_thread_;

  std::unique_ptr<detail::PlayerAdapter> player_;
  std::unique_ptr<detail::AlphaCompositor> compositor_;
  detail::PlayerSubscription status_sub_;
  detail::PlayerSubscription first_frame_sub_;
  detail::PlayerSubscription ended_sub_;
  detail::PlayerSubscription error_sub_;

  std::shared_ptr<ExternalTexture> source_texture_;
  ExternalTexture::FrameSubscription source_frame_sub_;
  std::atomic<bool> composite_scheduled_{false};
  std::uint64_t last_composited_revision_ = 0;
  bool force_recomposite_ = false;
  bool busy_retry_active_ = false;
  int busy_retry_count_ = 0;
  TaskHandle busy_retry_handle_;

  std::shared_ptr<ExternalTexture> visible_output_texture_;
  State<AlphaVideoStatus> observed_status_;
  State<std::shared_ptr<ExternalTexture>> observed_output_texture_;

  std::optional<AlphaVideoSource> current_source_;
  std::optional<detail::ParsedAlphaDescriptor> parsed_metadata_;
  Size orientation_hint_{};
  AlphaVideoStatus status_;
  AlphaVideoStatus published_status_;

  bool open_ = false;
  bool opened_once_ = false;
  bool closed_ = false;
  bool play_intent_ = false;
  bool paused_by_background_ = false;
  bool first_frame_emitted_ = false;
  bool loop_seek_pending_ = false;
  std::uint64_t generation_ = 0;

  std::uint64_t next_subscription_ = 0;
  std::map<std::uint64_t, std::function<void(const AlphaVideoStatus&)>> status_handlers_;
  std::map<std::uint64_t, std::function<void(const AlphaVideoMetadata&)>> first_frame_handlers_;
  std::map<std::uint64_t, std::function<void()>> completed_handlers_;
  std::map<std::uint64_t, std::function<void(std::uint32_t)>> loop_ended_handlers_;
  std::map<std::uint64_t, std::function<void(const AlphaVideoError&)>> error_handlers_;
};

namespace detail {

void ControllerAccess::NotifyForegroundResumed(const AlphaVideoController& controller) {
  if (controller.impl_) {
    controller.impl_->NotifyForegroundResumed();
  }
}

bool ControllerAccess::SuspendForBackground(const AlphaVideoController& controller) {
  return controller.impl_ ? controller.impl_->SuspendForBackground() : false;
}

void ControllerAccess::ResumeFromBackground(const AlphaVideoController& controller) {
  if (controller.impl_) {
    controller.impl_->ResumeFromBackground();
  }
}

bool ControllerAccess::ForceRecomposite(const AlphaVideoController& controller) {
  return controller.impl_ ? controller.impl_->ForceRecomposite() : false;
}

std::shared_ptr<AlphaVideoController::Impl> ControllerAccess::GetImpl(const AlphaVideoController& controller) noexcept {
  return controller.impl_;
}

} // namespace detail

AlphaVideoController AlphaVideoController::Create(AlphaVideoControllerOptions options) {
  auto service = UseService<detail::AlphaRuntimeService>();
  if (!service) {
    throw std::logic_error("AlphaVideoController requires huxerui::alphavideo::Install in application_hooks");
  }
  auto tasks = UseApplicationTaskScope();
  std::shared_ptr<Resources> resources;
  try {
    resources = UseService<Resources>();
  } catch (...) {
  }
  std::optional<File> temp_dir;
  try {
    if (auto dirs = UseService<AppDirectories>()) {
      temp_dir = dirs->temporary_directory;
    }
  } catch (...) {
  }
  auto impl = std::make_shared<Impl>(
      std::move(service), std::move(tasks), std::move(resources), std::move(temp_dir), std::move(options));
  impl->Open(false);
  return AlphaVideoController(std::move(impl));
}

bool AlphaVideoController::IsOpen() const noexcept {
  return impl_ && impl_->IsOpen();
}

void AlphaVideoController::Close() const noexcept {
  if (impl_) {
    impl_->Close();
  }
}

AlphaVideoStatus AlphaVideoController::Status() const {
  return impl_ ? impl_->Status() : AlphaVideoStatus{};
}

media::MediaTime AlphaVideoController::EstimatedPosition() const {
  return impl_ ? impl_->EstimatedPosition() : media::MediaTime{};
}

std::shared_ptr<ExternalTexture> AlphaVideoController::OutputTexture() const {
  return impl_ ? impl_->OutputTexture() : nullptr;
}

bool AlphaVideoController::Prepare(AlphaVideoSource source) const {
  return impl_ ? impl_->Prepare(std::move(source)) : false;
}

bool AlphaVideoController::Play(std::uint32_t iterations) const {
  return impl_ ? impl_->Play(iterations) : false;
}

bool AlphaVideoController::Pause() const {
  return impl_ ? impl_->Pause() : false;
}

bool AlphaVideoController::Stop(bool clear_frame) const {
  return impl_ ? impl_->Stop(clear_frame) : false;
}

bool AlphaVideoController::Clear() const {
  return impl_ ? impl_->Clear() : false;
}

bool AlphaVideoController::SeekTo(media::MediaTime position, media::MediaSeekMode mode) const {
  return impl_ ? impl_->SeekTo(position, mode) : false;
}

bool AlphaVideoController::SetMuted(bool muted) const {
  return impl_ ? impl_->SetMuted(muted) : false;
}

bool AlphaVideoController::SetVolume(double volume) const {
  return impl_ ? impl_->SetVolume(volume) : false;
}

bool AlphaVideoController::SetPlaybackRate(double rate) const {
  return impl_ ? impl_->SetPlaybackRate(rate) : false;
}

bool AlphaVideoController::SetKeepLastFrameOnEnd(bool keep_last_frame) const {
  return impl_ ? impl_->SetKeepLastFrameOnEnd(keep_last_frame) : false;
}

void AlphaVideoController::SetOrientationHint(Size viewport_size) const {
  if (impl_) {
    impl_->SetOrientationHint(viewport_size);
  }
}

AlphaVideoSubscription AlphaVideoController::SubscribeStatus(std::function<void(const AlphaVideoStatus&)> handler) const {
  if (!impl_) {
    throw std::logic_error("HuxerUI AlphaVideoController handle is empty");
  }
  return impl_->SubscribeStatus(std::move(handler));
}

AlphaVideoSubscription AlphaVideoController::SubscribeFirstFrame(
    std::function<void(const AlphaVideoMetadata&)> handler) const {
  if (!impl_) {
    throw std::logic_error("HuxerUI AlphaVideoController handle is empty");
  }
  return impl_->SubscribeFirstFrame(std::move(handler));
}

AlphaVideoSubscription AlphaVideoController::SubscribeCompleted(std::function<void()> handler) const {
  if (!impl_) {
    throw std::logic_error("HuxerUI AlphaVideoController handle is empty");
  }
  return impl_->SubscribeCompleted(std::move(handler));
}

AlphaVideoSubscription AlphaVideoController::SubscribeLoopEnded(std::function<void(std::uint32_t)> handler) const {
  if (!impl_) {
    throw std::logic_error("HuxerUI AlphaVideoController handle is empty");
  }
  return impl_->SubscribeLoopEnded(std::move(handler));
}

AlphaVideoSubscription AlphaVideoController::SubscribeError(std::function<void(const AlphaVideoError&)> handler) const {
  if (!impl_) {
    throw std::logic_error("HuxerUI AlphaVideoController handle is empty");
  }
  return impl_->SubscribeError(std::move(handler));
}

AlphaVideoController UseAlphaVideoController(AlphaVideoControllerOptions options, const std::source_location& location) {
  auto service = UseService<detail::AlphaRuntimeService>();
  if (!service) {
    throw std::logic_error("UseAlphaVideoController requires huxerui::alphavideo::Install in application_hooks");
  }
  auto tasks = UseTaskScope();
  auto status_state = UseState(AlphaVideoStatus{.muted = options.initial_muted}, location);
  auto texture_state = UseState(std::shared_ptr<ExternalTexture>{}, location);
  std::shared_ptr<Resources> resources;
  try {
    resources = UseService<Resources>();
  } catch (...) {
  }
  std::optional<File> temp_dir;
  try {
    if (auto dirs = UseService<AppDirectories>()) {
      temp_dir = dirs->temporary_directory;
    }
  } catch (...) {
  }
  auto retained = UseState(
      std::make_shared<AlphaVideoController::Impl>(
          std::move(service), std::move(tasks), std::move(resources), std::move(temp_dir), options),
      location);
  std::shared_ptr<AlphaVideoController::Impl> impl = retained;
  impl->BindObservedStates(status_state, texture_state);
  Lifecycle(
      [impl] {
        impl->EnsureOpen();
        return [impl] { impl->Close(); };
      },
      impl);
  return AlphaVideoController(std::move(impl));
}

} // namespace huxerui::alphavideo
