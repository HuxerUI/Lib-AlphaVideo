#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <huxerui/alphavideo.h>

namespace huxerui::alphavideo::detail {

/// Normalized metadata extracted from either Tencent VAP `vapc` JSON or ByteDance AlphaPlayer `config.json`.
struct ParsedAlphaDescriptor {
  /// Relative MP4 path when parsed from a ByteDance AlphaPlayer `config.json` entry.
  std::optional<std::string> relative_media_path{};
  /// Optional explicit RGB/Alpha pixel rectangles (present in VAP and AlphaPlayer v2).
  std::optional<AlphaRegionLayout> pixel_layout{};
  /// Fallback packing when explicit rectangles are absent (e.g. AlphaPlayer v1).
  AlphaPacking fallback_packing = AlphaPacking::AlphaLeftRgbRight;
  /// Declared coded video dimensions from metadata when present.
  std::optional<Size> declared_video_size{};
  /// Declared logical output dimensions from metadata when present.
  std::optional<Size> declared_output_size{};
  /// Declared FPS when present.
  std::optional<double> fps{};
  /// Declared AlphaPlayer `align` code (0..10) when present.
  std::optional<int> align{};
  /// True when Tencent VAP `info.isVapx == 1`.
  bool has_vapx_fusion = false;
};

struct AlphaConfigParseResult {
  std::optional<ParsedAlphaDescriptor> descriptor;
  std::string error;

  bool Succeeded() const noexcept { return descriptor.has_value(); }
};

/// Parses a Tencent VAP `vapc` JSON document (`{"info": {...}}`).
AlphaConfigParseResult ParseVapVapcJson(std::string_view json_text);

/// Parses a ByteDance AlphaPlayer `config.json` document (`{"portrait": {...}, "landscape": {...}}`).
AlphaConfigParseResult ParseAlphaPlayerConfigJson(
    std::string_view json_text,
    AlphaOrientationPreference orientation,
    Size viewport_hint = {});

/// Auto-detects whether `json_text` is a Tencent VAP `vapc` payload or a ByteDance AlphaPlayer `config.json`.
AlphaConfigParseResult ParseAnyAlphaMetadataJson(
    std::string_view json_text,
    AlphaOrientationPreference orientation = AlphaOrientationPreference::Auto,
    Size viewport_hint = {});

} // namespace huxerui::alphavideo::detail
