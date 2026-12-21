#pragma once

#include <optional>
#include <string>

#include <huxerui/alphavideo.h>
#include "metadata/alpha_config_parser.h"

namespace huxerui::alphavideo::detail {

/// Shader-ready normalized parameters derived from layout rules and actual decoded frame pixel dimensions.
struct ResolvedCompositeParams {
  int source_width = 0;
  int source_height = 0;
  int output_width = 0;
  int output_height = 0;

  /// Top-left normalized [0, 1] RGB sampling rectangle.
  Rect rgb_uv{};
  /// Half-texel inset clamp bounds for RGB (prevents RGB<->Alpha seam bleeding).
  Point rgb_uv_min{};
  Point rgb_uv_max{};

  /// Top-left normalized [0, 1] Alpha sampling rectangle.
  Rect alpha_uv{};
  /// Half-texel inset clamp bounds for Alpha.
  Point alpha_uv_min{};
  Point alpha_uv_max{};

  AlphaColorMode color_mode = AlphaColorMode::Straight;
  float alpha_cutoff = 0.0F;

  bool operator==(const ResolvedCompositeParams&) const = default;
};

struct LayoutResolveResult {
  std::optional<ResolvedCompositeParams> params;
  std::string error;

  bool Succeeded() const noexcept { return params.has_value(); }
};

/// Validates view options (rejecting Stretch alignments).
void ValidateViewOptions(const AlphaVideoViewOptions& options);

/// Validates declarative playback parameters.
void ValidatePlaybackOptions(const AlphaVideoPlayback& playback);

/// Resolves exact normalized UV rects, half-texel clamp margins, and pixel output size for one frame.
LayoutResolveResult ResolveCompositeParams(
    int source_width,
    int source_height,
    const AlphaVideoSource& source,
    const std::optional<ParsedAlphaDescriptor>& parsed_metadata);

/// Computes the destination rectangle inside `viewport` for `content` under `options`.
Rect FitAlphaVideo(Size content, Size viewport, const AlphaVideoViewOptions& options) noexcept;

} // namespace huxerui::alphavideo::detail
