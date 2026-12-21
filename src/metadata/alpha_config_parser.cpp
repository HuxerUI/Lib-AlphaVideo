#include "metadata/alpha_config_parser.h"

#include "metadata/json_lite.h"

#include <cmath>

namespace huxerui::alphavideo::detail {

namespace {

std::optional<Rect> ReadPixelRectArray(const JsonValue* value) {
  if (!value) {
    return std::nullopt;
  }
  const auto* arr = value->AsArray();
  if (!arr || arr->size() != 4) {
    return std::nullopt;
  }
  const auto x = (*arr)[0].AsNumber();
  const auto y = (*arr)[1].AsNumber();
  const auto w = (*arr)[2].AsNumber();
  const auto h = (*arr)[3].AsNumber();
  if (!x || !y || !w || !h || *x < 0.0 || *y < 0.0 || *w <= 0.0 || *h <= 0.0) {
    return std::nullopt;
  }
  return Rect{
      static_cast<float>(*x),
      static_cast<float>(*y),
      static_cast<float>(*w),
      static_cast<float>(*h),
  };
}

std::optional<Size> ReadPositiveSize(const JsonValue& object, std::string_view w_key, std::string_view h_key) {
  const auto* w_val = object.Find(w_key);
  const auto* h_val = object.Find(h_key);
  if (!w_val || !h_val) {
    return std::nullopt;
  }
  const auto w = w_val->AsNumber();
  const auto h = h_val->AsNumber();
  if (!w || !h || *w <= 0.0 || *h <= 0.0) {
    return std::nullopt;
  }
  return Size{static_cast<float>(*w), static_cast<float>(*h)};
}

AlphaConfigParseResult ParseVapInfoObject(const JsonValue& info) {
  if (!info.IsObject()) {
    return {{}, "VAP vapc 'info' field must be an object"};
  }
  const auto rgb_rect = ReadPixelRectArray(info.Find("rgbFrame"));
  const auto alpha_rect = ReadPixelRectArray(info.Find("aFrame"));
  if (!rgb_rect || !alpha_rect) {
    return {{}, "VAP vapc 'info' requires valid 4-element 'rgbFrame' and 'aFrame' arrays"};
  }

  ParsedAlphaDescriptor descriptor;
  descriptor.declared_output_size = ReadPositiveSize(info, "w", "h");
  descriptor.declared_video_size = ReadPositiveSize(info, "videoW", "videoH");
  if (const auto* fps = info.Find("fps"); fps && fps->AsNumber() && *fps->AsNumber() > 0.0) {
    descriptor.fps = *fps->AsNumber();
  }
  if (const auto* is_vapx = info.Find("isVapx")) {
    if (auto num = is_vapx->AsInt64()) {
      descriptor.has_vapx_fusion = (*num != 0);
    } else if (auto flag = is_vapx->AsBool()) {
      descriptor.has_vapx_fusion = *flag;
    }
  }
  AlphaRegionLayout layout;
  layout.rgb_rect = *rgb_rect;
  layout.alpha_rect = *alpha_rect;
  layout.output_size = descriptor.declared_output_size.value_or(Size{rgb_rect->width, rgb_rect->height});
  layout.normalized = false;
  descriptor.pixel_layout = layout;
  return {std::move(descriptor), {}};
}

AlphaConfigParseResult ParseAlphaPlayerEntry(const JsonValue& entry) {
  if (!entry.IsObject()) {
    return {{}, "AlphaPlayer config entry must be an object"};
  }
  ParsedAlphaDescriptor descriptor;
  if (const auto* path = entry.Find("path"); path && path->AsString() && !path->AsString()->empty()) {
    descriptor.relative_media_path = *path->AsString();
  }
  if (const auto* align = entry.Find("align"); align && align->AsInt64()) {
    descriptor.align = static_cast<int>(*align->AsInt64());
  }
  descriptor.declared_output_size = ReadPositiveSize(entry, "w", "h");
  descriptor.declared_video_size = ReadPositiveSize(entry, "videoW", "videoH");
  if (const auto* fps = entry.Find("fps"); fps && fps->AsNumber() && *fps->AsNumber() > 0.0) {
    descriptor.fps = *fps->AsNumber();
  }

  const auto rgb_rect = ReadPixelRectArray(entry.Find("rgbFrame"));
  const auto alpha_rect = ReadPixelRectArray(entry.Find("aFrame"));
  if (rgb_rect && alpha_rect) {
    AlphaRegionLayout layout;
    layout.rgb_rect = *rgb_rect;
    layout.alpha_rect = *alpha_rect;
    layout.output_size = descriptor.declared_output_size.value_or(Size{rgb_rect->width, rgb_rect->height});
    layout.normalized = false;
    descriptor.pixel_layout = layout;
  } else {
    // AlphaPlayer v1 (or v2 omitting explicit frames) defaults to left=Alpha, right=RGB.
    descriptor.fallback_packing = AlphaPacking::AlphaLeftRgbRight;
  }
  return {std::move(descriptor), {}};
}

} // namespace

AlphaConfigParseResult ParseVapVapcJson(std::string_view json_text) {
  auto parsed = ParseJson(json_text);
  if (!parsed.Succeeded()) {
    return {{}, "Invalid VAP vapc JSON: " + parsed.error};
  }
  const auto* info = parsed.value->Find("info");
  if (!info) {
    return {{}, "VAP vapc JSON is missing top-level 'info' object"};
  }
  return ParseVapInfoObject(*info);
}

AlphaConfigParseResult ParseAlphaPlayerConfigJson(
    std::string_view json_text,
    AlphaOrientationPreference orientation,
    Size viewport_hint) {
  auto parsed = ParseJson(json_text);
  if (!parsed.Succeeded()) {
    return {{}, "Invalid AlphaPlayer config.json: " + parsed.error};
  }
  const auto* portrait = parsed.value->Find("portrait");
  const auto* landscape = parsed.value->Find("landscape");
  if (!portrait && !landscape) {
    if (parsed.value->Find("path") || parsed.value->Find("rgbFrame") || parsed.value->Find("align")) {
      return ParseAlphaPlayerEntry(*parsed.value);
    }
    return {{}, "AlphaPlayer config.json contains neither 'portrait' nor 'landscape' entry"};
  }

  bool prefer_landscape = false;
  switch (orientation) {
  case AlphaOrientationPreference::Portrait:
    prefer_landscape = false;
    break;
  case AlphaOrientationPreference::Landscape:
    prefer_landscape = true;
    break;
  case AlphaOrientationPreference::Auto:
    prefer_landscape = (viewport_hint.width > viewport_hint.height && viewport_hint.height > 0.0F);
    break;
  }

  const JsonValue* chosen = prefer_landscape ? (landscape ? landscape : portrait) : (portrait ? portrait : landscape);
  return ParseAlphaPlayerEntry(*chosen);
}

AlphaConfigParseResult ParseAnyAlphaMetadataJson(
    std::string_view json_text,
    AlphaOrientationPreference orientation,
    Size viewport_hint) {
  auto parsed = ParseJson(json_text);
  if (!parsed.Succeeded()) {
    return {{}, "Invalid alpha metadata JSON: " + parsed.error};
  }
  if (const auto* info = parsed.value->Find("info")) {
    return ParseVapInfoObject(*info);
  }
  return ParseAlphaPlayerConfigJson(json_text, orientation, viewport_hint);
}

} // namespace huxerui::alphavideo::detail
