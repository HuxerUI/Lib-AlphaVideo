#include "compositor/layout_math.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace huxerui::alphavideo::detail {

namespace {

bool IsFinitePositive(float v) noexcept {
  return std::isfinite(v) && v > 0.0F;
}

bool IsFiniteNonNegative(float v) noexcept {
  return std::isfinite(v) && v >= 0.0F;
}

void ComputeClampedBounds(Rect uv, int src_w, int src_h, Point& out_min, Point& out_max) noexcept {
  const float half_u = 0.5F / static_cast<float>(src_w);
  const float half_v = 0.5F / static_cast<float>(src_h);
  const float margin_u = std::min(half_u, uv.width * 0.5F);
  const float margin_v = std::min(half_v, uv.height * 0.5F);
  out_min = {uv.x + margin_u, uv.y + margin_v};
  out_max = {uv.x + uv.width - margin_u, uv.y + uv.height - margin_v};
}

bool NormalizeRect(
    const Rect& rect,
    bool normalized,
    float ref_w,
    float ref_h,
    Rect& out_uv,
    std::string& error) {
  if (!IsFiniteNonNegative(rect.x) || !IsFiniteNonNegative(rect.y) ||
      !IsFinitePositive(rect.width) || !IsFinitePositive(rect.height)) {
    error = "Alpha layout rectangle must have finite nonnegative origin and positive dimensions";
    return false;
  }
  if (normalized) {
    if (rect.x + rect.width > 1.0001F || rect.y + rect.height > 1.0001F) {
      error = "Normalized alpha layout rectangle exceeds [0, 1]";
      return false;
    }
    out_uv = {
        std::clamp(rect.x, 0.0F, 1.0F),
        std::clamp(rect.y, 0.0F, 1.0F),
        std::clamp(rect.width, 0.0F, 1.0F - std::clamp(rect.x, 0.0F, 1.0F)),
        std::clamp(rect.height, 0.0F, 1.0F - std::clamp(rect.y, 0.0F, 1.0F)),
    };
    return true;
  }
  if (rect.x + rect.width > ref_w + 0.5F || rect.y + rect.height > ref_h + 0.5F) {
    error = "Pixel alpha layout rectangle exceeds video dimensions";
    return false;
  }
  out_uv = {
      std::clamp(rect.x / ref_w, 0.0F, 1.0F),
      std::clamp(rect.y / ref_h, 0.0F, 1.0F),
      std::clamp(rect.width / ref_w, 0.0F, 1.0F),
      std::clamp(rect.height / ref_h, 0.0F, 1.0F),
  };
  return true;
}

float AlignAxis(float available, float extent, HorizontalAlignment alignment) noexcept {
  switch (alignment) {
  case HorizontalAlignment::Start:
    return 0.0F;
  case HorizontalAlignment::End:
    return available - extent;
  case HorizontalAlignment::Center:
  case HorizontalAlignment::Stretch:
    return (available - extent) * 0.5F;
  }
  return (available - extent) * 0.5F;
}

float AlignAxis(float available, float extent, VerticalAlignment alignment) noexcept {
  switch (alignment) {
  case VerticalAlignment::Start:
    return 0.0F;
  case VerticalAlignment::End:
    return available - extent;
  case VerticalAlignment::Center:
  case VerticalAlignment::Stretch:
    return (available - extent) * 0.5F;
  }
  return (available - extent) * 0.5F;
}

} // namespace

void ValidateViewOptions(const AlphaVideoViewOptions& options) {
  if (options.horizontal_alignment == HorizontalAlignment::Stretch ||
      options.vertical_alignment == VerticalAlignment::Stretch) {
    throw std::invalid_argument("HuxerUI AlphaVideo view alignment cannot be Stretch");
  }
}

void ValidatePlaybackOptions(const AlphaVideoPlayback& playback) {
  if (!std::isfinite(playback.playback_rate) || playback.playback_rate <= 0.0 || playback.playback_rate > 4.0) {
    throw std::invalid_argument("HuxerUI AlphaVideo playback_rate must be finite and in (0, 4]");
  }
  if (!std::isfinite(playback.volume) || playback.volume < 0.0 || playback.volume > 1.0) {
    throw std::invalid_argument("HuxerUI AlphaVideo volume must be finite and in [0, 1]");
  }
}

LayoutResolveResult ResolveCompositeParams(
    int source_width,
    int source_height,
    const AlphaVideoSource& source,
    const std::optional<ParsedAlphaDescriptor>& parsed_metadata) {
  if (source_width <= 0 || source_height <= 0) {
    return {{}, "Decoded source frame dimensions must be strictly positive"};
  }
  if (!std::isfinite(source.alpha_cutoff) || source.alpha_cutoff < 0.0F || source.alpha_cutoff >= 1.0F) {
    return {{}, "AlphaVideoSource::alpha_cutoff must be finite and in [0, 1)"};
  }

  ResolvedCompositeParams params;
  params.source_width = source_width;
  params.source_height = source_height;
  params.color_mode = source.color_mode;
  params.alpha_cutoff = source.alpha_cutoff;

  const auto apply_region_layout = [&](const AlphaRegionLayout& layout, std::optional<Size> ref_size) -> LayoutResolveResult {
    const float ref_w = (ref_size && IsFinitePositive(ref_size->width)) ? ref_size->width : static_cast<float>(source_width);
    const float ref_h = (ref_size && IsFinitePositive(ref_size->height)) ? ref_size->height : static_cast<float>(source_height);
    std::string err;
    if (!NormalizeRect(layout.rgb_rect, layout.normalized, ref_w, ref_h, params.rgb_uv, err)) {
      return {{}, err};
    }
    if (!NormalizeRect(layout.alpha_rect, layout.normalized, ref_w, ref_h, params.alpha_uv, err)) {
      return {{}, err};
    }
    if (IsFinitePositive(layout.output_size.width) && IsFinitePositive(layout.output_size.height)) {
      const float scale_x = static_cast<float>(source_width) / ref_w;
      const float scale_y = static_cast<float>(source_height) / ref_h;
      params.output_width = std::max(1, static_cast<int>(std::lround(layout.output_size.width * scale_x)));
      params.output_height = std::max(1, static_cast<int>(std::lround(layout.output_size.height * scale_y)));
    } else {
      params.output_width = std::max(1, static_cast<int>(std::lround(params.rgb_uv.width * static_cast<float>(source_width))));
      params.output_height = std::max(1, static_cast<int>(std::lround(params.rgb_uv.height * static_cast<float>(source_height))));
    }
    ComputeClampedBounds(params.rgb_uv, source_width, source_height, params.rgb_uv_min, params.rgb_uv_max);
    ComputeClampedBounds(params.alpha_uv, source_width, source_height, params.alpha_uv_min, params.alpha_uv_max);
    return {params, {}};
  };

  if (source.packing == AlphaPacking::Custom) {
    if (!source.custom_layout.has_value()) {
      return {{}, "AlphaPacking::Custom requires AlphaVideoSource::custom_layout"};
    }
    return apply_region_layout(*source.custom_layout, std::nullopt);
  }

  if (source.packing == AlphaPacking::Auto && parsed_metadata && parsed_metadata->pixel_layout) {
    return apply_region_layout(*parsed_metadata->pixel_layout, parsed_metadata->declared_video_size);
  }

  AlphaPacking effective_packing = source.packing;
  if (effective_packing == AlphaPacking::Auto) {
    effective_packing = parsed_metadata ? parsed_metadata->fallback_packing : AlphaPacking::AlphaLeftRgbRight;
  }

  switch (effective_packing) {
  case AlphaPacking::AlphaLeftRgbRight:
    params.alpha_uv = {0.0F, 0.0F, 0.5F, 1.0F};
    params.rgb_uv = {0.5F, 0.0F, 0.5F, 1.0F};
    params.output_width = std::max(1, source_width / 2);
    params.output_height = source_height;
    break;
  case AlphaPacking::RgbLeftAlphaRight:
    params.rgb_uv = {0.0F, 0.0F, 0.5F, 1.0F};
    params.alpha_uv = {0.5F, 0.0F, 0.5F, 1.0F};
    params.output_width = std::max(1, source_width / 2);
    params.output_height = source_height;
    break;
  case AlphaPacking::AlphaTopRgbBottom:
    params.alpha_uv = {0.0F, 0.0F, 1.0F, 0.5F};
    params.rgb_uv = {0.0F, 0.5F, 1.0F, 0.5F};
    params.output_width = source_width;
    params.output_height = std::max(1, source_height / 2);
    break;
  case AlphaPacking::RgbTopAlphaBottom:
    params.rgb_uv = {0.0F, 0.0F, 1.0F, 0.5F};
    params.alpha_uv = {0.0F, 0.5F, 1.0F, 0.5F};
    params.output_width = source_width;
    params.output_height = std::max(1, source_height / 2);
    break;
  case AlphaPacking::Auto:
  case AlphaPacking::Custom:
    return {{}, "Unresolved AlphaPacking mode"};
  }

  ComputeClampedBounds(params.rgb_uv, source_width, source_height, params.rgb_uv_min, params.rgb_uv_max);
  ComputeClampedBounds(params.alpha_uv, source_width, source_height, params.alpha_uv_min, params.alpha_uv_max);
  return {params, {}};
}

Rect FitAlphaVideo(Size content, Size viewport, const AlphaVideoViewOptions& options) noexcept {
  if (content.width <= 0.0F || content.height <= 0.0F || viewport.width <= 0.0F || viewport.height <= 0.0F) {
    return {0.0F, 0.0F, 0.0F, 0.0F};
  }
  const float sx = viewport.width / content.width;
  const float sy = viewport.height / content.height;
  float drawn_w = viewport.width;
  float drawn_h = viewport.height;

  switch (options.scale_mode) {
  case AlphaScaleMode::Fill:
    drawn_w = viewport.width;
    drawn_h = viewport.height;
    break;
  case AlphaScaleMode::Contain: {
    const float scale = std::min(sx, sy);
    drawn_w = content.width * scale;
    drawn_h = content.height * scale;
    break;
  }
  case AlphaScaleMode::Cover: {
    const float scale = std::max(sx, sy);
    drawn_w = content.width * scale;
    drawn_h = content.height * scale;
    break;
  }
  case AlphaScaleMode::FitWidth:
    drawn_w = viewport.width;
    drawn_h = content.height * sx;
    break;
  case AlphaScaleMode::FitHeight:
    drawn_w = content.width * sy;
    drawn_h = viewport.height;
    break;
  case AlphaScaleMode::ScaleDown: {
    const float scale = std::min({1.0F, sx, sy});
    drawn_w = content.width * scale;
    drawn_h = content.height * scale;
    break;
  }
  case AlphaScaleMode::None:
    drawn_w = content.width;
    drawn_h = content.height;
    break;
  }

  return Rect{
      AlignAxis(viewport.width, drawn_w, options.horizontal_alignment),
      AlignAxis(viewport.height, drawn_h, options.vertical_alignment),
      drawn_w,
      drawn_h,
  };
}

} // namespace huxerui::alphavideo::detail
