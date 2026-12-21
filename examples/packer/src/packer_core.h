#pragma once

/// @file
/// @brief Headless RGBA image-sequence packer producing split-channel MP4, Tencent VAP (`vapc`), and ByteDance
/// AlphaPlayer (`config.json`) assets via `HuxerUI::Media`'s hardware `VideoEncoder` and `MediaMuxer`.

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <huxerui/alphavideo.h>
#include <huxerui/bitmap.h>
#include <huxerui/file.h>

namespace huxerui::alphavideo::packer {

/// @brief Output container and metadata format produced by PackBitmapsToAlphaVideo().
enum class AlphaPackOutputFormat {
  /// Standard split-channel H.264 MP4 without embedded metadata boxes.
  SplitMp4,
  /// H.264 MP4 with an appended ISO-BMFF `vapc` JSON box compatible with Tencent VAP and Lib-AlphaVideo Auto mode.
  TencentVapMp4,
  /// Output directory containing `effect.mp4` and a ByteDance AlphaPlayer v2 `config.json` manifest.
  AlphaPlayerPackage,
};

/// @brief RGB and alpha partition arrangement used during encoding.
enum class AlphaPackLayout {
  /// Full-resolution alpha on left, RGB on right.
  AlphaLeftRgbRight,
  /// Full-resolution RGB on left, alpha on right.
  RgbLeftAlphaRight,
  /// Full-resolution alpha on top, RGB on bottom.
  AlphaTopRgbBottom,
  /// Full-resolution RGB on top, alpha on bottom.
  RgbTopAlphaBottom,
  /// Tencent VAP half-resolution layout: full-resolution RGB on left, 1/2x1/2 alpha on top-right.
  VapHalfResAlpha,
};

/// @brief Resolved pixel geometry of one packed video frame.
struct AlphaPackGeometry {
  /// Logical transparent output width in pixels (even).
  std::uint32_t output_width = 0;
  /// Logical transparent output height in pixels (even).
  std::uint32_t output_height = 0;
  /// Coded video frame width in pixels (even; multiple of 16 when padded for VAP/AlphaPlayer v2).
  std::uint32_t coded_width = 0;
  /// Coded video frame height in pixels (even; multiple of 16 when padded for VAP/AlphaPlayer v2).
  std::uint32_t coded_height = 0;
  /// RGB region in source pixels `(x, y, width, height)`.
  Rect rgb_rect{};
  /// Grayscale alpha region in source pixels `(x, y, width, height)`.
  Rect alpha_rect{};
};

/// @brief Configuration for packing an RGBA image sequence into an AlphaVideo asset.
struct AlphaPackOptions {
  /// Destination `.mp4` file path (for SplitMp4 / TencentVapMp4) or package directory path (for AlphaPlayerPackage).
  File output_path = File("output.mp4");
  /// Target output container / package format.
  AlphaPackOutputFormat format = AlphaPackOutputFormat::TencentVapMp4;
  /// Partition arrangement within the coded video frame.
  AlphaPackLayout layout = AlphaPackLayout::AlphaLeftRgbRight;
  /// Color convention written into the RGB partition.
  AlphaColorMode color_mode = AlphaColorMode::Straight;
  /// Target frame rate in frames per second (`1..120`).
  std::uint32_t fps = 30;
  /// Target H.264 average bitrate in bits per second (`0` selects an automatic resolution-scaled bitrate).
  std::uint32_t bitrate = 0;
  /// Extends opaque edge RGB into adjacent fully transparent pixels to prevent dark fringes under 4:2:0 chroma subsampling.
  bool dilate_transparent_edges = true;
  /// ByteDance AlphaPlayer `align` code (`0..10`) written into `config.json` when `format == AlphaPlayerPackage`.
  int alphaplayer_align = 1;
};

/// @brief Outcome of one PackBitmapsToAlphaVideo() run.
struct AlphaPackResult {
  /// True when encoding, muxing, and metadata generation all succeeded.
  bool succeeded = false;
  /// Human-readable error message when `succeeded` is false.
  std::string error;
  /// Path to the primary artifact (`.mp4` file, or `config.json` for AlphaPlayerPackage).
  std::optional<File> primary_output{};
  /// Path to the generated `.mp4` file.
  std::optional<File> video_output{};
  /// Ready-to-play AlphaVideoSource targeting the newly generated asset.
  std::optional<AlphaVideoSource> playback_source{};
  /// Resolved packed and logical output geometry.
  AlphaPackGeometry geometry{};
  /// Number of video frames encoded.
  std::uint32_t encoded_frames = 0;
  /// Encoded MP4 size in bytes.
  std::uint64_t mp4_bytes = 0;
};

/// @brief Compares two strings using natural numeric ordering (e.g., `frame_2.png` before `frame_10.png`).
bool NaturalLess(std::string_view lhs, std::string_view rhs) noexcept;

/// @brief Scans a local directory for `.png`, `.jpg`, and `.jpeg` files sorted in natural filename order.
/// @param directory Local directory path.
/// @param error Populated with a diagnostic string on failure.
/// @return Naturally sorted list of image Files (empty if none found or on error).
std::vector<File> ScanImageSequenceDirectory(const File& directory, std::string& error);

/// @brief Computes exact coded dimensions and RGB/alpha pixel rects for the given source frame size and pack options.
AlphaPackGeometry ComputePackGeometry(
    std::uint32_t source_width,
    std::uint32_t source_height,
    AlphaPackLayout layout,
    AlphaPackOutputFormat format) noexcept;

/// @brief Procedurally generates a smooth animated RGBA8 demo sequence (glowing rotating star with feathered alpha).
/// @param width Frame width in pixels (positive).
/// @param height Frame height in pixels (positive).
/// @param frame_count Number of frames to generate (positive).
/// @return Vector of straight-alpha RGBA8 Bitmaps ready for PackBitmapsToAlphaVideo().
std::vector<Bitmap> GenerateDemoSequence(
    std::uint32_t width = 256,
    std::uint32_t height = 256,
    std::uint32_t frame_count = 45);

/// @brief Packs and encodes an ordered RGBA8 Bitmap sequence into a split MP4, Tencent VAP MP4, or AlphaPlayer package.
///
/// Runs synchronously on the calling worker thread using `HuxerUI::Media`'s `VideoEncoder` (H.264/AVC) and `MediaMuxer`
/// (MP4 FastStart) with zero external tools required.
/// @param frames Non-empty list of RGBA8 Bitmaps; frames differing in size from frame 0 are resized to match.
/// @param options Output path, container format, partition layout, FPS, bitrate, and edge dilation settings.
/// @param on_progress Optional callback receiving `(completed_frames, total_frames)` during encoding.
/// @return AlphaPackResult containing either the generated paths + playable AlphaVideoSource or an error message.
AlphaPackResult PackBitmapsToAlphaVideo(
    const std::vector<Bitmap>& frames,
    const AlphaPackOptions& options,
    const std::function<void(std::uint32_t, std::uint32_t)>& on_progress = {});

} // namespace huxerui::alphavideo::packer
