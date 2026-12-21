#pragma once

/// @file
/// @brief Cross-platform GPU-composited alpha-channel video playback, declarative views, and priority effect queues
/// for HuxerUI.
///
/// Include `<huxerui/alphavideo.h>` and link `HuxerUI::AlphaVideo` (which transitively links `HuxerUI::Media`).
/// Register both `huxerui::media::Install` and `huxerui::alphavideo::Install` in `AppOptions::application_hooks`
/// before creating controllers, queues, or composing alpha-video views.
///
/// Frames are decoded by `HuxerUI::Media`, observed via `ExternalTexture::SubscribeFrameAvailable()` with zero VSync
/// polling and zero per-frame UI recomposition, composited on the GPU into a premultiplied-alpha `ExternalTexture`,
/// and rendered inside HuxerUI's normal `RenderScene`.
///
/// @code{.cpp}
/// #include <huxerui/alphavideo.h>
/// #include <huxerui/huxerui.h>
/// #include <huxerui/media_player.h>
///
/// using namespace huxerui;
/// using namespace huxerui::alphavideo;
///
/// View GiftOverlay(const File& gift_mp4) {
///   return AlphaVideo(
///       AlphaVideoSource::FromFile(gift_mp4, AlphaPacking::AlphaLeftRgbRight),
///       AlphaVideoPlayback{.iterations = 1},
///       AlphaVideoViewOptions{
///           .scale_mode = AlphaScaleMode::Contain,
///           .hit_test = AlphaHitTestMode::PassThrough,
///       })
///       .With(Frame{.width = 360.0F, .height = 640.0F});
/// }
/// @endcode

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <source_location>
#include <string>
#include <utility>
#include <variant>

#include <huxerui/app.h>
#include <huxerui/event.h>
#include <huxerui/external_texture.h>
#include <huxerui/file.h>
#include <huxerui/geometry.h>
#include <huxerui/layout.h>
#include <huxerui/media_player.h>
#include <huxerui/resource.h>
#include <huxerui/view.h>

/// @brief Cross-platform GPU-composited transparent video playback, metadata descriptors, views, and effect queues.
namespace huxerui::alphavideo {

namespace detail {
struct ControllerAccess;
struct QueueAccess;
} // namespace detail

// ============================================================================
// Layout & Mode Enums
// ============================================================================

/// @brief Selects how RGB color and grayscale alpha partitions are arranged inside a packed MP4 video frame.
enum class AlphaPacking {
  /// Probes an embedded Tencent VAP `vapc` box (or ByteDance `config.json` v2) and falls back to AlphaLeftRgbRight.
  Auto,
  /// Left half stores grayscale alpha; right half stores RGB (ByteDance AlphaPlayer v1 default).
  AlphaLeftRgbRight,
  /// Left half stores RGB; right half stores grayscale alpha.
  RgbLeftAlphaRight,
  /// Top half stores grayscale alpha; bottom half stores RGB.
  AlphaTopRgbBottom,
  /// Top half stores RGB; bottom half stores grayscale alpha.
  RgbTopAlphaBottom,
  /// Uses explicit RGB and alpha rectangles supplied in AlphaVideoSource::custom_layout.
  Custom,
};

/// @brief Describes how RGB samples in the packed video were authored relative to the alpha channel.
enum class AlphaColorMode {
  /// RGB samples are unpremultiplied (straight); the compositor emits premultiplied `(rgb * a, a)`.
  Straight,
  /// RGB samples are already premultiplied against black; the compositor clamps codec ringing and emits `(min(rgb, a), a)`.
  Premultiplied,
};

/// @brief Controls how the composited transparent output frame scales inside its view bounds.
///
/// Covers standard HuxerUI fitting semantics as well as ByteDance AlphaPlayer's width-locked and height-locked fill modes.
/// @see AlphaVideoViewOptions, AlphaVideoViewOptions::FromAlphaPlayerAlign()
enum class AlphaScaleMode {
  /// Scales uniformly until the complete output frame fits inside the view bounds.
  Contain,
  /// Scales uniformly until the view bounds are completely covered, cropping overflow according to alignment.
  Cover,
  /// Stretches width and height independently to fill the view bounds.
  Fill,
  /// Scales uniformly to match the view width, aligning vertically (used by AlphaPlayer TopFill and BottomFill).
  FitWidth,
  /// Scales uniformly to match the view height, aligning horizontally (used by AlphaPlayer LeftFill and RightFill).
  FitHeight,
  /// Behaves like Contain without enlarging beyond the output frame's pixel dimensions.
  ScaleDown,
  /// Keeps natural output dimensions without scaling, positioned by horizontal and vertical alignment.
  None,
};

/// @brief Selects how pointer hit-testing and hover routing behave on an AlphaVideo view.
enum class AlphaHitTestMode {
  /// Pointer clicks, taps, drags, and hovers pass through to underlying views (recommended default for overlays).
  PassThrough,
  /// The view's rectangular bounds participate in hit-testing and hover routing, blocking siblings underneath.
  Bounds,
};

/// @brief Controls portrait/landscape entry selection for ByteDance AlphaPlayer `config.json` packages.
enum class AlphaOrientationPreference {
  /// Chooses `portrait` when the view or viewport hint is taller than wide, and `landscape` otherwise.
  Auto,
  /// Prefers the `portrait` entry, falling back to `landscape` if absent.
  Portrait,
  /// Prefers the `landscape` entry, falling back to `portrait` if absent.
  Landscape,
};

// ============================================================================
// Geometry & Media Sources
// ============================================================================

/// @brief Explicit RGB and grayscale alpha sampling regions within a packed video frame.
///
/// Coordinates always use a logical top-left origin regardless of the underlying platform GPU texture origin.
/// `rgb_rect` and `alpha_rect` may differ in size (for example, Tencent VAP half-resolution alpha packing); the GPU
/// compositor upsamples alpha bilinearly with half-texel inset clamping to prevent cross-partition seam bleeding.
/// @see AlphaPacking::Custom, AlphaVideoSource::custom_layout
struct AlphaRegionLayout {
  /// Source rectangle carrying color samples (source pixels when `normalized` is false, or `[0, 1]` UVs when true).
  Rect rgb_rect{};
  /// Source rectangle carrying grayscale alpha samples (extracted via Rec.709 luma).
  Rect alpha_rect{};
  /// Desired logical output size in pixels; zero defaults to `rgb_rect`'s resolved pixel dimensions.
  Size output_size{};
  /// True when `rgb_rect` and `alpha_rect` are normalized `[0, 1]` UV coordinates rather than source pixels.
  bool normalized = false;

  bool operator==(const AlphaRegionLayout&) const = default;
};

/// @brief Copyable, equality-comparable wrapper retaining a provider-granted FileReference across UI recompositions.
///
/// Equality compares shared handle identity so passing the same AlphaFileReference across recompositions does not
/// reload the underlying video source.
/// @see AlphaVideoSource::FromFileReference()
class AlphaFileReference final {
public:
  AlphaFileReference() noexcept = default;
  /// @brief Wraps an owned FileReference inside a shared, equality-comparable handle.
  /// @param reference Provider-granted file reference (such as a file-picker or browser file handle).
  explicit AlphaFileReference(FileReference reference)
      : reference_(std::make_shared<FileReference>(std::move(reference))) {}
  AlphaFileReference(const AlphaFileReference&) noexcept = default;
  AlphaFileReference(AlphaFileReference&&) noexcept = default;
  AlphaFileReference& operator=(const AlphaFileReference&) noexcept = default;
  AlphaFileReference& operator=(AlphaFileReference&&) noexcept = default;
  ~AlphaFileReference() = default;

  /// @brief Reports whether this wrapper holds a FileReference.
  /// @return True when initialized with a FileReference; false for a default-constructed handle.
  bool HasValue() const noexcept { return static_cast<bool>(reference_); }

  /// @brief Borrows the retained FileReference.
  /// @return Borrowed reference valid while this AlphaFileReference remains alive. Call HasValue() first.
  const FileReference& Value() const { return *reference_; }

  bool operator==(const AlphaFileReference&) const = default;

private:
  std::shared_ptr<const FileReference> reference_;
};

/// @brief Describes a ByteDance AlphaPlayer bundle directory or `config.json` manifest file.
/// @see AlphaVideoSource::FromAlphaPlayerPackage()
struct AlphaPlayerPackageSource {
  /// Path to `config.json`, or to a directory containing `config.json` alongside its referenced MP4 assets.
  File config_or_directory;
  /// Track orientation rule applied when both `portrait` and `landscape` entries exist in `config.json`.
  AlphaOrientationPreference orientation = AlphaOrientationPreference::Auto;

  bool operator==(const AlphaPlayerPackageSource&) const = default;
};

/// @brief Complete, value-comparable input specification for an alpha-channel video asset.
///
/// Supports local files, provider-granted FileReference handles, HTTP(S) URLs, packaged HuxerUI RawResource /
/// RawAsset payloads, and ByteDance AlphaPlayer `config.json` packages. Because AlphaVideoSource supports value
/// equality, declarative AlphaVideo() views do not reload when recomposed with an equal source.
///
/// Platform notes:
/// - Packaged `RawResource` and `RawAsset` payloads are staged to content-hashed temporary files on native platforms
///   and cleaned up when the application service shuts down. On Web, staging raw bytes into `Lib-Media` is unsupported;
///   supply `MediaHttpSource` (with CORS enabled for WebGL sampling) or `FileReference` instead.
/// - Remote HTTP(S) MP4 streams whose `vapc` box lies after `mdat` cannot be probed synchronously before opening; pass
///   out-of-band JSON through `metadata_json` or specify an explicit `packing` / `custom_layout`.
///
/// @code{.cpp}
/// auto local = AlphaVideoSource::FromFile(File("/assets/rocket.mp4"), AlphaPacking::AlphaLeftRgbRight);
/// auto remote = AlphaVideoSource::FromHttp({.url = "https://cdn.example.com/rocket.mp4"}, AlphaPacking::Auto);
/// @endcode
struct AlphaVideoSource {
  /// Supported media input alternatives.
  using MediaInput = std::variant<
      RawResource,
      RawAsset,
      File,
      AlphaFileReference,
      media::MediaHttpSource,
      AlphaPlayerPackageSource>;

  /// Underlying media file, stream URL, packaged resource, or AlphaPlayer package descriptor.
  MediaInput input = RawAsset{};
  /// Partition arrangement; Auto probes embedded `vapc` metadata and falls back to AlphaLeftRgbRight.
  AlphaPacking packing = AlphaPacking::Auto;
  /// Explicit RGB and alpha regions; required when `packing == AlphaPacking::Custom`.
  std::optional<AlphaRegionLayout> custom_layout{};
  /// Color premultiplication convention of the RGB partition.
  AlphaColorMode color_mode = AlphaColorMode::Straight;
  /// Optional normalized alpha floor in `[0, 1)`. Pixels with extracted alpha `<= alpha_cutoff` snap to `(0, 0, 0, 0)`
  /// to suppress H.264/HEVC compression haze in fully transparent areas. Defaults to `0.0F` (exact pass-through).
  float alpha_cutoff = 0.0F;
  /// Optional out-of-band Tencent VAP `vapc` or ByteDance `config.json` JSON text (takes precedence over file probing).
  std::optional<std::string> metadata_json{};

  /// @brief Creates a source from a local MP4 file.
  /// @param file Local MP4 file path retained without immediately opening it.
  /// @param packing Partition layout mode (defaults to Auto).
  /// @param color_mode Straight or premultiplied RGB convention.
  /// @return A configured AlphaVideoSource.
  static AlphaVideoSource FromFile(
      File file,
      AlphaPacking packing = AlphaPacking::Auto,
      AlphaColorMode color_mode = AlphaColorMode::Straight);

  /// @brief Creates a source from a local MP4 file with explicit RGB and alpha rectangles.
  /// @param file Local MP4 file path.
  /// @param custom_layout Explicit RGB/alpha region rectangles; sets `packing` to AlphaPacking::Custom.
  /// @param color_mode Straight or premultiplied RGB convention.
  /// @return A configured AlphaVideoSource.
  static AlphaVideoSource FromFile(
      File file,
      AlphaRegionLayout custom_layout,
      AlphaColorMode color_mode = AlphaColorMode::Straight);

  /// @brief Creates a source from a provider-granted FileReference (such as FilePicker or browser file handles).
  /// @param reference Retained file reference capability.
  /// @param packing Partition layout mode (defaults to Auto).
  /// @param color_mode Straight or premultiplied RGB convention.
  /// @return A configured AlphaVideoSource.
  static AlphaVideoSource FromFileReference(
      FileReference reference,
      AlphaPacking packing = AlphaPacking::Auto,
      AlphaColorMode color_mode = AlphaColorMode::Straight);

  /// @brief Creates a source from an HTTP(S) media location.
  /// @param http_source Absolute HTTP/HTTPS URL and optional headers, cache key, and MIME hint.
  /// @param packing Partition layout mode (defaults to Auto).
  /// @param color_mode Straight or premultiplied RGB convention.
  /// @return A configured AlphaVideoSource.
  static AlphaVideoSource FromHttp(
      media::MediaHttpSource http_source,
      AlphaPacking packing = AlphaPacking::Auto,
      AlphaColorMode color_mode = AlphaColorMode::Straight);

  /// @brief Creates a source from a packaged HuxerUI RawResource key (staged automatically on native platforms).
  /// @param resource Packaged resource identifier resolved in the active HuxerUI resource context.
  /// @param packing Partition layout mode (defaults to Auto).
  /// @param color_mode Straight or premultiplied RGB convention.
  /// @return A configured AlphaVideoSource.
  static AlphaVideoSource FromResource(
      RawResource resource,
      AlphaPacking packing = AlphaPacking::Auto,
      AlphaColorMode color_mode = AlphaColorMode::Straight);

  /// @brief Creates a source from an owned RawAsset payload (staged automatically on native platforms).
  /// @param asset Raw encoded MP4 bytes. Keep the RawAsset identity stable across recompositions to avoid reloads.
  /// @param packing Partition layout mode (defaults to Auto).
  /// @param color_mode Straight or premultiplied RGB convention.
  /// @return A configured AlphaVideoSource.
  static AlphaVideoSource FromAsset(
      RawAsset asset,
      AlphaPacking packing = AlphaPacking::Auto,
      AlphaColorMode color_mode = AlphaColorMode::Straight);

  /// @brief Creates a source from a ByteDance AlphaPlayer `config.json` manifest or bundle directory.
  /// @param config_or_directory Path to `config.json` or its parent directory containing MP4 files.
  /// @param orientation Orientation preference used when both `portrait` and `landscape` tracks exist.
  /// @param color_mode Straight or premultiplied RGB convention.
  /// @return A configured AlphaVideoSource with `packing = AlphaPacking::Auto`.
  static AlphaVideoSource FromAlphaPlayerPackage(
      File config_or_directory,
      AlphaOrientationPreference orientation = AlphaOrientationPreference::Auto,
      AlphaColorMode color_mode = AlphaColorMode::Straight);

  bool operator==(const AlphaVideoSource&) const = default;
};

// ============================================================================
// Lifecycle Status, Metadata, Errors, Events & Subscriptions
// ============================================================================

/// @brief Published lifecycle phase of an AlphaVideoController.
enum class AlphaVideoPhase {
  /// No source is prepared; this is the initial state and the state after Clear() or Close().
  Empty,
  /// Source metadata is being parsed or the underlying media pipeline is preparing the first transparent frame.
  Preparing,
  /// The first transparent frame has been composited and is ready to play.
  Ready,
  /// Playback is actively advancing.
  Playing,
  /// Playback is paused while retaining the current timeline position and composited frame.
  Paused,
  /// Finite playback completed its requested number of passes naturally.
  Ended,
  /// A fatal source, metadata, decode, or GPU composite error stopped the current source.
  Failed,
};

/// @brief Portable failure category and diagnostics for alpha-video operations.
///
/// Inspect `stage` and `media_code` for programmatic decisions; `message` is human-readable diagnostic text and not a
/// stable machine identifier.
struct AlphaVideoError {
  /// @brief Pipeline stage where the failure originated.
  enum class Stage {
    /// Input staging, resource resolution, or file access failed.
    Source,
    /// `config.json` or `vapc` metadata parsing or layout validation failed.
    Metadata,
    /// Underlying `Lib-Media` demuxing or hardware/software decoding failed.
    Decode,
    /// GPU or software RGB+Alpha compositing or ExternalTexture publication failed.
    Composite,
  };

  /// Pipeline stage that reported the error.
  Stage stage = Stage::Decode;
  /// Underlying `Lib-Media` error category when the error originated from `Lib-Media`.
  std::optional<media::MediaErrorCode> media_code{};
  /// Human-readable diagnostic message; do not parse as a stable identifier.
  std::string message;
  /// True when the current source transitioned to AlphaVideoPhase::Failed.
  bool fatal = true;

  bool operator==(const AlphaVideoError&) const = default;
};

/// @brief Resolved metadata describing the active alpha-video asset once its first frame has been composited.
struct AlphaVideoMetadata {
  /// Composited transparent output dimensions in physical pixels.
  Size output_size{};
  /// Underlying packed video frame dimensions in physical pixels.
  Size coded_video_size{};
  /// Resolved RGB and alpha regions in normalized `[0, 1]` top-left coordinates.
  AlphaRegionLayout resolved_layout{};
  /// Finite media duration reported by the player backend, when known.
  std::optional<media::MediaTime> duration{};
  /// Declared source frame rate from `vapc` or `config.json` metadata, when present.
  std::optional<double> fps{};
  /// True when the active source reports an audio track.
  bool has_audio = false;
  /// True when a parsed VAP `vapc` box declares `isVapx == 1` dynamic fusion layers (not rendered in MVP).
  bool has_vapx_fusion = false;
  /// Suggested ByteDance AlphaPlayer `align` code (`0..10`) when loaded from `config.json`.
  std::optional<int> suggested_align{};

  bool operator==(const AlphaVideoMetadata&) const = default;
};

/// @brief Low-frequency observable snapshot of an AlphaVideoController.
///
/// Intentionally excludes per-frame playback position updates so composables observing Status() never recompose on
/// every video frame. Query AlphaVideoController::EstimatedPosition() when displaying a progress indicator.
struct AlphaVideoStatus {
  /// Current playback lifecycle phase.
  AlphaVideoPhase phase = AlphaVideoPhase::Empty;
  /// True once the first composited transparent frame has been published to OutputTexture().
  bool first_frame_rendered = false;
  /// Parsed and resolved metadata for the current source once available.
  std::optional<AlphaVideoMetadata> metadata{};
  /// Number of completed playback passes during the current Play() run.
  std::uint32_t completed_passes = 0;
  /// Requested total passes; zero indicates infinite looping.
  std::uint32_t target_iterations = 1;
  /// True when infinite looping is active (`target_iterations == 0`).
  bool looping = false;
  /// Current mute preference; defaults to true so decorative overlays do not steal audio focus or fail Web autoplay.
  bool muted = true;
  /// Normalized audio output volume in `[0, 1]`.
  double volume = 1.0;
  /// Requested playback speed multiplier in `(0, 4.0]`.
  double playback_rate = 1.0;
  /// Retained fatal error when `phase == AlphaVideoPhase::Failed`.
  std::optional<AlphaVideoError> error{};

  bool operator==(const AlphaVideoStatus&) const = default;
};

/// @brief Typed event keys emitted by AlphaVideo() and AlphaVideoView().
///
/// Bind handlers using `.On<AlphaVideoEvents::Completed>(handler)` on the returned View. Handlers execute on the
/// owning UI thread; references passed to handlers are borrowed for the duration of the callback.
struct AlphaVideoEvents {
  /// Emitted once per prepared source after its first composited transparent frame has been published.
  struct FirstFrame : Event<void(const AlphaVideoMetadata&)> {};

  /// Emitted once after a finite playback run completes its final pass. Not emitted for infinite looping.
  struct Completed : Event<void()> {};

  /// Emitted after each completed pass during finite or infinite playback (1-based completed pass count).
  struct LoopEnded : Event<void(std::uint32_t)> {};

  /// Emitted when source staging, metadata parsing, decoding, or compositing reports an error.
  struct Failed : Event<void(const AlphaVideoError&)> {};
};

/// @brief Move-only RAII subscription handle returned by controller and queue Subscribe*() methods.
///
/// Destroying or canceling the token unregisters its callback immediately on the owning UI thread. Calling Cancel()
/// repeatedly or from within the callback itself is safe.
class AlphaVideoSubscription final {
public:
  AlphaVideoSubscription() noexcept = default;
  AlphaVideoSubscription(const AlphaVideoSubscription&) = delete;

  /// @brief Transfers ownership of the registration, leaving `other` inactive.
  AlphaVideoSubscription(AlphaVideoSubscription&& other) noexcept : cancel_(std::exchange(other.cancel_, {})) {}

  AlphaVideoSubscription& operator=(const AlphaVideoSubscription&) = delete;

  /// @brief Cancels any active registration on this handle and takes ownership of `other`.
  AlphaVideoSubscription& operator=(AlphaVideoSubscription&& other) noexcept {
    if (this != &other) {
      Cancel();
      cancel_ = std::exchange(other.cancel_, {});
    }
    return *this;
  }

  /// @brief Automatically cancels any active registration.
  ~AlphaVideoSubscription() { Cancel(); }

  /// @brief Unregisters the callback immediately; subsequent calls are safe no-ops.
  void Cancel() noexcept {
    if (auto cancel = std::exchange(cancel_, {})) {
      cancel();
    }
  }

  /// @brief Reports whether this handle still holds an active registration.
  /// @return True if active; false if default-constructed, moved-from, or already canceled.
  bool IsActive() const noexcept { return static_cast<bool>(cancel_); }

private:
  explicit AlphaVideoSubscription(std::function<void()> cancel) noexcept : cancel_(std::move(cancel)) {}

  std::function<void()> cancel_;
  friend class AlphaVideoController;
  friend class AlphaVideoQueue;
};

// ============================================================================
// Application Installation
// ============================================================================

/// @brief Installs Lib-AlphaVideo's platform GPU compositor factory and resource staging service.
///
/// Add this hook alongside `huxerui::media::Install` in `AppOptions::application_hooks` once per application before
/// creating controllers, queues, or composing alpha-video views.
/// @param context Application installation context supplied by HuxerUI; it is not retained.
/// @throws std::logic_error If `Install()` has already been registered on this application context.
/// @code{.cpp}
/// const Application application{
///     App,
///     {
///         .application_hooks = {
///             media::Install,
///             alphavideo::Install,
///         },
///     },
/// };
/// @endcode
void Install(ApplicationContext& context);

// ============================================================================
// Controller
// ============================================================================

/// @brief Construction options for an AlphaVideoController.
/// @see AlphaVideoController::Create(), UseAlphaVideoController()
struct AlphaVideoControllerOptions {
  /// Buffering profile forwarded to the underlying `Lib-Media` player. Defaults to FastStart for low first-frame latency.
  media::MediaBufferProfile buffer_profile = media::MediaBufferProfile::FastStart;
  /// Audio-focus policy forwarded to `Lib-Media`. Defaults to NeverFocus so short effects do not interrupt background audio.
  media::MediaAudioPolicy audio_policy = media::MediaAudioPolicy::NeverFocus;
  /// Optional disk cache shared with `Lib-Media` prefetching for HTTP(S) alpha videos.
  std::optional<media::MediaCache> cache{};
  /// Initial mute preference applied to the underlying player.
  bool initial_muted = true;
  /// When false (default), natural completion clears OutputTexture() to transparent; when true, holds the final frame.
  bool keep_last_frame_on_end = false;

  bool operator==(const AlphaVideoControllerOptions&) const = default;
};

/// @brief First-class UI-thread controller owning a reusable `Lib-Media` player and platform GPU alpha compositor.
///
/// Thread affinity: all methods must be called on the owning HuxerUI application UI thread; calling from another
/// thread throws `std::logic_error`. Calling control methods on a default-constructed or closed handle safely returns
/// `false` (or default status / empty texture); calling Subscribe*() on an empty handle throws `std::logic_error`.
///
/// Frames arrive via `ExternalTexture::SubscribeFrameAvailable()` with zero VSync polling and zero per-frame UI
/// recomposition. A controller may prepare and composite frames offscreen before any AlphaVideoView mounts, and a
/// single controller may be shared across multiple AlphaVideoView instances simultaneously.
///
/// @code{.cpp}
/// auto controller = UseAlphaVideoController();
/// // Inside an event callback:
/// if (controller.Prepare(AlphaVideoSource::FromFile(gift_mp4))) {
///   controller.Play(1);
/// }
/// return AlphaVideoView(controller);
/// @endcode
/// @see UseAlphaVideoController(), AlphaVideoView(), AlphaVideoQueue
class AlphaVideoController final {
public:
  AlphaVideoController() noexcept = default;
  AlphaVideoController(const AlphaVideoController&) noexcept = default;
  AlphaVideoController(AlphaVideoController&&) noexcept = default;
  AlphaVideoController& operator=(const AlphaVideoController&) noexcept = default;
  AlphaVideoController& operator=(AlphaVideoController&&) noexcept = default;
  ~AlphaVideoController() = default;

  /// @brief Creates a standalone UI-thread controller outside composition (for prewarming, queues, or cross-route reuse).
  /// @param options Buffering, audio-focus, cache, mute, and end-frame retention options.
  /// @return An open AlphaVideoController handle; call Close() when permanently done.
  /// @throws std::logic_error If called outside a live application UI thread or without Install().
  static AlphaVideoController Create(AlphaVideoControllerOptions options = {});

  /// @brief Reports whether this handle references an open controller session.
  /// @return True while open; false for a default-constructed handle or after Close().
  bool IsOpen() const noexcept;

  /// @brief Permanently releases the underlying player, frame subscriptions, and GPU compositor resources.
  ///
  /// Repeated calls and calls on empty handles are safe no-ops. A closed controller cannot be reopened.
  void Close() const noexcept;

  /// @brief Reads the latest low-frequency status snapshot.
  ///
  /// When called during composition, subscribes the active composable scope only to status transitions (never per frame).
  /// @return The current status snapshot, or a default Empty status for an empty/closed handle.
  /// @throws std::logic_error If called from a non-UI thread.
  AlphaVideoStatus Status() const;

  /// @brief Estimates the current playback position on the media timeline without subscribing the composition scope.
  /// @return Current playback position, or zero when empty or closed.
  /// @throws std::logic_error If called from a non-UI thread.
  media::MediaTime EstimatedPosition() const;

  /// @brief Returns the premultiplied-alpha ExternalTexture carrying composited frames.
  ///
  /// When called during composition, subscribes the active composable scope only when the texture identity changes
  /// (for example on first frame, resolution change, or clear), never on ordinary per-frame content updates.
  /// @return Retained output texture, or nullptr before the first composited frame or after Clear() / Stop(true).
  /// @throws std::logic_error If called from a non-UI thread.
  std::shared_ptr<ExternalTexture> OutputTexture() const;

  /// @brief Prepares a new source and composites its first transparent frame without starting playback.
  ///
  /// Reuses the underlying `Lib-Media` player and GPU compositor to avoid decoder teardown stutter between effects.
  /// @param source Packed alpha-video source or AlphaPlayer package.
  /// @return True if preparation began; false if the controller is closed or immediate source/metadata resolution failed
  /// (in which case Status().phase transitions to AlphaVideoPhase::Failed and error subscribers are notified).
  /// @throws std::logic_error If called from a non-UI thread.
  bool Prepare(AlphaVideoSource source) const;

  /// @brief Starts or resumes playback of the prepared source for `iterations` total passes.
  ///
  /// Calling Play() while in AlphaVideoPhase::Preparing records playback intent and starts automatically once ready.
  /// Calling Play() after AlphaVideoPhase::Ended rewinds to zero and starts a fresh run.
  /// @param iterations Total passes including the first; pass `0` for infinite looping.
  /// @return True if accepted; false if closed, empty, or failed.
  /// @throws std::logic_error If called from a non-UI thread.
  bool Play(std::uint32_t iterations = 1) const;

  /// @brief Pauses playback while retaining the current composited frame and timeline position.
  /// @return True if accepted; false if closed, empty, or failed.
  /// @throws std::logic_error If called from a non-UI thread.
  bool Pause() const;

  /// @brief Stops playback and optionally clears the visible output texture back to transparent.
  /// @param clear_frame When true (default), clears OutputTexture() to nullptr; when false, keeps the last frame.
  /// @return True if accepted; false if closed.
  /// @throws std::logic_error If called from a non-UI thread.
  bool Stop(bool clear_frame = true) const;

  /// @brief Releases the active source and returns to AlphaVideoPhase::Empty while keeping the engine warm for reuse.
  /// @return True if accepted; false if closed.
  /// @throws std::logic_error If called from a non-UI thread.
  bool Clear() const;

  /// @brief Seeks the active source to `position`.
  ///
  /// The decoded frame produced by the seek is composited automatically via SubscribeFrameAvailable(), even while paused.
  /// @param position Target media timestamp; must be finite and nonnegative.
  /// @param mode Platform seek accuracy preference.
  /// @return True if forwarded to the player; false if closed, empty, preparing, or failed.
  /// @throws std::invalid_argument If `position` is non-finite or negative.
  /// @throws std::logic_error If called from a non-UI thread.
  bool SeekTo(media::MediaTime position, media::MediaSeekMode mode = media::MediaSeekMode::Default) const;

  /// @brief Updates audio mute preference; preserved across subsequent Prepare() calls.
  /// @param muted True to silence audio output.
  /// @return True if accepted; false if closed.
  /// @throws std::logic_error If called from a non-UI thread.
  bool SetMuted(bool muted) const;

  /// @brief Updates normalized audio output volume; preserved across subsequent Prepare() calls.
  /// @param volume Finite volume multiplier in `[0.0, 1.0]`.
  /// @return True if accepted; false if closed.
  /// @throws std::invalid_argument If `volume` is non-finite or outside `[0.0, 1.0]`.
  /// @throws std::logic_error If called from a non-UI thread.
  bool SetVolume(double volume) const;

  /// @brief Updates playback speed multiplier; preserved across subsequent Prepare() calls.
  /// @param rate Finite speed multiplier in `(0.0, 4.0]`.
  /// @return True if accepted; false if closed.
  /// @throws std::invalid_argument If `rate` is non-finite or outside `(0.0, 4.0]`.
  /// @throws std::logic_error If called from a non-UI thread.
  bool SetPlaybackRate(double rate) const;

  /// @brief Updates whether natural completion retains the last composited frame instead of clearing to transparent.
  /// @param keep_last_frame True to retain the final frame on completion; false to clear OutputTexture().
  /// @return True if accepted; false if closed.
  /// @throws std::logic_error If called from a non-UI thread.
  bool SetKeepLastFrameOnEnd(bool keep_last_frame) const;

  /// @brief Supplies a viewport dimension hint used by `AlphaOrientationPreference::Auto` when parsing `config.json`.
  ///
  /// AlphaVideoView updates this automatically when its layout bounds change; custom Texture hosts may call it directly.
  /// @param viewport_size Non-empty logical host viewport dimensions (non-positive values are ignored).
  /// @throws std::logic_error If called from a non-UI thread.
  void SetOrientationHint(Size viewport_size) const;

  /// @brief Imperatively subscribes to low-frequency AlphaVideoStatus changes on the UI thread.
  /// @param handler Non-empty callback receiving a borrowed status reference.
  /// @return An RAII subscription token; destroy or Cancel() to unregister.
  /// @throws std::invalid_argument If `handler` is empty.
  /// @throws std::logic_error If this handle is empty or called from a non-UI thread.
  AlphaVideoSubscription SubscribeStatus(std::function<void(const AlphaVideoStatus&)> handler) const;

  /// @brief Imperatively subscribes to first composited transparent frame notifications on the UI thread.
  /// @param handler Non-empty callback receiving a borrowed AlphaVideoMetadata reference.
  /// @return An RAII subscription token; destroy or Cancel() to unregister.
  /// @throws std::invalid_argument If `handler` is empty.
  /// @throws std::logic_error If this handle is empty or called from a non-UI thread.
  AlphaVideoSubscription SubscribeFirstFrame(std::function<void(const AlphaVideoMetadata&)> handler) const;

  /// @brief Imperatively subscribes to natural completion of finite playback runs on the UI thread.
  /// @param handler Non-empty callback invoked once after the final pass finishes.
  /// @return An RAII subscription token; destroy or Cancel() to unregister.
  /// @throws std::invalid_argument If `handler` is empty.
  /// @throws std::logic_error If this handle is empty or called from a non-UI thread.
  AlphaVideoSubscription SubscribeCompleted(std::function<void()> handler) const;

  /// @brief Imperatively subscribes to per-pass loop completion notifications on the UI thread.
  /// @param handler Non-empty callback receiving the 1-based completed pass count.
  /// @return An RAII subscription token; destroy or Cancel() to unregister.
  /// @throws std::invalid_argument If `handler` is empty.
  /// @throws std::logic_error If this handle is empty or called from a non-UI thread.
  AlphaVideoSubscription SubscribeLoopEnded(std::function<void(std::uint32_t)> handler) const;

  /// @brief Imperatively subscribes to playback and compositing error notifications on the UI thread.
  /// @param handler Non-empty callback receiving a borrowed AlphaVideoError reference.
  /// @return An RAII subscription token; destroy or Cancel() to unregister.
  /// @throws std::invalid_argument If `handler` is empty.
  /// @throws std::logic_error If this handle is empty or called from a non-UI thread.
  AlphaVideoSubscription SubscribeError(std::function<void(const AlphaVideoError&)> handler) const;

  bool operator==(const AlphaVideoController&) const = default;

private:
  class Impl;
  explicit AlphaVideoController(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

  std::shared_ptr<Impl> impl_;
  friend struct detail::ControllerAccess;
  friend AlphaVideoController UseAlphaVideoController(
      AlphaVideoControllerOptions options,
      const std::source_location& location);
};

/// @brief Declares and retains an open AlphaVideoController scoped to the current HuxerUI composable.
///
/// The returned controller is immediately open during composition and automatically closes when the owning composable
/// unmounts. Call only from a composable function after registering `media::Install` and `alphavideo::Install`.
/// @param options Initial buffering, audio-focus, cache, mute, and end-frame retention options.
/// @param location Call-site identity captured automatically for composition slot retention.
/// @return An open, scope-bound AlphaVideoController handle.
/// @throws std::logic_error If called outside composition or without Install().
AlphaVideoController UseAlphaVideoController(
    AlphaVideoControllerOptions options = {},
    const std::source_location& location = std::source_location::current());

// ============================================================================
// Declarative & Controller Views
// ============================================================================

/// @brief Pure presentation options controlling fitting, alignment, clipping, hit-testing, and window lifecycle.
/// @see AlphaVideoView(), AlphaVideo()
struct AlphaVideoViewOptions {
  /// Scaling policy applied to the composited transparent output frame.
  AlphaScaleMode scale_mode = AlphaScaleMode::Contain;
  /// Horizontal placement when aspect ratio differs from view bounds; `HorizontalAlignment::Stretch` is invalid.
  HorizontalAlignment horizontal_alignment = HorizontalAlignment::Center;
  /// Vertical placement when aspect ratio differs from view bounds; `VerticalAlignment::Stretch` is invalid.
  VerticalAlignment vertical_alignment = VerticalAlignment::Center;
  /// Pointer hit-testing policy; defaults to PassThrough so overlays do not block clicks or scrolling underneath.
  AlphaHitTestMode hit_test = AlphaHitTestMode::PassThrough;
  /// Clips rendered output to view bounds when Cover, FitWidth, FitHeight, or None overflows.
  bool clip_to_bounds = true;
  /// Automatically pauses playback when the host window enters Background and resumes + recomposites on foreground return.
  bool pause_in_background = true;
  /// When true, suspends automatic playback while HuxerUI's `ThemeSpec::motion.reduced_motion` setting is active.
  bool honor_reduced_motion = false;

  /// @brief Maps a ByteDance AlphaPlayer `ScaleType` / `align` integer (`0..10`) to equivalent view options.
  ///
  /// Mapping: 0=Fill, 1=Contain(Center), 2=Cover(Center), 3=FitWidth(Top/Start), 4=FitWidth(Bottom/End),
  /// 5=FitHeight(Start), 6=FitHeight(End), 7=Contain(Top/Start), 8=Contain(Bottom/End),
  /// 9=Contain(Start), 10=Contain(End). Unknown codes fall back to Fill.
  /// @param align ByteDance AlphaPlayer `align` code.
  /// @return Equivalent AlphaVideoViewOptions with PassThrough hit-testing preserved.
  static AlphaVideoViewOptions FromAlphaPlayerAlign(int align) noexcept;

  bool operator==(const AlphaVideoViewOptions&) const = default;
};

/// @brief Controlled playback parameters for the declarative AlphaVideo() component.
/// @see AlphaVideo()
struct AlphaVideoPlayback {
  /// True to play as soon as the source is ready; false to hold paused.
  bool playing = true;
  /// Total playback passes including the first; zero repeats indefinitely.
  std::uint32_t iterations = 1;
  /// Finite playback speed multiplier in `(0.0, 4.0]`.
  double playback_rate = 1.0;
  /// Silences audio output when true.
  bool muted = true;
  /// Finite normalized audio output volume in `[0.0, 1.0]`.
  double volume = 1.0;
  /// Change this value to rewind to position zero and restart the loaded source without reloading decoders.
  std::uint64_t restart_token = 0;
  /// When false, hides the output back to transparent upon completion; when true, retains the final frame.
  bool keep_last_frame_on_end = false;

  bool operator==(const AlphaVideoPlayback&) const = default;
};

/// @brief Composes a transparent alpha-video surface bound to an existing AlphaVideoController.
///
/// Remains completely transparent before the first composited frame arrives, defaults to pointer click-through
/// (`AlphaHitTestMode::PassThrough`), and never recomposes on per-frame texture updates. Multiple views may observe
/// the same controller concurrently with independent scaling and alignment options. Attach `.On<AlphaVideoEvents::*>()`
/// to observe lifecycle events on the owning UI thread.
///
/// @param controller Active controller whose composited OutputTexture() is displayed.
/// @param options Fitting, alignment, clipping, hit-testing, and background lifecycle options.
/// @return A View rendering the controller's transparent video output.
/// @throws std::invalid_argument If `horizontal_alignment` or `vertical_alignment` is Stretch.
/// @see AlphaVideo(), UseAlphaVideoController()
View AlphaVideoView(AlphaVideoController controller, AlphaVideoViewOptions options = {});

/// @brief Composes a self-contained transparent alpha-video component driven by controlled declarative state.
///
/// Source identity follows `AlphaVideoSource` value equality: recomposing with an equal source preserves playback
/// without reloading, changing `playback.restart_token` rewinds and restarts in place, and changing `source` reloads
/// seamlessly on the reused controller. Attach `.On<AlphaVideoEvents::FirstFrame>()`, `.On<AlphaVideoEvents::Completed>()`,
/// `.On<AlphaVideoEvents::LoopEnded>()`, or `.On<AlphaVideoEvents::Failed>()` to handle lifecycle events.
///
/// @param source Packed alpha-video source or AlphaPlayer package.
/// @param playback Controlled playback flags, iteration count, speed, volume, and restart token.
/// @param view_options Fitting, alignment, clipping, hit-testing, and background lifecycle options.
/// @return A View owning its internal controller lifetime and transparent surface.
/// @throws std::invalid_argument If `playback.volume`, `playback.playback_rate`, or view alignments are out of range.
/// @throws std::logic_error If `Install()` was not registered or called outside composition.
/// @see AlphaVideoView(), AlphaVideoEvents
View AlphaVideo(
    AlphaVideoSource source,
    AlphaVideoPlayback playback = {},
    AlphaVideoViewOptions view_options = {});

// ============================================================================
// Effect Queue
// ============================================================================

/// @brief Policy applied when AlphaVideoQueue::Enqueue() is called while the pending queue is at `max_queue_size`.
enum class QueueOverflowPolicy {
  /// Rejects the newly submitted item and returns false.
  DropNewest,
  /// Evicts the oldest item among the lowest-priority pending entries to make room for the new item.
  DropOldest,
  /// Evicts the oldest lowest-priority pending item only if the new item has strictly higher priority; otherwise drops it.
  DropLowestPriority,
};

/// @brief One queued alpha-video effect request (such as a live-room gift or celebratory badge animation).
/// @see AlphaVideoQueue::Enqueue()
struct AlphaVideoQueueItem {
  /// Optional caller-defined identifier reported in status snapshots and queue lifecycle callbacks.
  std::string id;
  /// Alpha-video input source.
  AlphaVideoSource source;
  /// Scheduling priority: higher values play earlier; equal priorities preserve FIFO insertion order.
  int priority = 0;
  /// Number of playback passes for this item; must be `>= 1` (infinite loops are disallowed in serial queues).
  std::uint32_t iterations = 1;
  /// Optional per-item view presentation override applied while this item is active in AlphaVideoQueueView().
  std::optional<AlphaVideoViewOptions> view_options{};

  bool operator==(const AlphaVideoQueueItem&) const = default;
};

/// @brief Configuration for creating an AlphaVideoQueue.
/// @see AlphaVideoQueue::Create(), UseAlphaVideoQueue()
struct AlphaVideoQueueOptions {
  /// Maximum number of waiting (not yet active) items held in the queue; must be `>= 1`.
  std::size_t max_queue_size = 32;
  /// Overflow eviction strategy applied once the pending queue reaches `max_queue_size`.
  QueueOverflowPolicy overflow_policy = QueueOverflowPolicy::DropOldest;
  /// Allocates a second warm AlphaVideoController that prewarms the next queued item offscreen for zero-flash handoff.
  bool enable_prewarm_slot = true;
  /// Options applied to each pooled AlphaVideoController slot.
  AlphaVideoControllerOptions controller_options{};

  bool operator==(const AlphaVideoQueueOptions&) const = default;
};

/// @brief Low-frequency observable snapshot of an AlphaVideoQueue.
struct AlphaVideoQueueStatus {
  /// True while an item is preparing or actively playing in the foreground slot.
  bool is_playing = false;
  /// Identifier of the currently active item, or empty when idle.
  std::string active_item_id;
  /// Number of items waiting in the pending queue (excluding the active item).
  std::size_t pending_count = 0;
  /// Cumulative number of items dropped due to overflow since queue creation.
  std::uint64_t dropped_count = 0;

  bool operator==(const AlphaVideoQueueStatus&) const = default;
};

/// @brief Priority-ordered serial effect queue backed by 1 or 2 reused AlphaVideoController slots.
///
/// Reuses underlying players and GPU compositors across rapid gift/effect streams and optionally uses
/// `ExternalTexture::SubscribeFrameAvailable()` on a standby slot to composite the next item's first transparent
/// frame offscreen before swapping it into view atomically.
///
/// Thread affinity: all methods must be called on the owning application UI thread.
///
/// @code{.cpp}
/// auto queue = UseAlphaVideoQueue({.enable_prewarm_slot = true});
/// // On incoming gift event:
/// queue.Enqueue({.id = "rocket-42", .source = AlphaVideoSource::FromFile(rocket_mp4), .priority = 10});
/// return AlphaVideoQueueView(queue);
/// @endcode
/// @see UseAlphaVideoQueue(), AlphaVideoQueueView()
class AlphaVideoQueue final {
public:
  AlphaVideoQueue() noexcept = default;
  AlphaVideoQueue(const AlphaVideoQueue&) noexcept = default;
  AlphaVideoQueue(AlphaVideoQueue&&) noexcept = default;
  AlphaVideoQueue& operator=(const AlphaVideoQueue&) noexcept = default;
  AlphaVideoQueue& operator=(AlphaVideoQueue&&) noexcept = default;
  ~AlphaVideoQueue() = default;

  /// @brief Creates a standalone UI-thread effect queue outside composition.
  /// @param options Capacity, overflow policy, dual-slot prewarm toggle, and controller options.
  /// @return An open AlphaVideoQueue handle; call Close() when permanently done.
  /// @throws std::invalid_argument If `options.max_queue_size == 0`.
  /// @throws std::logic_error If called outside a live application UI thread or without Install().
  static AlphaVideoQueue Create(AlphaVideoQueueOptions options = {});

  /// @brief Reports whether this handle references an open queue.
  /// @return True while open; false for a default-constructed handle or after Close().
  bool IsOpen() const noexcept;

  /// @brief Stops active playback, clears all pending items, and permanently closes internal controller slots.
  void Close() const noexcept;

  /// @brief Enqueues an effect item according to priority and overflow policy.
  /// @param item Effect descriptor with `iterations >= 1`.
  /// @return True if started immediately or accepted into pending storage; false if closed or dropped by overflow policy.
  /// @throws std::invalid_argument If `item.iterations == 0`.
  /// @throws std::logic_error If called from a non-UI thread.
  bool Enqueue(AlphaVideoQueueItem item) const;

  /// @brief Immediately skips the active item and advances to the highest-priority pending item, if any.
  /// @return True if an active item was skipped; false if closed or idle.
  /// @throws std::logic_error If called from a non-UI thread.
  bool SkipCurrent() const;

  /// @brief Discards all waiting items without interrupting the currently playing item.
  /// @throws std::logic_error If called from a non-UI thread.
  void ClearPending() const;

  /// @brief Stops active playback, clears all pending items, and resets output to transparent while keeping the queue open.
  /// @throws std::logic_error If called from a non-UI thread.
  void StopAll() const;

  /// @brief Reads the low-frequency observable queue snapshot.
  /// @return Current queue status, or an idle snapshot for an empty/closed handle.
  /// @throws std::logic_error If called from a non-UI thread.
  AlphaVideoQueueStatus Status() const;

  /// @brief Returns the currently active AlphaVideoController (updates atomically when dual-slot handoff swaps slots).
  /// @return Active slot controller, or an empty controller when closed.
  /// @throws std::logic_error If called from a non-UI thread.
  AlphaVideoController ActiveController() const;

  /// @brief Returns the active item's per-item view options override, if any.
  /// @return Active view options override, or std::nullopt when idle or when the active item specified no override.
  /// @throws std::logic_error If called from a non-UI thread.
  std::optional<AlphaVideoViewOptions> ActiveViewOptions() const;

  /// @brief Subscribes to item start notifications on the UI thread.
  /// @param handler Non-empty callback receiving the started item's identifier.
  /// @return An RAII subscription token.
  /// @throws std::invalid_argument If `handler` is empty.
  /// @throws std::logic_error If this handle is empty or called from a non-UI thread.
  AlphaVideoSubscription SubscribeItemStarted(std::function<void(const std::string&)> handler) const;

  /// @brief Subscribes to item natural-completion notifications on the UI thread.
  /// @param handler Non-empty callback receiving the completed item's identifier.
  /// @return An RAII subscription token.
  /// @throws std::invalid_argument If `handler` is empty.
  /// @throws std::logic_error If this handle is empty or called from a non-UI thread.
  AlphaVideoSubscription SubscribeItemCompleted(std::function<void(const std::string&)> handler) const;

  /// @brief Subscribes to per-item error notifications on the UI thread (failed items automatically advance the queue).
  /// @param handler Non-empty callback receiving the failed item's identifier and AlphaVideoError.
  /// @return An RAII subscription token.
  /// @throws std::invalid_argument If `handler` is empty.
  /// @throws std::logic_error If this handle is empty or called from a non-UI thread.
  AlphaVideoSubscription SubscribeItemError(
      std::function<void(const std::string&, const AlphaVideoError&)> handler) const;

  /// @brief Subscribes to queue-drained notifications emitted when the active item completes and no pending items remain.
  /// @param handler Non-empty callback invoked on the UI thread.
  /// @return An RAII subscription token.
  /// @throws std::invalid_argument If `handler` is empty.
  /// @throws std::logic_error If this handle is empty or called from a non-UI thread.
  AlphaVideoSubscription SubscribeDrained(std::function<void()> handler) const;

  bool operator==(const AlphaVideoQueue&) const = default;

private:
  class Impl;
  explicit AlphaVideoQueue(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

  std::shared_ptr<Impl> impl_;
  friend struct detail::QueueAccess;
  friend AlphaVideoQueue UseAlphaVideoQueue(
      AlphaVideoQueueOptions options,
      const std::source_location& location);
};

/// @brief Declares and retains an open AlphaVideoQueue scoped to the current HuxerUI composable.
///
/// Automatically closes its internal controller slots when the owning composable unmounts.
/// @param options Capacity, overflow policy, dual-slot prewarm toggle, and controller options.
/// @param location Call-site identity captured automatically for composition slot retention.
/// @return An open, scope-bound AlphaVideoQueue handle.
/// @throws std::invalid_argument If `options.max_queue_size == 0`.
/// @throws std::logic_error If called outside composition or without Install().
AlphaVideoQueue UseAlphaVideoQueue(
    AlphaVideoQueueOptions options = {},
    const std::source_location& location = std::source_location::current());

/// @brief Composes a transparent surface rendering the active item of an AlphaVideoQueue.
///
/// Automatically swaps to prewarmed controller slots and applies per-item AlphaVideoViewOptions overrides when present.
/// @param queue Queue whose active item is displayed.
/// @param default_options Fallback presentation options used when the active item has no `view_options` override.
/// @return A View bound to the queue's active controller.
/// @throws std::invalid_argument If effective view options specify Stretch alignment.
View AlphaVideoQueueView(AlphaVideoQueue queue, AlphaVideoViewOptions default_options = {});

} // namespace huxerui::alphavideo
