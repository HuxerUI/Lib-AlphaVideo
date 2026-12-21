#include <app_resources.h>
#include <huxerui/alphavideo.h>
#include <huxerui/huxerui.h>
#include <huxerui/media_player.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace huxerui;
using namespace huxerui::alphavideo;

namespace {

constexpr std::array<AlphaPacking, 5> kPackings = {
    AlphaPacking::Auto,
    AlphaPacking::AlphaLeftRgbRight,
    AlphaPacking::RgbLeftAlphaRight,
    AlphaPacking::AlphaTopRgbBottom,
    AlphaPacking::RgbTopAlphaBottom,
};

constexpr std::array<AlphaScaleMode, 3> kScaleModes = {
    AlphaScaleMode::Contain,
    AlphaScaleMode::Cover,
    AlphaScaleMode::Fill,
};

constexpr std::array<double, 4> kSpeeds = {0.5, 1.0, 1.5, 2.0};

ThemeDefinition MakeProDesktopTheme(bool dark) {
  ThemeSpec spec = dark ? HuxerDarkThemeSpec() : HuxerLightThemeSpec();
  if (dark) {
    spec.colors.background = Color::Rgb(20, 20, 22);
    spec.colors.surface = Color::Rgb(28, 28, 31);
    spec.colors.surface_container_low = Color::Rgb(24, 24, 27);
    spec.colors.surface_container = Color::Rgb(33, 33, 37);
    spec.colors.surface_container_high = Color::Rgb(40, 40, 45);
    spec.colors.surface_container_highest = Color::Rgb(58, 58, 65);
    spec.colors.primary = Color::Rgb(10, 132, 255);
    spec.colors.on_primary = Color::White();
    spec.colors.primary_container = Color::Rgb(10, 132, 255, 0.14F);
    spec.colors.on_primary_container = Color::Rgb(120, 184, 255);
    spec.colors.on_surface = Color::Rgb(236, 236, 239);
    spec.colors.on_surface_variant = Color::Rgb(142, 142, 149);
    spec.colors.outline = Color::Rgb(46, 46, 52);
    spec.colors.error = Color::Rgb(239, 100, 100);
  } else {
    spec.colors.background = Color::Rgb(238, 238, 241);
    spec.colors.surface = Color::White();
    spec.colors.surface_container_low = Color::Rgb(250, 250, 251);
    spec.colors.surface_container = Color::Rgb(245, 245, 247);
    spec.colors.surface_container_high = Color::Rgb(239, 239, 243);
    spec.colors.surface_container_highest = Color::Rgb(226, 226, 232);
    spec.colors.primary = Color::Rgb(0, 122, 255);
    spec.colors.on_primary = Color::White();
    spec.colors.primary_container = Color::Rgb(0, 122, 255, 0.10F);
    spec.colors.on_primary_container = Color::Rgb(0, 100, 214);
    spec.colors.on_surface = Color::Rgb(20, 20, 23);
    spec.colors.on_surface_variant = Color::Rgb(108, 108, 115);
    spec.colors.outline = Color::Rgb(224, 224, 229);
    spec.colors.error = Color::Rgb(214, 48, 38);
  }
  spec.shapes.extra_small = 4.0F;
  spec.shapes.small = 6.0F;
  spec.shapes.medium = 8.0F;

  ThemeDefinition def = HuxerThemeDefinition(spec, {.glass = false});

  DividerStyle div_style;
  div_style.color = spec.colors.outline;
  div_style.thickness = 1.0F;
  def.Set(div_style);

  ButtonStyle btn_style = ButtonStyle::Default();
  btn_style.normal.background = spec.colors.surface_container_high;
  btn_style.normal.foreground = spec.colors.on_surface;
  btn_style.normal.border = Border{.color = spec.colors.outline, .width = 1.0F};
  btn_style.normal.corner_radii = CornerRadii{6.0F};
  btn_style.normal.shadow = Shadow{Color::Transparent(), {}, 0.0F, 0.0F};
  btn_style.disabled.background = spec.colors.surface_container;
  btn_style.disabled.foreground = spec.colors.on_surface_variant;
  btn_style.disabled.border = Border{.color = spec.colors.outline, .width = 1.0F};
  btn_style.label_style = TextStyle{
      .font = Font::System(12.0F).WithWeight(FontWeight::Medium),
      .foreground = spec.colors.on_surface,
  };
  btn_style.padding = EdgeInsets::Symmetric(10.0F, 4.0F);
  btn_style.minimum_width = 0.0F;
  btn_style.minimum_height = 28.0F;
  def.Set(btn_style);

  IconButtonStyle icon_style = IconButtonStyle::Default();
  icon_style.icon_size = 15.0F;
  icon_style.minimum_interactive_size = 28.0F;
  icon_style.state_layer_size = 26.0F;
  icon_style.normal.background = Color::Transparent();
  icon_style.normal.foreground = spec.colors.on_surface_variant;
  icon_style.normal.corner_radii = CornerRadii{6.0F};
  icon_style.disabled.background = Color::Transparent();
  icon_style.disabled.foreground = dark ? Color::Rgb(255, 255, 255, 0.24F) : Color::Rgb(20, 20, 23, 0.26F);
  def.Set(icon_style);

  TextFieldStyle tf_style = TextFieldStyle::Default();
  tf_style.variant = TextFieldVariant::Outlined;
  tf_style.label_placement = TextFieldLabelPlacement::Hidden;
  tf_style.outlined.background = spec.colors.surface_container_low;
  tf_style.outlined.border = spec.colors.outline;
  tf_style.outlined.hovered_border = dark ? Color::Rgb(74, 74, 82) : Color::Rgb(185, 185, 194);
  tf_style.outlined.focused_border = spec.colors.primary;
  tf_style.outlined.corner_radii = CornerRadii{6.0F};
  tf_style.outlined.minimum_height = 28.0F;
  tf_style.padding = EdgeInsets::Symmetric(8.0F, 4.0F);
  tf_style.text_style = TextStyle{.font = Font::System(12.0F), .foreground = spec.colors.on_surface};
  tf_style.placeholder_style = TextStyle{.font = Font::System(12.0F), .foreground = spec.colors.on_surface_variant};
  tf_style.focused_border_width = 1.0F;
  def.Set(tf_style);

  SelectStyle sel_style = SelectStyle::Default();
  sel_style.background = spec.colors.surface_container_low;
  sel_style.foreground = spec.colors.on_surface;
  sel_style.border = Border{.color = spec.colors.outline, .width = 1.0F};
  sel_style.focused_border = Border{.color = spec.colors.primary, .width = 1.0F};
  sel_style.corner_radii = CornerRadii{6.0F};
  sel_style.trigger_padding = EdgeInsets::Symmetric(8.0F, 4.0F);
  sel_style.item_padding = EdgeInsets::Symmetric(10.0F, 6.0F);
  sel_style.minimum_width = 80.0F;
  sel_style.minimum_height = 28.0F;
  sel_style.minimum_item_height = 28.0F;
  sel_style.indicator_size = 13.0F;
  sel_style.indicator = spec.colors.on_surface_variant;
  sel_style.popup_surface = SurfaceStyle{
      .background = spec.colors.surface,
      .border = Border{.color = spec.colors.outline, .width = 1.0F},
      .corner_radii = CornerRadii{8.0F},
      .shadow = Shadow{Color::Rgb(0, 0, 0, dark ? 0.48F : 0.14F), {0.0F, 6.0F}, 18.0F, 0.0F},
  };
  sel_style.active_item_background = spec.colors.surface_container_high;
  sel_style.selected_item_background = spec.colors.surface_container_highest;
  def.Set(sel_style);

  SegmentedButtonStyle seg_style = SegmentedButtonStyle::Default();
  seg_style.track_background = spec.colors.surface_container_low;
  seg_style.track_border = Border{.color = spec.colors.outline, .width = 1.0F};
  seg_style.corner_radii = CornerRadii{6.0F};
  seg_style.segment_corner_radii = CornerRadii{4.0F};
  seg_style.track_padding = EdgeInsets::All(2.0F);
  seg_style.background = Color::Transparent();
  seg_style.selected_background = dark ? Color::Rgb(58, 58, 65) : Color::White();
  seg_style.border = Border{.color = Color::Transparent(), .width = 0.0F};
  seg_style.selected_border = dark ? Border{.color = Color::Rgb(255, 255, 255, 0.06F), .width = 1.0F}
                                   : Border{.color = Color::Rgb(0, 0, 0, 0.08F), .width = 1.0F};
  seg_style.label_style = TextStyle{
      .font = Font::System(11.5F).WithWeight(FontWeight::Medium),
      .foreground = spec.colors.on_surface_variant,
  };
  seg_style.selected_label = spec.colors.on_surface;
  seg_style.padding = EdgeInsets::Symmetric(8.0F, 2.0F);
  seg_style.minimum_segment_width = 30.0F;
  seg_style.minimum_height = 22.0F;
  def.Set(seg_style);

  SwitchStyle sw_style = SwitchStyle::Default();
  sw_style.width = 32.0F;
  sw_style.height = 18.0F;
  sw_style.minimum_interactive_height = 24.0F;
  sw_style.state_layer_size = 20.0F;
  sw_style.corner_radius = 9.0F;
  sw_style.unchecked_thumb_radius = 6.5F;
  sw_style.checked_thumb_radius = 6.5F;
  sw_style.unchecked_track = dark ? Color::Rgb(56, 56, 63) : Color::Rgb(208, 208, 215);
  sw_style.checked_track = spec.colors.primary;
  sw_style.unchecked_thumb = Color::White();
  sw_style.checked_thumb = Color::White();
  def.Set(sw_style);

  SliderStyle sl_style = SliderStyle::Default();
  sl_style.height = 24.0F;
  sl_style.track_height = 3.0F;
  sl_style.inactive_track = spec.colors.surface_container_highest;
  sl_style.active_track = spec.colors.on_surface;
  sl_style.thumb = spec.colors.on_surface;
  sl_style.stop_indicator = Color::Transparent();
  sl_style.thumb_border = std::nullopt;
  sl_style.thumb_shadow = std::nullopt;
  sl_style.thumb_width = 11.0F;
  sl_style.thumb_height = 11.0F;
  sl_style.hovered_thumb_width = 12.0F;
  sl_style.hovered_thumb_height = 12.0F;
  sl_style.pressed_thumb_width = 13.0F;
  sl_style.pressed_thumb_height = 13.0F;
  def.Set(sl_style);

  return def;
}

StringResource PackingResource(AlphaPacking packing) {
  switch (packing) {
  case AlphaPacking::Auto: return app::strings::packing_auto;
  case AlphaPacking::AlphaLeftRgbRight: return app::strings::packing_alpha_left;
  case AlphaPacking::RgbLeftAlphaRight: return app::strings::packing_rgb_left;
  case AlphaPacking::AlphaTopRgbBottom: return app::strings::packing_alpha_top;
  case AlphaPacking::RgbTopAlphaBottom: return app::strings::packing_rgb_top;
  case AlphaPacking::Custom: return app::strings::packing_auto;
  }
  return app::strings::packing_auto;
}

StringResource PhaseResource(AlphaVideoPhase phase) {
  switch (phase) {
  case AlphaVideoPhase::Empty: return app::strings::phase_empty;
  case AlphaVideoPhase::Preparing: return app::strings::phase_preparing;
  case AlphaVideoPhase::Ready: return app::strings::phase_ready;
  case AlphaVideoPhase::Playing: return app::strings::phase_playing;
  case AlphaVideoPhase::Paused: return app::strings::phase_paused;
  case AlphaVideoPhase::Ended: return app::strings::phase_ended;
  case AlphaVideoPhase::Failed: return app::strings::phase_failed;
  }
  return app::strings::phase_empty;
}

std::optional<std::string> FindLastPackerOutputPath() {
  std::error_code ec;
  const auto dir = std::filesystem::temp_directory_path(ec) / "huxerui_alphavideo_packer";
  if (ec || !std::filesystem::exists(dir, ec)) {
    return std::nullopt;
  }
  const std::array<std::filesystem::path, 3> candidates = {
      dir / "packed_vap.mp4",
      dir / "packed_alphaplayer" / "config.json",
      dir / "packed_split.mp4",
  };
  for (const auto& candidate : candidates) {
    if (std::filesystem::exists(candidate, ec) && !ec) {
      const auto u8 = candidate.u8string();
      return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
    }
  }
  return std::nullopt;
}

std::string FormatNormalizedRectPixels(const Rect& norm, const Size& coded) {
  const int x = static_cast<int>(std::lround(norm.x * coded.width));
  const int y = static_cast<int>(std::lround(norm.y * coded.height));
  const int w = static_cast<int>(std::lround(norm.width * coded.width));
  const int h = static_cast<int>(std::lround(norm.height * coded.height));
  return std::to_string(x) + "," + std::to_string(y) + "  " + std::to_string(w) + "x" + std::to_string(h);
}

[[huxerui::composable]]
View MonochromePrimary(View content) {
  const auto& theme = UseTheme();
  const bool dark = theme.brightness == ThemeBrightness::Dark;
  auto style = UseEnvironment<ButtonStyle>();
  const Color bg = dark ? Color::Rgb(236, 236, 239) : Color::Rgb(24, 24, 27);
  const Color fg = dark ? Color::Rgb(20, 20, 22) : Color::White();
  style.normal.background = bg;
  style.normal.foreground = fg;
  style.normal.border = Border{.color = Color::Transparent(), .width = 0.0F};
  style.normal.corner_radii = CornerRadii{6.0F};
  style.normal.shadow = Shadow{Color::Transparent(), {}, 0.0F, 0.0F};
  style.label_style = TextStyle{
      .font = Font::System(12.0F).WithWeight(FontWeight::SemiBold),
      .foreground = fg,
  };
  style.minimum_height = 28.0F;
  ThemeDefinition ov;
  ov.Set(style);
  return Theme(ov, std::move(content));
}

[[huxerui::composable]]
View ActiveToggleIcon(View content, bool active) {
  const auto& theme = UseTheme();
  auto style = UseEnvironment<IconButtonStyle>();
  style.normal.foreground = active ? theme.colors.on_surface : theme.colors.on_surface_variant;
  style.normal.background = active ? VisualFill(theme.colors.surface_container_high) : VisualFill(Color::Transparent());
  ThemeDefinition ov;
  ov.Set(style);
  return Theme(ov, std::move(content));
}

[[huxerui::composable]]
View SectionHeading(StringVariant title) {
  const auto& theme = UseTheme();
  return Text(std::move(title))
      .Style(TextStyle{
          .font = Font::System(11.0F).WithWeight(FontWeight::SemiBold),
          .foreground = theme.colors.on_surface_variant,
      });
}

[[huxerui::composable]]
View KvRow(StringVariant label, StringVariant value, bool monospace) {
  const auto& theme = UseTheme();
  return Row {
    Text(std::move(label))
        .Style(TextStyle{
            .font = Font::System(12.0F),
            .foreground = theme.colors.on_surface_variant,
        })
        .With(Grow(1.0F)),
    Text(std::move(value))
        .Style(TextStyle{
            .font = monospace ? Font::Monospace(11.5F) : Font::System(12.0F).WithWeight(FontWeight::Medium),
            .foreground = theme.colors.on_surface,
        })
        .LineLimit(1)
        .Overflow(TextOverflow::Ellipsis),
  }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center));
}

View StageBackdropCanvas(std::size_t mode, bool dark) {
  return Canvas([mode, dark](PaintContext& paint, Size size) {
    const Rect full{0.0F, 0.0F, size.width, size.height};
    if (mode == 0) {
      constexpr float tile = 16.0F;
      const Color c0 = dark ? Color::Rgb(23, 23, 26) : Color::Rgb(228, 228, 234);
      const Color c1 = dark ? Color::Rgb(33, 33, 38) : Color::Rgb(243, 243, 247);
      paint.DrawRect(full, Brush(c0));
      for (float y = 0.0F; y < size.height; y += tile) {
        const int row = static_cast<int>(y / tile);
        for (float x = 0.0F; x < size.width; x += tile) {
          if (((row + static_cast<int>(x / tile)) & 1) != 0) {
            paint.DrawRect(Rect{x, y, tile, tile}, Brush(c1));
          }
        }
      }
    } else if (mode == 1) {
      paint.DrawRect(full, Brush(Color::Rgb(14, 14, 16)));
    } else if (mode == 2) {
      paint.DrawRect(full, Brush(Color::Rgb(248, 248, 250)));
    } else {
      paint.DrawRect(full, Brush(Color::Rgb(22, 101, 52)));
    }
  });
}

enum class LoadedSourceKind {
  None,
  PresetCrystal,
  PresetHeartbeats,
  Path,
  FileRef,
};

struct LoadedSourceCell {
  LoadedSourceKind kind = LoadedSourceKind::None;
  std::string path{};
  std::optional<FileReference> file_ref{};
};

[[huxerui::composable]]
View PreviewWorkspace(State<bool> dark_mode) {
  const auto& theme = UseTheme();
  const bool is_dark = theme.brightness == ThemeBrightness::Dark;
  auto tasks = UseTaskScope();
  auto controller = UseAlphaVideoController(AlphaVideoControllerOptions{
      .initial_muted = false,
      .keep_last_frame_on_end = true,
  });

  auto path_value = UseState(TextEditingValue{});
  auto active_preset = UseState<std::size_t>(0);
  auto loaded_source_state = UseState(std::make_shared<LoadedSourceCell>());
  const std::shared_ptr<LoadedSourceCell> loaded_source = loaded_source_state;
  auto packing_index = UseState<std::size_t>(0);
  auto scale_index = UseState<std::size_t>(0);
  auto backdrop_mode = UseState<std::size_t>(0);
  auto hit_pass_through = UseState(true);
  auto keep_last_frame = UseState(true);
  auto loop_enabled = UseState(true);
  auto speed_index = UseState<std::size_t>(1);
  auto drop_hovered = UseState(false);
  auto bg_clicks = UseState(0);
  auto notice_error = UseState<std::optional<StringResource>>(std::nullopt);

  const AlphaVideoStatus status = controller.Status();
  const std::size_t cur_preset = active_preset;
  const std::size_t cur_packing_idx = packing_index;
  const std::size_t cur_scale_idx = scale_index;
  const std::size_t cur_backdrop = backdrop_mode;
  const bool cur_pass_through = hit_pass_through;
  const bool cur_keep_last = keep_last_frame;
  const bool cur_loop = loop_enabled;
  const std::size_t cur_speed_idx = speed_index;
  const bool cur_drop_hover = drop_hovered;
  const int cur_bg_clicks = bg_clicks;
  const std::optional<StringResource> cur_notice = notice_error;

  const bool has_media = status.phase != AlphaVideoPhase::Empty;
  const bool is_playing = status.phase == AlphaVideoPhase::Playing;

  const std::string window_title = UseString(app::strings::app_name);
  const std::string filter_label = UseString(app::strings::picker_filter_name);
  const auto window = UseWindow();
  Lifecycle([window, window_title] { window.SetTitle(window_title); }, window_title);

  auto prepare_and_play = [controller, loop_enabled, keep_last_frame, speed_index, notice_error](
                              AlphaVideoSource source) {
    notice_error = std::nullopt;
    controller.SetKeepLastFrameOnEnd(keep_last_frame.Get());
    controller.SetPlaybackRate(kSpeeds[std::min<std::size_t>(speed_index.Get(), kSpeeds.size() - 1)]);
    if (controller.Prepare(std::move(source))) {
      controller.Play(loop_enabled.Get() ? 0U : 1U);
    }
  };

  auto play_preset = [active_preset, packing_index, loaded_source, prepare_and_play](std::size_t idx) {
    active_preset = idx;
    const bool is_heartbeats = (idx == 1);
    packing_index = is_heartbeats ? 1U : 0U;
    loaded_source->kind = is_heartbeats ? LoadedSourceKind::PresetHeartbeats : LoadedSourceKind::PresetCrystal;
    loaded_source->path.clear();
    loaded_source->file_ref.reset();
    AlphaVideoSource source = is_heartbeats
        ? AlphaVideoSource::FromResource(app::raw::heartbeats_alpha_mp4, AlphaPacking::AlphaLeftRgbRight)
        : AlphaVideoSource::FromResource(app::raw::crystal_astrolabe_vap_mp4, AlphaPacking::Auto);
    prepare_and_play(std::move(source));
  };

  Lifecycle([play_preset] { play_preset(0); }, controller);

  auto play_from_path = [packing_index, loaded_source, prepare_and_play](const std::string& raw) {
    if (raw.empty()) {
      return;
    }
    loaded_source->kind = LoadedSourceKind::Path;
    loaded_source->path = raw;
    loaded_source->file_ref.reset();
    const AlphaPacking selected_packing = kPackings[std::min<std::size_t>(packing_index.Get(), kPackings.size() - 1)];
    AlphaVideoSource source;
    if (raw.starts_with("http://") || raw.starts_with("https://")) {
      source = AlphaVideoSource::FromHttp(media::MediaHttpSource{.url = raw}, selected_packing);
    } else if (raw.ends_with("config.json")) {
      source = AlphaVideoSource::FromAlphaPlayerPackage(File(raw));
    } else {
      source = AlphaVideoSource::FromFile(File(raw), selected_packing);
    }
    prepare_and_play(std::move(source));
  };

  auto play_from_ref = [path_value, packing_index, loaded_source, prepare_and_play](FileReference ref) {
    const AlphaPacking selected_packing = kPackings[std::min<std::size_t>(packing_index.Get(), kPackings.size() - 1)];
    path_value = TextEditingValue::FromText(ref.Name());
    loaded_source->kind = LoadedSourceKind::FileRef;
    loaded_source->path.clear();
    loaded_source->file_ref = ref;
    prepare_and_play(AlphaVideoSource::FromFileReference(std::move(ref), selected_packing));
  };

  auto replay_with_packing = [loaded_source, prepare_and_play](std::size_t idx) {
    const AlphaPacking selected_packing = kPackings[std::min<std::size_t>(idx, kPackings.size() - 1)];
    switch (loaded_source->kind) {
    case LoadedSourceKind::None:
      return;
    case LoadedSourceKind::PresetCrystal:
      prepare_and_play(AlphaVideoSource::FromResource(app::raw::crystal_astrolabe_vap_mp4, selected_packing));
      return;
    case LoadedSourceKind::PresetHeartbeats:
      prepare_and_play(AlphaVideoSource::FromResource(app::raw::heartbeats_alpha_mp4, selected_packing));
      return;
    case LoadedSourceKind::Path: {
      const std::string& raw = loaded_source->path;
      if (raw.empty()) {
        return;
      }
      AlphaVideoSource source;
      if (raw.starts_with("http://") || raw.starts_with("https://")) {
        source = AlphaVideoSource::FromHttp(media::MediaHttpSource{.url = raw}, selected_packing);
      } else if (raw.ends_with("config.json")) {
        source = AlphaVideoSource::FromAlphaPlayerPackage(File(raw));
      } else {
        source = AlphaVideoSource::FromFile(File(raw), selected_packing);
      }
      prepare_and_play(std::move(source));
      return;
    }
    case LoadedSourceKind::FileRef:
      if (loaded_source->file_ref) {
        prepare_and_play(AlphaVideoSource::FromFileReference(*loaded_source->file_ref, selected_packing));
      }
      return;
    }
  };

  auto browse_file = [tasks, filter_label, notice_error, play_from_ref]() {
    std::shared_ptr<FilePicker> picker;
    try {
      picker = UseService<FilePicker>();
    } catch (...) {
      notice_error = app::strings::err_picker_unavailable;
      return;
    }
    tasks.Launch([picker, filter_label, play_from_ref]() -> Task<void> {
      FilePickerFilter filter{
          .name = filter_label,
          .extensions = {"mp4", "mov", "webm"},
          .content_types = {"video/mp4", "video/quicktime", "video/webm"},
      };
      auto selected = co_await picker->OpenFileAsync(filter);
      if (selected) {
        play_from_ref(std::move(*selected));
      }
    });
  };

  auto open_last_packer = [path_value, notice_error, play_from_path]() {
    if (auto found = FindLastPackerOutputPath()) {
      path_value = TextEditingValue::FromText(*found);
      play_from_path(*found);
    } else {
      notice_error = app::strings::err_no_packer_export;
    }
  };

  // Unified 40px custom title bar
  View title_bar = WindowTitleBar {
    Row {
      Image(app::images::brand_alpha)
          .Tint(theme.colors.on_surface)
          .With(Frame{.width = 16.0F, .height = 16.0F}),
      Text(app::strings::app_name)
          .Style(TextStyle{
              .font = Font::System(12.5F).WithWeight(FontWeight::SemiBold),
              .foreground = theme.colors.on_surface,
          }),
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),

    Spacer().With(Grow(1.0F)),

    Row {
      SegmentedButton(
          {app::strings::backdrop_checker, app::strings::backdrop_dark, app::strings::backdrop_light,
           app::strings::backdrop_matte},
          cur_backdrop)
          .OnChanged([backdrop_mode](std::size_t idx) { backdrop_mode = idx; }),
      Divider(Axis::Vertical).With(Frame{.height = 14.0F}),
      SegmentedButton(
          {app::strings::scale_contain, app::strings::scale_cover, app::strings::scale_fill},
          cur_scale_idx)
          .OnChanged([scale_index](std::size_t idx) { scale_index = idx; }),
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),

    Spacer().With(Grow(1.0F)),

    IconButton(
        is_dark ? app::images::sun : app::images::moon,
        is_dark ? app::strings::theme_toggle_light : app::strings::theme_toggle_dark)
        .OnClick([dark_mode, is_dark] { dark_mode = !is_dark; }),
  }.With(
      Padding(EdgeInsets::Symmetric(12.0F, 0.0F)),
      Spacing(8.0F),
      Background{theme.colors.surface}
  );

  // Quiet centered empty state floating directly over the stage backdrop
  const Color empty_fg = cur_drop_hover  ? theme.colors.primary
                       : cur_backdrop == 2 ? Color::Rgb(82, 82, 91)
                       : cur_backdrop == 3 ? Color::Rgb(236, 253, 245)
                       : cur_backdrop == 1 ? Color::Rgb(161, 161, 170)
                                           : theme.colors.on_surface_variant;
  View empty_prompt = !has_media
      ? View(Column {
          Text(cur_drop_hover ? app::strings::drop_active : app::strings::empty_hint)
              .Style(TextStyle{
                  .font = Font::System(12.5F),
                  .foreground = empty_fg,
              })
              .Align(TextAlign::Center),
          Row {
            MonochromePrimary(Button(app::strings::btn_browse).OnClick(browse_file)),
            Button(app::strings::btn_open_packer_demo).OnClick(open_last_packer),
          }.With(Spacing(8.0F)),
        }.With(
            Spacing(12.0F),
            MainAlign(MainAxisAlignment::Center),
            CrossAlign(CrossAxisAlignment::Center)
        ))
      : View{};

  View underlay_target = has_media
      ? View(Column {
            Button(StringVariant::Format(app::strings::hud_underlay_btn, cur_bg_clicks))
                .OnClick([bg_clicks] { bg_clicks += 1; }),
        }.With(
            MainAlign(MainAxisAlignment::Center),
            CrossAlign(CrossAxisAlignment::Center)
        ))
      : View{};

  // Docked 40px flat transport bar
  View transport_bar = Row {
    ActiveToggleIcon(
        IconButton(
            is_playing ? app::images::pause : app::images::play,
            is_playing ? app::strings::hud_pause : app::strings::hud_play)
            .OnClick([controller, is_playing, loop_enabled] {
              if (is_playing) {
                controller.Pause();
              } else {
                controller.Play(loop_enabled.Get() ? 0U : 1U);
              }
            })
            .With(Enabled{has_media}),
        is_playing),
    IconButton(app::images::stop, app::strings::hud_stop)
        .OnClick([controller] { controller.Stop(false); })
        .With(Enabled{has_media}),
    ActiveToggleIcon(
        IconButton(app::images::repeat, app::strings::hud_loop).OnClick([loop_enabled, controller, is_playing] {
          const bool next = !loop_enabled.Get();
          loop_enabled = next;
          if (is_playing) {
            controller.Play(next ? 0U : 1U);
          }
        }),
        cur_loop),

    Divider(Axis::Vertical).With(Frame{.height = 16.0F}),

    ActiveToggleIcon(
        IconButton(status.muted ? app::images::mute : app::images::volume, app::strings::hud_mute)
            .OnClick([controller, status] { controller.SetMuted(!status.muted); }),
        status.muted),
    Slider(static_cast<float>(status.volume))
        .Range(0.0F, 1.0F)
        .OnChanged([controller](float v) { controller.SetVolume(v); })
        .With(Frame{.width = 84.0F}),

    Spacer().With(Grow(1.0F)),

    SegmentedButton({"0.5x", "1x", "1.5x", "2x"}, cur_speed_idx)
        .OnChanged([speed_index, controller](std::size_t idx) {
          speed_index = idx;
          controller.SetPlaybackRate(kSpeeds[std::min<std::size_t>(idx, kSpeeds.size() - 1)]);
        }),
  }.With(
      Frame{.height = 40.0F},
      Padding(EdgeInsets::Symmetric(12.0F, 0.0F)),
      Spacing(6.0F),
      CrossAlign(CrossAxisAlignment::Center),
      Background{theme.colors.surface}
  );

  // Full-bleed stage column
  View stage_column = Column {
    Stack {
      StageBackdropCanvas(cur_backdrop, is_dark),
      std::move(underlay_target),
      AlphaVideoView(
          controller,
          AlphaVideoViewOptions{
              .scale_mode = kScaleModes[std::min<std::size_t>(cur_scale_idx, kScaleModes.size() - 1)],
              .hit_test = cur_pass_through ? AlphaHitTestMode::PassThrough : AlphaHitTestMode::Bounds,
          }),
      std::move(empty_prompt),
    }.With(
        Grow(1.0F),
        Align(HorizontalAlignment::Stretch, VerticalAlignment::Stretch),
        FileDropTarget::Accepts({
            .extensions = {"mp4", "mov", "webm"},
            .content_types = {"video/mp4", "video/quicktime", "video/webm"},
            .allows_multiple = false,
        }))
        .On<FileDropEvents::Entered>([drop_hovered](const FileDropOffer&, const FileDropEvent&) { drop_hovered = true; })
        .On<FileDropEvents::Exited>([drop_hovered](const FileDropOffer&, const FileDropEvent&) { drop_hovered = false; })
        .On<FileDropEvents::Dropped>([drop_hovered, play_from_ref](
                                         const std::vector<FileReference>& files, const FileDropEvent&) {
          drop_hovered = false;
          if (!files.empty()) {
            play_from_ref(files.front());
          }
        }),
    Divider(),
    std::move(transport_bar),
  }.With(Grow(1.0F), CrossAlign(CrossAxisAlignment::Stretch));

  // Telemetry values
  const std::string output_sz = status.metadata
      ? std::to_string(static_cast<int>(status.metadata->output_size.width)) + " x " +
            std::to_string(static_cast<int>(status.metadata->output_size.height))
      : UseString(app::strings::meta_none);
  const std::string coded_sz = status.metadata
      ? std::to_string(static_cast<int>(status.metadata->coded_video_size.width)) + " x " +
            std::to_string(static_cast<int>(status.metadata->coded_video_size.height))
      : UseString(app::strings::meta_none);
  const std::string rgb_rect = status.metadata
      ? FormatNormalizedRectPixels(status.metadata->resolved_layout.rgb_rect, status.metadata->coded_video_size)
      : UseString(app::strings::meta_none);
  const std::string alpha_rect = status.metadata
      ? FormatNormalizedRectPixels(status.metadata->resolved_layout.alpha_rect, status.metadata->coded_video_size)
      : UseString(app::strings::meta_none);

  View error_line = status.error
      ? View(Text(status.error->message)
                 .Style(TextStyle{.font = Font::System(11.5F), .foreground = theme.colors.error}))
      : cur_notice
            ? View(Text(*cur_notice).Style(TextStyle{.font = Font::System(11.5F), .foreground = theme.colors.error}))
            : View{};

  // Flat docked right inspector (zero cards, zero shadows)
  View inspector_body = Column {
    Column {
      SectionHeading(app::strings::section_source),
      SegmentedButton({app::strings::preset_crystal, app::strings::preset_heartbeats}, cur_preset)
          .OnChanged([play_preset](std::size_t idx) { play_preset(idx); }),
      Row {
        TextField(path_value)
            .Placeholder(app::strings::placeholder_source)
            .OnChanged([path_value](const TextEditingValue& next) { path_value = next; })
            .OnSubmitted([path_value, play_from_path] { play_from_path(path_value.Get().text); })
            .With(Grow(1.0F)),
        MonochromePrimary(
            Button(app::strings::btn_load_play).OnClick([path_value, play_from_path] {
              play_from_path(path_value.Get().text);
            })),
      }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Center)),
      Row {
        Button(app::strings::btn_browse).OnClick(browse_file).With(Grow(1.0F)),
        Button(app::strings::btn_open_packer_demo).OnClick(open_last_packer).With(Grow(1.0F)),
      }.With(Spacing(6.0F)),
    }.With(Padding(14.0F), Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch)),

    Divider(),

    Column {
      SectionHeading(app::strings::section_compositor),
      Row {
        Text(app::strings::label_packing)
            .Style(TextStyle{.font = Font::System(12.0F), .foreground = theme.colors.on_surface_variant})
            .With(Frame{.width = 72.0F}),
        Select(
            kPackings,
            cur_packing_idx,
            [](AlphaPacking p) { return Text(PackingResource(p)).LineLimit(1).Overflow(TextOverflow::Ellipsis); })
            .OnChanged([packing_index, replay_with_packing](std::size_t idx) {
              packing_index = idx;
              replay_with_packing(idx);
            })
            .With(Grow(1.0F)),
      }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),
      Row {
        Text(app::strings::label_pass_through)
            .Style(TextStyle{.font = Font::System(12.0F), .foreground = theme.colors.on_surface_variant})
            .With(Grow(1.0F)),
        Switch(cur_pass_through).OnChanged([hit_pass_through](bool v) { hit_pass_through = v; }),
      }.With(CrossAlign(CrossAxisAlignment::Center)),
      Row {
        Text(app::strings::label_keep_last_frame)
            .Style(TextStyle{.font = Font::System(12.0F), .foreground = theme.colors.on_surface_variant})
            .With(Grow(1.0F)),
        Switch(cur_keep_last).OnChanged([keep_last_frame, controller](bool v) {
          keep_last_frame = v;
          controller.SetKeepLastFrameOnEnd(v);
        }),
      }.With(CrossAlign(CrossAxisAlignment::Center)),
    }.With(Padding(14.0F), Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch)),

    Divider(),

    Column {
      SectionHeading(app::strings::section_telemetry),
      KvRow(app::strings::meta_phase, PhaseResource(status.phase), false),
      KvRow(app::strings::meta_output, output_sz, true),
      KvRow(app::strings::meta_coded, coded_sz, true),
      KvRow(app::strings::meta_rgb_rect, rgb_rect, true),
      KvRow(app::strings::meta_alpha_rect, alpha_rect, true),
      KvRow(app::strings::meta_passes, std::to_string(status.completed_passes), true),
      KvRow(app::strings::meta_first_frame,
            status.first_frame_rendered ? app::strings::meta_yes : app::strings::meta_no, false),
      KvRow(app::strings::meta_hits, std::to_string(cur_bg_clicks), true),
      std::move(error_line),
    }.With(Padding(14.0F), Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch)),
  }.With(CrossAlign(CrossAxisAlignment::Stretch));

  View right_inspector = ScrollView(std::move(inspector_body))
      .FillViewport()
      .With(
          Frame{.width = 288.0F},
          Background{theme.colors.surface},
          ScrollBar()
      );

  return Column {
    std::move(title_bar),
    Divider(),
    Row {
      std::move(stage_column),
      Divider(Axis::Vertical),
      std::move(right_inspector),
    }.With(Grow(1.0F), CrossAlign(CrossAxisAlignment::Stretch)),
  }.With(
      CrossAlign(CrossAxisAlignment::Stretch),
      Background{theme.colors.background}
  );
}

} // namespace

View App() {
  auto dark_mode = UseState(true);
  const bool dark = dark_mode;

  ThemeDefinition theme_def = MakeProDesktopTheme(dark);
  return Theme(
      std::move(theme_def),
      Scope([dark_mode] { return PreviewWorkspace(dark_mode); }));
}

const Application application{
    App,
    {
        .window = {
            .title = "AlphaVideo Player",
            .initial_size = {1140.0F, 700.0F},
            .minimum_size = Size{840.0F, 520.0F},
            .center_on_open = true,
            .chrome_mode = WindowChromeMode::Custom,
            .title_bar_height = 40.0F,
        },
        .application_hooks = {
            media::Install,
            alphavideo::Install,
        },
    },
};
