#include "packer_core.h"

#include <app_resources.h>
#include <huxerui/alphavideo.h>
#include <huxerui/huxerui.h>
#include <huxerui/media_player.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

using namespace huxerui;
using namespace huxerui::alphavideo;
using namespace huxerui::alphavideo::packer;

namespace {

enum class LoadedKind {
  None,
  Sequence,
  Demo,
};

struct LoadedInfo {
  LoadedKind kind = LoadedKind::None;
  std::uint32_t frame_count = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;

  bool operator==(const LoadedInfo&) const = default;
};

enum class StatusKind {
  Idle,
  NeedFrames,
  NeedOutput,
  NeedInputDir,
  PickerUnavailable,
  SelectingFiles,
  SelectionCanceled,
  ScanningDir,
  NoImagesFound,
  DecodingImage,
  DecodingNamed,
  ReadFailed,
  DecodeFailed,
  LoadedReady,
  GeneratingDemo,
  DemoReady,
  EncodingStart,
  EncodingProgress,
  PackFailed,
  PackSuccess,
};

struct PackerStatus {
  StatusKind kind = StatusKind::Idle;
  std::uint32_t a = 0;
  std::uint32_t b = 0;
  std::uint32_t c = 0;
  std::uint32_t d = 0;
  std::uint32_t e = 0;
  std::uint64_t kib = 0;
  std::string text1;
  std::string text2;

  bool operator==(const PackerStatus&) const = default;
};

constexpr std::array<AlphaPackOutputFormat, 3> kFormats = {
    AlphaPackOutputFormat::TencentVapMp4,
    AlphaPackOutputFormat::AlphaPlayerPackage,
    AlphaPackOutputFormat::SplitMp4,
};

constexpr std::array<AlphaPackLayout, 5> kLayouts = {
    AlphaPackLayout::VapHalfResAlpha,
    AlphaPackLayout::AlphaLeftRgbRight,
    AlphaPackLayout::RgbLeftAlphaRight,
    AlphaPackLayout::AlphaTopRgbBottom,
    AlphaPackLayout::RgbTopAlphaBottom,
};

constexpr std::array<std::uint32_t, 3> kFpsChoices = {24U, 30U, 60U};

ThemeDefinition MakeProDesktopTheme(bool dark) {
  ThemeSpec spec = dark ? HuxerDarkThemeSpec() : HuxerLightThemeSpec();
  if (dark) {
    spec.colors.background = Color::Rgb(20, 20, 22);
    spec.colors.surface = Color::Rgb(23, 26, 39);
    spec.colors.surface_container_low = Color::Rgb(16, 19, 30);
    spec.colors.surface_container = Color::Rgb(33, 33, 37);
    spec.colors.surface_container_high = Color::Rgb(38, 43, 62);
    spec.colors.surface_container_highest = Color::Rgb(58, 62, 89);
    spec.colors.primary = Color::Rgb(112, 97, 238);
    spec.colors.on_primary = Color::White();
    spec.colors.primary_container = Color::Rgb(10, 132, 255, 0.14F);
    spec.colors.on_primary_container = Color::Rgb(192, 182, 255);
    spec.colors.on_surface = Color::Rgb(236, 236, 239);
    spec.colors.on_surface_variant = Color::Rgb(168, 177, 201);
    spec.colors.outline = Color::Rgb(49, 55, 75);
    spec.colors.error = Color::Rgb(239, 100, 100);
  } else {
    spec.colors.background = Color::Rgb(238, 238, 241);
    spec.colors.surface = Color::White();
    spec.colors.surface_container_low = Color::Rgb(250, 250, 251);
    spec.colors.surface_container = Color::Rgb(245, 245, 247);
    spec.colors.surface_container_high = Color::Rgb(239, 239, 243);
    spec.colors.surface_container_highest = Color::Rgb(226, 226, 232);
    spec.colors.primary = Color::Rgb(90, 74, 214);
    spec.colors.on_primary = Color::White();
    spec.colors.primary_container = Color::Rgb(0, 122, 255, 0.10F);
    spec.colors.on_primary_container = Color::Rgb(82, 60, 194);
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
  seg_style.selected_background = dark ? Color::Rgb(64, 57, 111) : Color::Rgb(232, 229, 255);
  seg_style.border = Border{.color = Color::Transparent(), .width = 0.0F};
  seg_style.selected_border = dark ? Border{.color = Color::Rgb(255, 255, 255, 0.06F), .width = 1.0F}
                                   : Border{.color = Color::Rgb(0, 0, 0, 0.08F), .width = 1.0F};
  seg_style.label_style = TextStyle{
      .font = Font::System(11.5F).WithWeight(FontWeight::Medium),
      .foreground = spec.colors.on_surface_variant,
  };
  seg_style.selected_label = dark ? Color::White() : spec.colors.on_primary_container;
  seg_style.padding = EdgeInsets::Symmetric(8.0F, 2.0F);
  seg_style.minimum_segment_width = 30.0F;
  seg_style.minimum_height = 26.0F;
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

  ProgressBarStyle pb_style = ProgressBarStyle::Default();
  pb_style.height = 3.0F;
  pb_style.corner_radius = 1.5F;
  pb_style.track_color = spec.colors.surface_container_high;
  pb_style.indicator = spec.colors.primary;
  def.Set(pb_style);

  return def;
}

StringResource FormatResource(AlphaPackOutputFormat fmt) {
  switch (fmt) {
  case AlphaPackOutputFormat::SplitMp4: return app::strings::format_split_mp4;
  case AlphaPackOutputFormat::TencentVapMp4: return app::strings::format_tencent_vap;
  case AlphaPackOutputFormat::AlphaPlayerPackage: return app::strings::format_alphaplayer;
  }
  return app::strings::format_tencent_vap;
}

StringResource LayoutResource(AlphaPackLayout layout) {
  switch (layout) {
  case AlphaPackLayout::AlphaLeftRgbRight: return app::strings::layout_alpha_left;
  case AlphaPackLayout::RgbLeftAlphaRight: return app::strings::layout_rgb_left;
  case AlphaPackLayout::AlphaTopRgbBottom: return app::strings::layout_alpha_top;
  case AlphaPackLayout::RgbTopAlphaBottom: return app::strings::layout_rgb_top;
  case AlphaPackLayout::VapHalfResAlpha: return app::strings::layout_vap_half_alpha;
  }
  return app::strings::layout_vap_half_alpha;
}

bool IsErrorStatus(StatusKind kind) {
  switch (kind) {
  case StatusKind::NeedFrames:
  case StatusKind::NeedOutput:
  case StatusKind::NeedInputDir:
  case StatusKind::PickerUnavailable:
  case StatusKind::NoImagesFound:
  case StatusKind::ReadFailed:
  case StatusKind::DecodeFailed:
  case StatusKind::PackFailed:
    return true;
  default:
    return false;
  }
}

std::string DefaultOutputPath(AlphaPackOutputFormat format) {
  std::error_code ec;
  const auto base = std::filesystem::temp_directory_path(ec) / "huxerui_alphavideo_packer";
  const auto u8 = base.u8string();
  const std::string dir(reinterpret_cast<const char*>(u8.data()), u8.size());
  switch (format) {
  case AlphaPackOutputFormat::SplitMp4: return dir + "/packed_split.mp4";
  case AlphaPackOutputFormat::TencentVapMp4: return dir + "/packed_vap.mp4";
  case AlphaPackOutputFormat::AlphaPlayerPackage: return dir + "/packed_alphaplayer";
  }
  return dir + "/packed_vap.mp4";
}

StringVariant StatusVariant(const PackerStatus& status) {
  switch (status.kind) {
  case StatusKind::Idle: return app::strings::status_idle;
  case StatusKind::NeedFrames: return app::strings::status_need_frames;
  case StatusKind::NeedOutput: return app::strings::status_need_output;
  case StatusKind::NeedInputDir: return app::strings::status_need_input_dir;
  case StatusKind::PickerUnavailable: return app::strings::status_picker_unavailable;
  case StatusKind::SelectingFiles: return app::strings::status_selecting_files;
  case StatusKind::SelectionCanceled: return app::strings::status_selection_canceled;
  case StatusKind::ScanningDir: return app::strings::status_scanning_dir;
  case StatusKind::NoImagesFound: return app::strings::status_no_images_found;
  case StatusKind::DecodingImage: return StringVariant::Format(app::strings::status_decoding_image, status.a, status.b);
  case StatusKind::DecodingNamed:
    return StringVariant::Format(app::strings::status_decoding_named, status.text1, status.a, status.b);
  case StatusKind::ReadFailed:
    return StringVariant::Format(app::strings::status_read_failed, status.text1, status.text2);
  case StatusKind::DecodeFailed:
    return StringVariant::Format(app::strings::status_decode_failed, status.text1, status.text2);
  case StatusKind::LoadedReady:
    return StringVariant::Format(app::strings::status_loaded_ready, status.a, status.b, status.c);
  case StatusKind::GeneratingDemo:
    return StringVariant::Format(app::strings::status_generating_demo, status.a, status.b, status.c);
  case StatusKind::DemoReady: return app::strings::status_demo_ready;
  case StatusKind::EncodingStart: return StringVariant::Format(app::strings::status_encoding_start, status.a);
  case StatusKind::EncodingProgress:
    return StringVariant::Format(app::strings::status_encoding_progress, status.a, status.b);
  case StatusKind::PackFailed: return StringVariant::Format(app::strings::status_pack_failed, status.text1);
  case StatusKind::PackSuccess:
    return StringVariant::Format(
        app::strings::status_pack_success, status.a, status.b, status.c, status.d, status.e, status.kib);
  }
  return app::strings::status_idle;
}

[[huxerui::composable]]
View PrimaryAction(View content) {
  const auto& theme = UseTheme();
  auto style = UseEnvironment<ButtonStyle>();
  const Color bg = theme.colors.primary;
  const Color fg = theme.colors.on_primary;
  style.normal.background = bg;
  style.normal.foreground = fg;
  style.normal.border = Border{.color = Color::Transparent(), .width = 0.0F};
  style.normal.corner_radii = CornerRadii{6.0F};
  style.normal.shadow = Shadow{Color::Transparent(), {}, 0.0F, 0.0F};
  style.label_style = TextStyle{
      .font = Font::System(12.5F).WithWeight(FontWeight::SemiBold),
      .foreground = fg,
  };
  style.minimum_height = 32.0F;
  ThemeDefinition ov;
  ov.Set(style);
  return Theme(ov, std::move(content));
}

[[huxerui::composable]]
View SectionHeading(StringVariant title) {
  const auto& theme = UseTheme();
  return Text(std::move(title))
      .Style(TextStyle{
          .font = Font::System(11.5F).WithWeight(FontWeight::Bold),
          .foreground = theme.colors.on_primary_container,
      });
}

[[huxerui::composable]]
View InspectorRow(StringVariant label, View control) {
  const auto& theme = UseTheme();
  return Row {
    Text(std::move(label))
        .Style(TextStyle{
            .font = Font::System(12.0F),
            .foreground = theme.colors.on_surface_variant,
        })
        .With(Frame{.width = 72.0F}),
    View(control).With(Grow(1.0F)),
  }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center));
}

View StageBackdropCanvas(std::size_t mode, bool dark) {
  return Canvas([mode, dark](PaintContext& paint, Size size) {
    const Rect full{0.0F, 0.0F, size.width, size.height};
    if (mode == 0) {
      constexpr float tile = 16.0F;
      const Color c0 = dark ? Color::Rgb(14, 17, 28) : Color::Rgb(228, 228, 234);
      const Color c1 = dark ? Color::Rgb(23, 27, 42) : Color::Rgb(243, 243, 247);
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
      paint.DrawRect(full, Brush(Color::Rgb(10, 11, 20)));
    } else if (mode == 2) {
      paint.DrawRect(full, Brush(Color::Rgb(248, 248, 250)));
    } else {
      paint.DrawRect(full, Brush(Color::Rgb(22, 101, 52)));
    }
  });
}

[[huxerui::composable]]
View PackerWorkspace(State<bool> dark_mode) {
  const auto& theme = UseTheme();
  const bool is_dark = theme.brightness == ThemeBrightness::Dark;
  auto tasks = UseTaskScope();
  auto controller = UseAlphaVideoController(AlphaVideoControllerOptions{
      .initial_muted = true,
      .keep_last_frame_on_end = true,
  });

  auto input_dir_value = UseState(TextEditingValue{});
  auto output_path_value = UseState(TextEditingValue{.text = DefaultOutputPath(AlphaPackOutputFormat::TencentVapMp4)});
  auto format_index = UseState<std::size_t>(0);
  auto layout_index = UseState<std::size_t>(0);
  auto fps_index = UseState<std::size_t>(1);
  auto dilate_edges = UseState(true);
  auto backdrop_mode = UseState<std::size_t>(0);
  auto pass_through = UseState(true);
  auto drop_hovered = UseState(false);

  auto busy = UseState(false);
  auto progress_value = UseState<std::optional<float>>(std::nullopt);
  auto status_state = UseState(PackerStatus{});
  auto loaded_frames = UseState(std::make_shared<std::vector<Bitmap>>());
  auto loaded_info = UseState(LoadedInfo{});
  auto frame_index = UseState<std::uint32_t>(0);
  const auto set_source = [controller, loaded_frames, loaded_info, frame_index](
                              std::shared_ptr<std::vector<Bitmap>> frames, LoadedKind kind) {
    controller.Clear();
    frame_index = 0;
    loaded_info = LoadedInfo{.kind = kind,
                             .frame_count = static_cast<std::uint32_t>(frames->size()),
                             .width = frames->front().PixelWidth(),
                             .height = frames->front().PixelHeight()};
    loaded_frames = std::move(frames);
  };
  auto bg_clicks = UseState(0);

  const std::size_t cur_fmt_idx = format_index;
  const std::size_t layout_offset = kFormats[cur_fmt_idx] == AlphaPackOutputFormat::SplitMp4 ? 1 : 0;
  const std::size_t cur_layout_idx = std::max(layout_offset, layout_index.Get());
  const std::size_t cur_fps_idx = fps_index;
  const bool cur_dilate = dilate_edges;
  const std::size_t cur_backdrop = backdrop_mode;
  const bool cur_pass_through = pass_through;
  const bool cur_drop_hover = drop_hovered;
  const bool is_busy = busy;
  const std::optional<float> cur_progress = progress_value;
  const PackerStatus cur_status = status_state;
  const LoadedInfo cur_loaded = loaded_info;
  const int cur_bg_clicks = bg_clicks;

  const AlphaVideoStatus player_status = controller.Status();
  const bool has_preview = player_status.phase != AlphaVideoPhase::Empty;
  const bool is_playing = player_status.phase == AlphaVideoPhase::Playing;

  const std::string window_title = UseString(app::strings::app_name);
  const std::string filter_label = UseString(app::strings::picker_filter_name);
  const auto window = UseWindow();
  Lifecycle([window, window_title] { window.SetTitle(window_title); }, window_title);

  auto decode_file_refs = [tasks, set_source, busy, progress_value, status_state](
                              std::vector<FileReference> refs) {
    if (refs.empty()) {
      busy = false;
      progress_value = std::nullopt;
      status_state = PackerStatus{.kind = StatusKind::SelectionCanceled};
      return;
    }
    std::sort(refs.begin(), refs.end(), [](const FileReference& a, const FileReference& b) {
      return NaturalLess(a.Name(), b.Name());
    });

    tasks.Launch([refs = std::move(refs), set_source, busy, progress_value, status_state]() -> Task<void> {
      auto decoded = std::make_shared<std::vector<Bitmap>>();
      decoded->reserve(refs.size());
      for (std::size_t i = 0; i < refs.size(); ++i) {
        progress_value = static_cast<float>(i) / static_cast<float>(refs.size());
        status_state = PackerStatus{
            .kind = StatusKind::DecodingImage,
            .a = static_cast<std::uint32_t>(i + 1),
            .b = static_cast<std::uint32_t>(refs.size()),
        };
        auto bytes_res = co_await refs[i].ReadBytesAsync();
        if (!bytes_res.Succeeded()) {
          busy = false;
          progress_value = std::nullopt;
          status_state = PackerStatus{
              .kind = StatusKind::ReadFailed,
              .text1 = refs[i].Name(),
              .text2 = bytes_res.Error().message,
          };
          co_return;
        }
        try {
          ImageAsset asset = ImageAsset::FromEncoded(std::move(bytes_res).Value());
          decoded->push_back(co_await asset.DecodeAsync());
        } catch (const std::exception& ex) {
          busy = false;
          progress_value = std::nullopt;
          status_state = PackerStatus{
              .kind = StatusKind::DecodeFailed,
              .text1 = refs[i].Name(),
              .text2 = ex.what(),
          };
          co_return;
        }
      }

      const auto count = static_cast<std::uint32_t>(decoded->size());
      const std::uint32_t w = (*decoded)[0].PixelWidth();
      const std::uint32_t h = (*decoded)[0].PixelHeight();
      set_source(decoded, LoadedKind::Sequence);
      busy = false;
      progress_value = std::nullopt;
      status_state = PackerStatus{.kind = StatusKind::LoadedReady, .a = count, .b = w, .c = h};
    });
  };

  auto launch_pack = [tasks, controller, output_path_value, format_index, layout_index, fps_index, dilate_edges, busy,
                      progress_value, status_state](std::shared_ptr<std::vector<Bitmap>> frames_ptr) {
    if (!frames_ptr || frames_ptr->empty()) {
      status_state = PackerStatus{.kind = StatusKind::NeedFrames};
      return;
    }
    const TextEditingValue out_val = output_path_value;
    if (out_val.text.empty()) {
      status_state = PackerStatus{.kind = StatusKind::NeedOutput};
      return;
    }

    AlphaPackOptions opts{};
    opts.output_path = File(out_val.text);
    opts.format = kFormats[std::min<std::size_t>(format_index.Get(), kFormats.size() - 1)];
    opts.layout = kLayouts[std::min<std::size_t>(layout_index.Get(), kLayouts.size() - 1)];
    opts.fps = kFpsChoices[std::min<std::size_t>(fps_index.Get(), kFpsChoices.size() - 1)];
    opts.dilate_transparent_edges = dilate_edges;
    if (opts.format == AlphaPackOutputFormat::SplitMp4 && opts.layout == AlphaPackLayout::VapHalfResAlpha) {
      opts.layout = AlphaPackLayout::AlphaLeftRgbRight;
    }

    busy = true;
    progress_value = 0.0F;
    status_state = PackerStatus{
        .kind = StatusKind::EncodingStart,
        .a = static_cast<std::uint32_t>(frames_ptr->size()),
    };

    tasks.Launch([frames_ptr, opts, controller, busy, progress_value, status_state, tasks]() -> Task<void> {
      const AlphaPackResult pack_res =
          co_await RunWorker([frames_ptr, opts, progress_value, status_state, tasks] {
            return PackBitmapsToAlphaVideo(
                *frames_ptr, opts, [progress_value, status_state, tasks](std::uint32_t done, std::uint32_t total) {
                  tasks.Post([progress_value, status_state, done, total] {
                    progress_value = total > 0 ? static_cast<float>(done) / static_cast<float>(total) : 0.0F;
                    status_state = PackerStatus{.kind = StatusKind::EncodingProgress, .a = done, .b = total};
                  });
                });
          });

      busy = false;
      progress_value = std::nullopt;
      if (!pack_res.succeeded) {
        status_state = PackerStatus{.kind = StatusKind::PackFailed, .text1 = pack_res.error};
        co_return;
      }

      status_state = PackerStatus{
          .kind = StatusKind::PackSuccess,
          .a = pack_res.encoded_frames,
          .b = pack_res.geometry.output_width,
          .c = pack_res.geometry.output_height,
          .d = pack_res.geometry.coded_width,
          .e = pack_res.geometry.coded_height,
          .kib = pack_res.mp4_bytes / 1024U,
          .text1 = pack_res.primary_output->Path(),
      };

      if (pack_res.playback_source && controller.Prepare(*pack_res.playback_source)) {
        controller.Play(0);
      }
    });
  };

  auto run_pack = [busy, loaded_frames, launch_pack]() {
    if (busy.Get()) {
      return;
    }
    const std::shared_ptr<std::vector<Bitmap>> frames_ptr = loaded_frames;
    launch_pack(frames_ptr);
  };

  auto pick_files = [tasks, busy, status_state, filter_label, decode_file_refs]() {
    if (busy.Get()) {
      return;
    }
    std::shared_ptr<FilePicker> picker;
    try {
      picker = UseService<FilePicker>();
    } catch (...) {
      status_state = PackerStatus{.kind = StatusKind::PickerUnavailable};
      return;
    }
    busy = true;
    status_state = PackerStatus{.kind = StatusKind::SelectingFiles};
    tasks.Launch([picker, filter_label, decode_file_refs]() -> Task<void> {
      FilePickerFilter filter{
          .name = filter_label,
          .extensions = {"png", "jpg", "jpeg"},
          .content_types = {"image/png", "image/jpeg"},
      };
      auto refs = co_await picker->OpenFilesAsync(filter);
      decode_file_refs(std::move(refs));
    });
  };

  auto load_folder = [tasks, input_dir_value, set_source, busy, progress_value, status_state]() {
    if (busy.Get()) {
      return;
    }
    const TextEditingValue dir_val = input_dir_value;
    if (dir_val.text.empty()) {
      status_state = PackerStatus{.kind = StatusKind::NeedInputDir};
      return;
    }
    busy = true;
    progress_value = 0.0F;
    status_state = PackerStatus{.kind = StatusKind::ScanningDir};
    tasks.Launch([dir_text = dir_val.text, set_source, busy, progress_value, status_state]() -> Task<void> {
      std::string scan_err;
      const auto files = co_await RunWorker([dir_text, &scan_err] {
        return ScanImageSequenceDirectory(File(dir_text), scan_err);
      });
      if (files.empty()) {
        busy = false;
        progress_value = std::nullopt;
        status_state = scan_err.empty() ? PackerStatus{.kind = StatusKind::NoImagesFound}
                                        : PackerStatus{.kind = StatusKind::PackFailed, .text1 = scan_err};
        co_return;
      }

      auto decoded = std::make_shared<std::vector<Bitmap>>();
      decoded->reserve(files.size());
      for (std::size_t i = 0; i < files.size(); ++i) {
        progress_value = static_cast<float>(i) / static_cast<float>(files.size());
        status_state = PackerStatus{
            .kind = StatusKind::DecodingNamed,
            .a = static_cast<std::uint32_t>(i + 1),
            .b = static_cast<std::uint32_t>(files.size()),
            .text1 = files[i].Name(),
        };
        auto bytes_res = co_await files[i].ReadBytesAsync();
        if (!bytes_res.Succeeded()) {
          busy = false;
          progress_value = std::nullopt;
          status_state = PackerStatus{
              .kind = StatusKind::ReadFailed,
              .text1 = files[i].Name(),
              .text2 = bytes_res.Error().message,
          };
          co_return;
        }
        try {
          ImageAsset asset = ImageAsset::FromEncoded(std::move(bytes_res).Value());
          decoded->push_back(co_await asset.DecodeAsync());
        } catch (const std::exception& ex) {
          busy = false;
          progress_value = std::nullopt;
          status_state = PackerStatus{
              .kind = StatusKind::DecodeFailed,
              .text1 = files[i].Name(),
              .text2 = ex.what(),
          };
          co_return;
        }
      }

      const auto count = static_cast<std::uint32_t>(decoded->size());
      const std::uint32_t w = (*decoded)[0].PixelWidth();
      const std::uint32_t h = (*decoded)[0].PixelHeight();
      set_source(decoded, LoadedKind::Sequence);
      busy = false;
      progress_value = std::nullopt;
      status_state = PackerStatus{.kind = StatusKind::LoadedReady, .a = count, .b = w, .c = h};
    });
  };

  auto generate_demo = [tasks, set_source, busy, status_state, launch_pack](bool auto_export) {
    if (busy.Get()) {
      return;
    }
    busy = true;
    status_state = PackerStatus{.kind = StatusKind::GeneratingDemo, .a = 60U, .b = 384U, .c = 384U};
    tasks.Launch([set_source, busy, status_state, launch_pack, auto_export]() -> Task<void> {
      auto generated = co_await RunWorker([] {
        return std::make_shared<std::vector<Bitmap>>(GenerateDemoSequence(384, 384, 60));
      });
      set_source(generated, LoadedKind::Demo);
      busy = false;
      status_state = PackerStatus{.kind = StatusKind::DemoReady};
      if (auto_export) {
        launch_pack(generated);
      }
    });
  };

  // Unified 40px custom title bar (seamless native caption controls)
  View title_bar = WindowTitleBar {
    Row {
      Image(app::images::brand_alpha)
          .Tint(theme.colors.on_primary_container)
          .With(Frame{.width = 20.0F, .height = 20.0F}),
      Text(app::strings::app_name)
          .Style(TextStyle{
              .font = Font::System(14.0F).WithWeight(FontWeight::SemiBold),
              .foreground = theme.colors.on_surface,
          }),
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),

    Spacer().With(Grow(1.0F)),

    SegmentedButton(
        {app::strings::backdrop_checker, app::strings::backdrop_dark, app::strings::backdrop_light,
         app::strings::backdrop_matte},
        cur_backdrop)
        .OnChanged([backdrop_mode](std::size_t idx) { backdrop_mode = idx; }),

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

  // Compact drop well inside flat inspector
  View drop_content = cur_loaded.kind == LoadedKind::None
      ? View(Column {
          Text(cur_drop_hover ? app::strings::drop_active : app::strings::drop_title)
              .Style(TextStyle{
                  .font = Font::System(12.0F).WithWeight(FontWeight::Medium),
                  .foreground = cur_drop_hover ? theme.colors.primary : theme.colors.on_surface,
              }),
          Text(app::strings::drop_hint)
              .Style(TextStyle{
                  .font = Font::System(11.0F),
                  .foreground = theme.colors.on_surface_variant,
              }),
        }.With(Spacing(2.0F), CrossAlign(CrossAxisAlignment::Center)))
      : View(Row {
          Text::Format(app::strings::loaded_summary, cur_loaded.frame_count, cur_loaded.width, cur_loaded.height)
              .Style(TextStyle{
                  .font = Font::Monospace(12.0F).WithWeight(FontWeight::Medium),
                  .foreground = theme.colors.on_surface,
              })
              .With(Grow(1.0F)),
          Text(cur_loaded.kind == LoadedKind::Demo ? app::strings::loaded_kind_demo : app::strings::loaded_kind_seq)
              .Style(TextStyle{
                  .font = Font::System(11.0F),
                  .foreground = theme.colors.on_surface_variant,
              }),
        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)));

  const auto& frames = *loaded_frames.Get();
  std::vector<View> thumbnails;
  const auto sample_count = std::min<std::size_t>(frames.size(), 5);
  for (std::size_t i = 0; i < sample_count; ++i) {
    const auto& sample = frames[i * frames.size() / sample_count];
    thumbnails.push_back(Image(sample).Fit(ImageFit::Contain).With(Frame{.height = 46.0F}, Grow()));
  }

  View drop_well = Column {
    std::move(drop_content),
    frames.empty() ? View{} : Row(std::move(thumbnails)).With(Spacing(6.0F)),
  }.With(
      Spacing(6.0F),
      Padding(EdgeInsets::Symmetric(12.0F, 12.0F)),
      CrossAlign(cur_loaded.kind == LoadedKind::None ? CrossAxisAlignment::Center : CrossAxisAlignment::Stretch),
      Background{cur_drop_hover ? theme.colors.primary_container : theme.colors.surface_container_low},
      Border{
          .color = cur_drop_hover ? theme.colors.primary : theme.colors.outline,
          .width = 1.0F,
      },
      CornerRadius(6.0F),
      FileDropTarget::Accepts({
          .extensions = {"png", "jpg", "jpeg"},
          .content_types = {"image/png", "image/jpeg"},
          .allows_multiple = true,
      }))
      .On<FileDropEvents::Entered>([drop_hovered](const ExternalDropOffer&, const ExternalDropEvent&) { drop_hovered = true; })
      .On<FileDropEvents::Exited>([drop_hovered](const ExternalDropOffer&, const ExternalDropEvent&) { drop_hovered = false; })
      .On<FileDropEvents::Dropped>([busy, drop_hovered, decode_file_refs](
                                       const std::vector<FileReference>& files, const ExternalDropEvent&) {
        drop_hovered = false;
        if (busy.Get()) {
          return;
        }
        busy = true;
        decode_file_refs(files);
      });

  // Flat docked left inspector (zero cards, zero shadows, crisp 1px section dividers)
  View inspector_body = Column {
    Column {
      SectionHeading(app::strings::section_source),
      std::move(drop_well),
      Row {
        Button(app::strings::btn_pick_files).OnClick(pick_files).With(Enabled{!is_busy}, Grow(1.0F)),
        Button(app::strings::btn_generate_demo)
            .OnClick([generate_demo] { generate_demo(false); })
            .With(Enabled{!is_busy}),
      }.With(Spacing(6.0F)),
      Row {
        TextField(input_dir_value)
            .Placeholder(app::strings::placeholder_input_dir)
            .OnChanged([input_dir_value](const TextEditingValue& next) { input_dir_value = next; })
            .With(Grow(1.0F)),
        Button(app::strings::btn_load_folder).OnClick(load_folder).With(Enabled{!is_busy}),
      }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Center)),
    }.With(Padding(14.0F), Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch)),

    Divider(),

    Column {
      SectionHeading(app::strings::section_encoding),
      InspectorRow(
          app::strings::label_format,
          Select(
              kFormats,
              cur_fmt_idx,
              [](AlphaPackOutputFormat fmt) {
                return Text(FormatResource(fmt)).LineLimit(1).Overflow(TextOverflow::Ellipsis);
              })
              .OnChanged([format_index, output_path_value](std::size_t idx) {
                format_index = idx;
                output_path_value = TextEditingValue{.text = DefaultOutputPath(kFormats[idx])};
              })),
      InspectorRow(
          app::strings::label_layout,
          Select(
              std::span(kLayouts).subspan(layout_offset),
              cur_layout_idx - layout_offset,
              [](AlphaPackLayout lay) {
                return Text(LayoutResource(lay)).LineLimit(1).Overflow(TextOverflow::Ellipsis);
              })
              .OnChanged([layout_index, layout_offset](std::size_t idx) { layout_index = idx + layout_offset; })),
      InspectorRow(
          app::strings::label_fps,
          SegmentedButton({"24", "30", "60"}, cur_fps_idx).OnChanged([fps_index](std::size_t idx) {
            fps_index = idx;
          })),
      Row {
        Text(app::strings::label_edge_bleed)
            .Style(TextStyle{
                .font = Font::System(12.0F),
                .foreground = theme.colors.on_surface_variant,
            })
            .With(Grow(1.0F)),
        Switch(cur_dilate).OnChanged([dilate_edges](bool v) { dilate_edges = v; }),
      }.With(CrossAlign(CrossAxisAlignment::Center)),
    }.With(Padding(14.0F), Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch)),

    Divider(),

    Column {
      SectionHeading(app::strings::section_output),
      TextField(output_path_value)
          .Placeholder(app::strings::placeholder_output_path)
          .OnChanged([output_path_value](const TextEditingValue& next) { output_path_value = next; }),
      PrimaryAction(
          Button(is_busy ? app::strings::btn_exporting : app::strings::btn_export)
              .OnClick(run_pack)
              .With(Enabled{!is_busy})),
      cur_progress ? View(ProgressBar(*cur_progress)) : View{},
      Text(StatusVariant(cur_status))
          .Style(TextStyle{
              .font = Font::System(11.5F),
              .foreground = IsErrorStatus(cur_status.kind) ? theme.colors.error : theme.colors.on_surface_variant,
          }),
    }.With(Padding(14.0F), Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch)),
  }.With(CrossAlign(CrossAxisAlignment::Stretch));

  View left_inspector = ScrollView(std::move(inspector_body))
      .FillViewport()
      .With(
          Frame{.width = 318.0F},
          Background{theme.colors.surface},
          ScrollBar()
      );

  // Quiet centered empty state floating directly over the stage backdrop
  const Color empty_fg = cur_backdrop == 2 ? Color::Rgb(82, 82, 91)
                       : cur_backdrop == 3 ? Color::Rgb(236, 253, 245)
                       : cur_backdrop == 1 ? Color::Rgb(161, 161, 170)
                                           : theme.colors.on_surface_variant;
  View empty_prompt = !has_preview && cur_loaded.kind == LoadedKind::None
      ? View(Column {
          Text(app::strings::empty_hint)
              .Style(TextStyle{
                  .font = Font::System(12.5F),
                  .foreground = empty_fg,
              })
              .Align(TextAlign::Center),
          PrimaryAction(
              Button(app::strings::btn_quickstart)
                  .OnClick([generate_demo] { generate_demo(true); })
                  .With(Enabled{!is_busy})),
        }.With(
            Spacing(12.0F),
            MainAlign(MainAxisAlignment::Center),
            CrossAlign(CrossAxisAlignment::Center)
        ))
      : View{};

  // Subtle underlay target for PassThrough verification
  View underlay_target = player_status.first_frame_rendered
      ? View(Column {
            Button(StringVariant::Format(app::strings::hud_underlay_btn, cur_bg_clicks))
                .OnClick([bg_clicks] { bg_clicks += 1; }),
        }.With(
            MainAlign(MainAxisAlignment::End),
            CrossAlign(CrossAxisAlignment::Start),
            Padding(16.0F)
        ))
      : View{};

  View bottom_bar = Row {
    IconButton(
        is_playing ? app::images::pause : app::images::play,
        is_playing ? app::strings::hud_pause : app::strings::hud_play)
        .OnClick([controller, is_playing] {
          if (is_playing) {
            controller.Pause();
          } else {
            controller.Play(0);
          }
        })
        .With(Enabled{has_preview}),
    IconButton(app::images::stop, app::strings::hud_stop)
        .OnClick([controller] { controller.Stop(false); })
        .With(Enabled{has_preview}),

    Divider(Axis::Vertical).With(Frame{.height = 16.0F}),

    Row {
      Text(app::strings::toggle_pass_through)
          .Style(TextStyle{
              .font = Font::System(11.5F),
              .foreground = theme.colors.on_surface_variant,
          }),
      Switch(cur_pass_through).OnChanged([pass_through](bool v) { pass_through = v; }),
    }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Center)),

    Spacer().With(Grow(1.0F)),

    player_status.metadata
        ? View(Text::Format(
                   app::strings::hud_meta_badge,
                   static_cast<int>(player_status.metadata->output_size.width),
                   static_cast<int>(player_status.metadata->output_size.height),
                   static_cast<int>(player_status.metadata->coded_video_size.width),
                   static_cast<int>(player_status.metadata->coded_video_size.height))
                   .Style(TextStyle{
                       .font = Font::Monospace(11.5F),
                       .foreground = theme.colors.on_surface_variant,
                   }))
        : View{},
  }.With(
      Frame{.height = 38.0F},
      Padding(EdgeInsets::Symmetric(12.0F, 0.0F)),
      Spacing(8.0F),
      CrossAlign(CrossAxisAlignment::Center),
      Background{theme.colors.surface}
  );

  const bool show_source = !player_status.first_frame_rendered && !frames.empty();
  const auto index = show_source ? std::min(frame_index.Get(), cur_loaded.frame_count - 1) : 0U;
  View frame_controls;
  if (show_source) {
    frame_controls = Row {
      Text::Format(app::strings::source_frame, index + 1, cur_loaded.frame_count)
          .Style(TextStyle{.font = Font::Monospace(12.0F), .foreground = theme.colors.on_surface})
          .With(Frame{.min_width = 102.0F}),
      Slider(static_cast<float>(index))
          .Range(0.0F, static_cast<float>(std::max(2U, cur_loaded.frame_count) - 1))
          .Step(1.0F)
          .OnChanged([frame_index](float value) { frame_index = static_cast<std::uint32_t>(value); })
          .With(Grow(), Enabled(cur_loaded.frame_count > 1), Semantics{.label = app::strings::section_source}),
    }.With(Frame{.height = 38.0F}, Spacing(16.0F), Padding(EdgeInsets::Symmetric(16.0F, 0.0F)),
           CrossAlign(CrossAxisAlignment::Center), Background{theme.colors.surface});
  }

  View stage_column = Column {
    Stack {
      StageBackdropCanvas(cur_backdrop, is_dark),
      std::move(underlay_target),
      AlphaVideoView(
          controller,
          AlphaVideoViewOptions{
              .scale_mode = AlphaScaleMode::Contain,
              .hit_test = cur_pass_through ? AlphaHitTestMode::PassThrough : AlphaHitTestMode::Bounds,
          }),
      show_source ? View(Image(frames[index]).Fit(ImageFit::Contain)) : View{},
      std::move(empty_prompt),
    }.With(Grow(1.0F), Align(HorizontalAlignment::Stretch, VerticalAlignment::Stretch)),
    Divider(),
    show_source ? std::move(frame_controls) : std::move(bottom_bar),
  }.With(Grow(1.0F), CrossAlign(CrossAxisAlignment::Stretch));

  return Column {
    std::move(title_bar),
    Divider(),
    Row {
      std::move(left_inspector),
      Divider(Axis::Vertical),
      std::move(stage_column),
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
      Scope([dark_mode] { return PackerWorkspace(dark_mode); }));
}

const Application application{
    App,
    {
        .window = {
            .title = "AlphaVideo Packer",
            .initial_size = {1160.0F, 720.0F},
            .minimum_size = Size{860.0F, 540.0F},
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
