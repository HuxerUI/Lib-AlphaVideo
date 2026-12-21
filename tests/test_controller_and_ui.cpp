#include <huxerui/alphavideo.h>
#include <huxerui/huxerui.h>
#include <huxerui/testing/ui_test.h>

#include "compositor/compositor.h"
#include "runtime/runtime_service.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace huxerui;
using namespace huxerui::alphavideo;
using namespace huxerui::alphavideo::detail;
using namespace huxerui::testing;

namespace {

int g_failures = 0;

void Check(bool condition, const char* expr, int line) {
  if (!condition) {
    std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
    ++g_failures;
  }
}

#define EXPECT(cond) Check((cond), #cond, __LINE__)

/// Synthetic ExternalTexture exercising HuxerUI's real ExternalTexture::SubscribeFrameAvailable() & NotifyFrameAvailable().
class SyntheticTexture final : public ExternalTexture {
public:
  explicit SyntheticTexture(Size intrinsic_size) : ExternalTexture(intrinsic_size) {}

  void PushFrame(int width, int height, std::uint64_t tag = 0) {
    pixel_width_.store(width, std::memory_order_release);
    pixel_height_.store(height, std::memory_order_release);
    tag_.store(tag, std::memory_order_release);
    NotifyFrameAvailable();
  }

  int PixelWidth() const noexcept { return pixel_width_.load(std::memory_order_acquire); }
  int PixelHeight() const noexcept { return pixel_height_.load(std::memory_order_acquire); }
  std::uint64_t Tag() const noexcept { return tag_.load(std::memory_order_acquire); }

private:
  std::atomic<int> pixel_width_{0};
  std::atomic<int> pixel_height_{0};
  std::atomic<std::uint64_t> tag_{0};
};

class FakeCompositor final : public AlphaCompositor {
public:
  struct Stats {
    int composite_calls = 0;
    int published_frames = 0;
    int reset_calls = 0;
    int busy_retries_remaining = 0;
    std::uint64_t last_tag = 0;
  };

  explicit FakeCompositor(std::shared_ptr<Stats> stats) : stats_(std::move(stats)) {}

  CompositeResult Composite(
      const ExternalTexture& source,
      const AlphaVideoSource& spec,
      const std::optional<ParsedAlphaDescriptor>& parsed_metadata) override {
    ++stats_->composite_calls;
    const auto* synth = dynamic_cast<const SyntheticTexture*>(&source);
    if (!synth || synth->PixelWidth() <= 0 || synth->PixelHeight() <= 0) {
      return CompositeResult{.status = CompositeStatus::NoFrame};
    }

    if (stats_->busy_retries_remaining > 0) {
      --stats_->busy_retries_remaining;
      return CompositeResult{.status = CompositeStatus::BusyRetry};
    }

    const auto resolved = ResolveCompositeParams(synth->PixelWidth(), synth->PixelHeight(), spec, parsed_metadata);
    if (!resolved.Succeeded()) {
      return CompositeResult{.status = CompositeStatus::Failed, .error = resolved.error};
    }

    if (!output_ || out_w_ != resolved.params->output_width || out_h_ != resolved.params->output_height) {
      output_ = std::make_shared<SyntheticTexture>(
          Size{static_cast<float>(resolved.params->output_width), static_cast<float>(resolved.params->output_height)});
      out_w_ = resolved.params->output_width;
      out_h_ = resolved.params->output_height;
    }

    output_->PushFrame(out_w_, out_h_, synth->Tag());
    ++stats_->published_frames;
    stats_->last_tag = synth->Tag();
    return CompositeResult{
        .status = CompositeStatus::Published,
        .output = output_,
        .resolved = *resolved.params,
    };
  }

  void Reset() noexcept override {
    ++stats_->reset_calls;
    output_.reset();
    out_w_ = 0;
    out_h_ = 0;
  }

private:
  std::shared_ptr<Stats> stats_;
  std::shared_ptr<SyntheticTexture> output_;
  int out_w_ = 0;
  int out_h_ = 0;
};

class FakePlayerAdapter;

struct FakePlayerState {
  bool open = true;
  int prepare_calls = 0;
  int play_calls = 0;
  int pause_calls = 0;
  int seek_calls = 0;
  int clear_calls = 0;
  bool looping = false;
  bool muted = true;
  double volume = 1.0;
  double playback_rate = 1.0;
  media::MediaTime position{};
  std::optional<media::MediaSource> last_source;
  media::MediaPlayerStatus status{};
  std::shared_ptr<SyntheticTexture> source_texture = std::make_shared<SyntheticTexture>(Size{640.0F, 360.0F});

  std::uint64_t next_sub = 0;
  std::map<std::uint64_t, std::function<void(const media::MediaPlayerStatus&)>> status_subs;
  std::map<std::uint64_t, std::function<void()>> first_frame_subs;
  std::map<std::uint64_t, std::function<void()>> ended_subs;
  std::map<std::uint64_t, std::function<void(const media::MediaError&)>> error_subs;

  void EmitReadyAndFrame(int w, int h, std::uint64_t tag) {
    status.has_video = true;
    status.video_size = Size{static_cast<float>(w), static_cast<float>(h)};
    status.duration = media::MediaTime{2.0};
    status.first_frame_rendered = true;
    status.phase = status.play_when_ready ? media::MediaPlaybackPhase::Playing : media::MediaPlaybackPhase::Ready;
    EmitStatus();
    source_texture->PushFrame(w, h, tag);
    for (const auto& [id, fn] : first_frame_subs) {
      (void)id;
      fn();
    }
  }

  void PushNextFrame(int w, int h, std::uint64_t tag) { source_texture->PushFrame(w, h, tag); }

  void EmitEnded() {
    status.phase = media::MediaPlaybackPhase::Ended;
    status.play_when_ready = false;
    EmitStatus();
    std::vector<std::function<void()>> cbs;
    for (const auto& [id, fn] : ended_subs) {
      (void)id;
      cbs.push_back(fn);
    }
    for (const auto& fn : cbs) {
      fn();
    }
  }

  void EmitStatus() {
    std::vector<std::function<void(const media::MediaPlayerStatus&)>> cbs;
    for (const auto& [id, fn] : status_subs) {
      (void)id;
      cbs.push_back(fn);
    }
    for (const auto& fn : cbs) {
      fn(status);
    }
  }
};

class FakePlayerAdapter final : public PlayerAdapter {
public:
  explicit FakePlayerAdapter(std::shared_ptr<FakePlayerState> state) : state_(std::move(state)) {}

  bool IsOpen() const noexcept override { return state_->open; }
  void Close() noexcept override { state_->open = false; }
  media::MediaPlayerStatus Status() const override { return state_->status; }
  media::MediaTime EstimatedPosition() const override { return state_->position; }
  std::shared_ptr<ExternalTexture> VideoTexture() const override {
    return state_->status.first_frame_rendered ? state_->source_texture : nullptr;
  }

  bool Prepare(media::MediaSource source, media::MediaPrepareOptions) override {
    if (!state_->open) return false;
    ++state_->prepare_calls;
    state_->last_source = std::move(source);
    state_->status = {};
    state_->status.phase = media::MediaPlaybackPhase::Preparing;
    state_->EmitStatus();
    return true;
  }

  bool Clear() override {
    if (!state_->open) return false;
    ++state_->clear_calls;
    state_->status = {};
    state_->EmitStatus();
    return true;
  }

  bool Play() override {
    if (!state_->open) return false;
    ++state_->play_calls;
    state_->status.play_when_ready = true;
    if (state_->status.phase != media::MediaPlaybackPhase::Preparing) {
      state_->status.phase = media::MediaPlaybackPhase::Playing;
    }
    state_->EmitStatus();
    return true;
  }

  bool Pause() override {
    if (!state_->open) return false;
    ++state_->pause_calls;
    state_->status.play_when_ready = false;
    if (state_->status.phase == media::MediaPlaybackPhase::Playing) {
      state_->status.phase = media::MediaPlaybackPhase::Paused;
    }
    state_->EmitStatus();
    return true;
  }

  bool SeekTo(media::MediaTime position, media::MediaSeekMode) override {
    if (!state_->open) return false;
    ++state_->seek_calls;
    state_->position = position;
    return true;
  }

  bool SetMuted(bool muted) override {
    state_->muted = muted;
    return true;
  }
  bool SetVolume(double volume) override {
    state_->volume = volume;
    return true;
  }
  bool SetPlaybackRate(double rate) override {
    state_->playback_rate = rate;
    return true;
  }
  bool SetLooping(bool looping) override {
    state_->looping = looping;
    return true;
  }

  PlayerSubscription SubscribeStatus(std::function<void(const media::MediaPlayerStatus&)> handler) override {
    const auto id = ++state_->next_sub;
    state_->status_subs.emplace(id, std::move(handler));
    auto st = state_;
    return PlayerSubscription([st, id] { st->status_subs.erase(id); });
  }
  PlayerSubscription SubscribeFirstFrame(std::function<void()> handler) override {
    const auto id = ++state_->next_sub;
    state_->first_frame_subs.emplace(id, std::move(handler));
    auto st = state_;
    return PlayerSubscription([st, id] { st->first_frame_subs.erase(id); });
  }
  PlayerSubscription SubscribeEnded(std::function<void()> handler) override {
    const auto id = ++state_->next_sub;
    state_->ended_subs.emplace(id, std::move(handler));
    auto st = state_;
    return PlayerSubscription([st, id] { st->ended_subs.erase(id); });
  }
  PlayerSubscription SubscribeError(std::function<void(const media::MediaError&)> handler) override {
    const auto id = ++state_->next_sub;
    state_->error_subs.emplace(id, std::move(handler));
    auto st = state_;
    return PlayerSubscription([st, id] { st->error_subs.erase(id); });
  }

private:
  std::shared_ptr<FakePlayerState> state_;
};

struct RootViewService {
  std::function<View()> build;
};

View TestRootView() {
  return UseService<RootViewService>()->build();
}

struct TestHarness {
  std::vector<std::shared_ptr<FakePlayerState>> players;
  std::vector<std::shared_ptr<FakeCompositor::Stats>> compositors;

  void Install(ApplicationContext& ctx, std::function<View()> root_builder) {
    ctx.Provide(std::make_shared<RootViewService>(RootViewService{std::move(root_builder)}));
    InstallWithFactories(
        ctx,
        [this](const media::MediaPlayerOptions&) {
          auto st = std::make_shared<FakePlayerState>();
          players.push_back(st);
          return std::make_unique<FakePlayerAdapter>(std::move(st));
        },
        [this]() {
          auto stats = std::make_shared<FakeCompositor::Stats>();
          compositors.push_back(stats);
          return std::make_unique<FakeCompositor>(std::move(stats));
        });
  }
};

void TestPushCompositingOffscreenAndLoops() {
  TestHarness harness;
  AlphaVideoController captured;
  int first_frame_count = 0;
  int completed_count = 0;
  std::vector<std::uint32_t> loop_passes;

  Application app(
      TestRootView,
      {.application_hooks = {[&](ApplicationContext& ctx) {
         harness.Install(ctx, [&] {
           auto ctrl = UseAlphaVideoController();
           captured = ctrl;
           // Intentionally do NOT mount AlphaVideoView yet — verifies SubscribeFrameAvailable()
           // composites offscreen before any View is mounted (zero IsActive() dependency).
           return Text("Offscreen prewarm host");
         });
       }}});

  UiTest ui(app, {.viewport = {400.0F, 300.0F}});
  EXPECT(captured.IsOpen());
  EXPECT(harness.players.size() == 1);
  auto player = harness.players[0];
  auto comp = harness.compositors[0];

  auto s1 = captured.SubscribeFirstFrame([&](const AlphaVideoMetadata&) { ++first_frame_count; });
  auto s2 = captured.SubscribeCompleted([&] { ++completed_count; });
  auto s3 = captured.SubscribeLoopEnded([&](std::uint32_t pass) { loop_passes.push_back(pass); });

  // Inject 2 BusyRetry responses to verify bounded retry recovery.
  comp->busy_retries_remaining = 2;

  auto src = AlphaVideoSource::FromHttp(media::MediaHttpSource{.url = "https://example.test/gift.mp4"}, AlphaPacking::AlphaLeftRgbRight);
  EXPECT(captured.Prepare(src));
  EXPECT(captured.Play(2)); // 2 finite passes
  EXPECT(player->looping == false);

  // Push first frame while offscreen!
  player->EmitReadyAndFrame(1280, 720, 42);
  ui.PumpUntil([&] { return first_frame_count == 1; }, {.timeout = std::chrono::seconds(1), .step = std::chrono::milliseconds(2)});

  EXPECT(first_frame_count == 1);
  EXPECT(comp->published_frames == 1);
  EXPECT(comp->composite_calls == 3); // 2 BusyRetry + 1 Published
  EXPECT(comp->last_tag == 42);
  EXPECT(captured.OutputTexture() != nullptr);
  EXPECT(captured.Status().first_frame_rendered == true);
  EXPECT(captured.Status().metadata.has_value());
  EXPECT(captured.Status().metadata->output_size.width == 640.0F);
  EXPECT(captured.Status().metadata->output_size.height == 720.0F);

  // Pause and push a seek frame — SubscribeFrameAvailable() must still composite while paused!
  EXPECT(captured.Pause());
  ui.Pump();
  player->PushNextFrame(1280, 720, 77);
  ui.PumpUntil([&] { return comp->last_tag == 77; }, {.timeout = std::chrono::milliseconds(200), .step = std::chrono::milliseconds(5)});
  EXPECT(comp->last_tag == 77);
  EXPECT(first_frame_count == 1); // FirstFrame only fires once per source.

  // Resume and complete 2 finite iterations.
  EXPECT(captured.Play(2));
  player->EmitEnded(); // Pass 1 -> seeks to 0 & replays
  ui.Pump();
  EXPECT(loop_passes.size() == 1 && loop_passes[0] == 1);
  EXPECT(completed_count == 0);
  EXPECT(player->seek_calls >= 1);

  player->EmitEnded(); // Pass 2 -> completes!
  ui.Pump();
  EXPECT(loop_passes.size() == 2 && loop_passes[1] == 2);
  EXPECT(completed_count == 1);
  EXPECT(captured.Status().phase == AlphaVideoPhase::Ended);
  EXPECT(captured.OutputTexture() == nullptr); // keep_last_frame_on_end defaults to false.
}

void TestHitTestPassThroughVsBoundsAndBackgroundPause() {
  TestHarness harness;
  AlphaVideoController captured;
  int underlying_clicks = 0;
  State<AlphaHitTestMode> hit_mode_holder;

  Application app(
      TestRootView,
      {.application_hooks = {[&](ApplicationContext& ctx) {
         harness.Install(ctx, [&] {
           auto ctrl = UseAlphaVideoController();
           auto hit_mode = UseState(AlphaHitTestMode::PassThrough);
           captured = ctrl;
           hit_mode_holder = hit_mode;

           const AlphaHitTestMode current_mode = hit_mode;
           return Stack {
             Button("Under")
                 .OnClick([&] { ++underlying_clicks; })
                 .With(Frame{.width = 200.0F, .height = 100.0F}),
             AlphaVideoView(
                 ctrl,
                 {
                     .hit_test = current_mode,
                     .pause_in_background = true,
                 })
                 .With(Frame{.width = 200.0F, .height = 100.0F}),
           };
         });
       }}});

  UiTest ui(app, {.viewport = {400.0F, 300.0F}});
  auto btn_info = ui.Find(UiSelector::Text("Under")).One();
  const Point center{btn_info.bounds.x + btn_info.bounds.width * 0.5F,
                     btn_info.bounds.y + btn_info.bounds.height * 0.5F};

  // PassThrough: tap hits the underlying Button!
  ui.TapAt(center);
  EXPECT(underlying_clicks == 1);

  // Switch to Bounds: tap is blocked by AlphaVideoView!
  hit_mode_holder = AlphaHitTestMode::Bounds;
  ui.Pump();
  ui.TapAt(center);
  EXPECT(underlying_clicks == 1);

  // Bring headless UiTest window to Active (UiTest windows default to Background), then test Background -> Active.
  ui.UpdateWindowLifecycleState(WindowLifecycleState::Active);
  ui.PumpAndSettle();

  auto player = harness.players[0];
  captured.Prepare(AlphaVideoSource::FromHttp(media::MediaHttpSource{.url = "https://example.test/bg.mp4"}));
  captured.Play(1);
  player->EmitReadyAndFrame(640, 360, 1);
  ui.PumpAndSettle();
  const int pauses_before = player->pause_calls;
  const int plays_before = player->play_calls;

  ui.UpdateWindowLifecycleState(WindowLifecycleState::Background);
  ui.PumpAndSettle();
  EXPECT(player->pause_calls == pauses_before + 1);

  ui.UpdateWindowLifecycleState(WindowLifecycleState::Active);
  ui.PumpAndSettle();
  EXPECT(player->play_calls == plays_before + 1);
}

void TestDeclarativeAlphaVideoRecomposition() {
  TestHarness harness;
  State<int> unrelated;
  State<std::uint64_t> restart_token;
  State<std::string> url_state;
  int first_frames = 0;
  int completions = 0;

  Application app(
      TestRootView,
      {.application_hooks = {[&](ApplicationContext& ctx) {
         harness.Install(ctx, [&] {
           auto tick = UseState(0);
           auto restart = UseState<std::uint64_t>(0);
           auto url = UseState(std::string("https://example.test/v1.mp4"));
           unrelated = tick;
           restart_token = restart;
           url_state = url;

           const std::string current_url = url;
           const std::uint64_t current_restart = restart;

           return Column {
             Text(tick),
             AlphaVideo(
                 AlphaVideoSource::FromHttp(media::MediaHttpSource{.url = current_url}, AlphaPacking::AlphaLeftRgbRight),
                 AlphaVideoPlayback{
                     .playing = true,
                     .iterations = 1,
                     .restart_token = current_restart,
                 })
                 .With(Frame{.width = 200.0F, .height = 200.0F})
                 .On<AlphaVideoEvents::FirstFrame>([&](const AlphaVideoMetadata&) { ++first_frames; })
                 .On<AlphaVideoEvents::Completed>([&] { ++completions; }),
           };
         });
       }}});

  UiTest ui(app, {.viewport = {400.0F, 300.0F}});
  EXPECT(harness.players.size() == 1);
  auto player = harness.players[0];
  EXPECT(player->prepare_calls == 1);

  // Recompose with unrelated state change -> must NOT re-call Prepare!
  unrelated = 1;
  ui.Pump();
  unrelated = 2;
  ui.Pump();
  EXPECT(player->prepare_calls == 1);

  // First frame & completion events bubble to .On<AlphaVideoEvents::*>!
  player->EmitReadyAndFrame(640, 320, 10);
  ui.PumpUntil([&] { return first_frames == 1; }, {.timeout = std::chrono::milliseconds(200)});
  EXPECT(first_frames == 1);

  player->EmitEnded();
  ui.PumpUntil([&] { return completions == 1; }, {.timeout = std::chrono::milliseconds(200)});
  EXPECT(completions == 1);

  // Increment restart_token -> seeks to 0 & plays without re-calling Prepare!
  const int seeks_before = player->seek_calls;
  restart_token = 1;
  ui.Pump();
  EXPECT(player->prepare_calls == 1);
  EXPECT(player->seek_calls == seeks_before + 1);

  // Change source URL -> reloads!
  url_state = std::string("https://example.test/v2.mp4");
  ui.Pump();
  EXPECT(player->prepare_calls == 2);
}

void TestAlphaVideoQueuePriorityOverflowAndPrewarm() {
  TestHarness harness;
  AlphaVideoQueue captured_queue;
  std::vector<std::string> started_ids;
  std::vector<std::string> completed_ids;
  int drained_count = 0;

  Application app(
      TestRootView,
      {.application_hooks = {[&](ApplicationContext& ctx) {
         harness.Install(ctx, [&] {
           auto q = UseAlphaVideoQueue(AlphaVideoQueueOptions{
               .max_queue_size = 2,
               .overflow_policy = QueueOverflowPolicy::DropLowestPriority,
               .enable_prewarm_slot = true,
           });
           captured_queue = q;
           return AlphaVideoQueueView(q).With(Frame{.width = 200.0F, .height = 200.0F});
         });
       }}});

  UiTest ui(app, {.viewport = {400.0F, 300.0F}});
  EXPECT(harness.players.size() == 2); // 2 slots allocated for enable_prewarm_slot = true!

  auto sub_s = captured_queue.SubscribeItemStarted([&](const std::string& id) { started_ids.push_back(id); });
  auto sub_c = captured_queue.SubscribeItemCompleted([&](const std::string& id) { completed_ids.push_back(id); });
  auto sub_d = captured_queue.SubscribeDrained([&] { ++drained_count; });

  // 1. Enqueue first item -> starts immediately on slot 0.
  EXPECT(captured_queue.Enqueue({
      .id = "first",
      .source = AlphaVideoSource::FromHttp(media::MediaHttpSource{.url = "https://example.test/1.mp4"}),
      .priority = 0,
  }));
  ui.Pump();
  EXPECT(captured_queue.Status().active_item_id == "first");
  EXPECT(started_ids.size() == 1 && started_ids[0] == "first");

  // 2. Enqueue 3 pending items with max_queue_size=2 & DropLowestPriority:
  //    "low" (prio 1), "mid" (prio 5), "high" (prio 10) -> "low" must be evicted!
  EXPECT(captured_queue.Enqueue({
      .id = "low",
      .source = AlphaVideoSource::FromHttp(media::MediaHttpSource{.url = "https://example.test/low.mp4"}),
      .priority = 1,
  }));
  EXPECT(captured_queue.Enqueue({
      .id = "mid",
      .source = AlphaVideoSource::FromHttp(media::MediaHttpSource{.url = "https://example.test/mid.mp4"}),
      .priority = 5,
  }));
  EXPECT(captured_queue.Enqueue({
      .id = "high",
      .source = AlphaVideoSource::FromHttp(media::MediaHttpSource{.url = "https://example.test/high.mp4"}),
      .priority = 10,
  }));
  ui.Pump();

  EXPECT(captured_queue.Status().dropped_count == 1);
  EXPECT(captured_queue.Status().pending_count == 2);

  // Standby slot (slot 1) should have prewarmed "high"!
  EXPECT(harness.players[1]->prepare_calls >= 1);

  // Complete "first" on slot 0 -> ActiveController() swaps to prewarmed slot 1 ("high")!
  const AlphaVideoController before_swap = captured_queue.ActiveController();
  harness.players[0]->EmitEnded();
  ui.PumpUntil(
      [&] { return captured_queue.Status().active_item_id == "high"; },
      {.timeout = std::chrono::milliseconds(300)});
  ui.PumpAndSettle();

  EXPECT(captured_queue.ActiveController() != before_swap);
  EXPECT(completed_ids.size() == 1 && completed_ids[0] == "first");
  EXPECT(started_ids.size() == 2 && started_ids[1] == "high");

  // SkipCurrent advances to "mid".
  captured_queue.SkipCurrent();
  ui.PumpUntil(
      [&] { return captured_queue.Status().active_item_id == "mid"; },
      {.timeout = std::chrono::milliseconds(300)});
  EXPECT(captured_queue.Status().active_item_id == "mid");

  // Complete "mid" -> queue drains!
  harness.players[0]->EmitEnded();
  ui.PumpUntil([&] { return drained_count == 1; }, {.timeout = std::chrono::milliseconds(300)});
  EXPECT(!captured_queue.Status().is_playing);
  EXPECT(captured_queue.Status().pending_count == 0);
  EXPECT(drained_count == 1);

  // StopAll on idle queue stays clean.
  captured_queue.StopAll();
  ui.Pump();
  EXPECT(!captured_queue.Status().is_playing);
}

void TestRealMediaInstallUseControllerAndQueue() {
  AlphaVideoController captured_ctrl;
  AlphaVideoQueue captured_queue;

  auto root = [&]() -> View {
    auto ctrl = UseAlphaVideoController();
    auto queue = UseAlphaVideoQueue();
    captured_ctrl = ctrl;
    captured_queue = queue;
    return Stack {
      AlphaVideoView(ctrl),
      AlphaVideoQueueView(queue),
    };
  };

  struct RealRootBox {
    std::function<View()> builder;
  };
  auto box = std::make_shared<RealRootBox>(RealRootBox{root});

  Application app(
      []() -> View { return UseService<RealRootBox>()->builder(); },
      {.application_hooks = {
           media::Install,
           alphavideo::Install,
           [box](ApplicationContext& ctx) { ctx.Provide(box); },
       }});

  UiTest ui(app, {.viewport = {400.0F, 300.0F}});
  ui.PumpAndSettle();

  EXPECT(captured_ctrl.IsOpen());
  EXPECT(captured_queue.IsOpen());
  EXPECT(captured_queue.ActiveController().IsOpen());
}

void TestSwitchSourceDuringPlayForwardsPlayWhenReady() {
  TestHarness harness;
  AlphaVideoController captured;

  Application app(
      TestRootView,
      {.application_hooks = {[&](ApplicationContext& ctx) {
         harness.Install(ctx, [&] {
           auto ctrl = UseAlphaVideoController();
           captured = ctrl;
           return AlphaVideoView(ctrl).With(Frame{.width = 320.0F, .height = 240.0F});
         });
       }}});
  UiTest ui(app, {.viewport = {320.0F, 240.0F}});
  ui.PumpAndSettle();

  // First source plays normally.
  EXPECT(captured.Prepare(AlphaVideoSource::FromHttp({.url = "https://example.com/a.mp4"})));
  EXPECT(captured.Play(0));
  EXPECT(harness.players.size() == 1);
  auto p = harness.players[0];
  EXPECT(p->status.play_when_ready);
  p->EmitReadyAndFrame(640, 360, 1);
  ui.PumpAndSettle();
  EXPECT(captured.Status().phase == AlphaVideoPhase::Playing);

  // Switch to a second source while first is playing: Play() during Preparing must immediately
  // set play_when_ready on the underlying player so any stale Paused event cannot stall playback.
  EXPECT(captured.Prepare(AlphaVideoSource::FromHttp({.url = "https://example.com/b.mp4"})));
  EXPECT(captured.Play(0));
  EXPECT(p->status.play_when_ready);

  // Even if a backend emits a spurious Paused status while play_when_ready was false, controller recovers.
  p->status.play_when_ready = false;
  p->status.phase = media::MediaPlaybackPhase::Paused;
  p->EmitStatus();
  ui.PumpAndSettle();
  EXPECT(p->status.play_when_ready);

  p->EmitReadyAndFrame(1440, 1280, 2);
  ui.PumpAndSettle();
  EXPECT(captured.Status().phase == AlphaVideoPhase::Playing);
  EXPECT(captured.Status().metadata.has_value());
  const Size expected_size{720.0F, 1280.0F};
  EXPECT(captured.Status().metadata->output_size == expected_size);
}

} // namespace

int main() {
  try {
    std::cout << "Running TestPushCompositingOffscreenAndLoops...\n" << std::flush;
    TestPushCompositingOffscreenAndLoops();
    std::cout << "Running TestHitTestPassThroughVsBoundsAndBackgroundPause...\n" << std::flush;
    TestHitTestPassThroughVsBoundsAndBackgroundPause();
    std::cout << "Running TestDeclarativeAlphaVideoRecomposition...\n" << std::flush;
    TestDeclarativeAlphaVideoRecomposition();
    std::cout << "Running TestAlphaVideoQueuePriorityOverflowAndPrewarm...\n" << std::flush;
    TestAlphaVideoQueuePriorityOverflowAndPrewarm();
    std::cout << "Running TestRealMediaInstallUseControllerAndQueue...\n" << std::flush;
    TestRealMediaInstallUseControllerAndQueue();
    std::cout << "Running TestSwitchSourceDuringPlayForwardsPlayWhenReady...\n" << std::flush;
    TestSwitchSourceDuringPlayForwardsPlayWhenReady();
  } catch (const std::exception& ex) {
    std::cerr << "[EXCEPTION] " << ex.what() << "\n";
    return EXIT_FAILURE;
  }

  if (g_failures == 0) {
    std::cout << "All alphavideo_ui_tests passed.\n";
    return EXIT_SUCCESS;
  }
  std::cerr << g_failures << " assertion(s) failed in alphavideo_ui_tests.\n";
  return EXIT_FAILURE;
}
