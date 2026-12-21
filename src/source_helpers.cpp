#include <huxerui/alphavideo.h>

namespace huxerui::alphavideo {

AlphaVideoSource AlphaVideoSource::FromFile(File file, AlphaPacking packing, AlphaColorMode color_mode) {
  return AlphaVideoSource{
      .input = std::move(file),
      .packing = packing,
      .color_mode = color_mode,
  };
}

AlphaVideoSource AlphaVideoSource::FromFile(File file, AlphaRegionLayout custom_layout, AlphaColorMode color_mode) {
  return AlphaVideoSource{
      .input = std::move(file),
      .packing = AlphaPacking::Custom,
      .custom_layout = custom_layout,
      .color_mode = color_mode,
  };
}

AlphaVideoSource AlphaVideoSource::FromFileReference(
    FileReference reference, AlphaPacking packing, AlphaColorMode color_mode) {
  return AlphaVideoSource{
      .input = AlphaFileReference(std::move(reference)),
      .packing = packing,
      .color_mode = color_mode,
  };
}

AlphaVideoSource AlphaVideoSource::FromHttp(
    media::MediaHttpSource http_source, AlphaPacking packing, AlphaColorMode color_mode) {
  return AlphaVideoSource{
      .input = std::move(http_source),
      .packing = packing,
      .color_mode = color_mode,
  };
}

AlphaVideoSource AlphaVideoSource::FromResource(
    RawResource resource, AlphaPacking packing, AlphaColorMode color_mode) {
  return AlphaVideoSource{
      .input = std::move(resource),
      .packing = packing,
      .color_mode = color_mode,
  };
}

AlphaVideoSource AlphaVideoSource::FromAsset(RawAsset asset, AlphaPacking packing, AlphaColorMode color_mode) {
  return AlphaVideoSource{
      .input = std::move(asset),
      .packing = packing,
      .color_mode = color_mode,
  };
}

AlphaVideoSource AlphaVideoSource::FromAlphaPlayerPackage(
    File config_or_directory, AlphaOrientationPreference orientation, AlphaColorMode color_mode) {
  return AlphaVideoSource{
      .input = AlphaPlayerPackageSource{.config_or_directory = std::move(config_or_directory), .orientation = orientation},
      .packing = AlphaPacking::Auto,
      .color_mode = color_mode,
  };
}

AlphaVideoViewOptions AlphaVideoViewOptions::FromAlphaPlayerAlign(int align) noexcept {
  AlphaVideoViewOptions options;
  switch (align) {
  case 0: // ScaleToFill
    options.scale_mode = AlphaScaleMode::Fill;
    break;
  case 1: // ScaleAspectFitCenter
    options.scale_mode = AlphaScaleMode::Contain;
    break;
  case 2: // ScaleAspectFill
    options.scale_mode = AlphaScaleMode::Cover;
    break;
  case 3: // TopFill
    options.scale_mode = AlphaScaleMode::FitWidth;
    options.vertical_alignment = VerticalAlignment::Start;
    break;
  case 4: // BottomFill
    options.scale_mode = AlphaScaleMode::FitWidth;
    options.vertical_alignment = VerticalAlignment::End;
    break;
  case 5: // LeftFill
    options.scale_mode = AlphaScaleMode::FitHeight;
    options.horizontal_alignment = HorizontalAlignment::Start;
    break;
  case 6: // RightFill
    options.scale_mode = AlphaScaleMode::FitHeight;
    options.horizontal_alignment = HorizontalAlignment::End;
    break;
  case 7: // TopFit
    options.scale_mode = AlphaScaleMode::Contain;
    options.vertical_alignment = VerticalAlignment::Start;
    break;
  case 8: // BottomFit
    options.scale_mode = AlphaScaleMode::Contain;
    options.vertical_alignment = VerticalAlignment::End;
    break;
  case 9: // LeftFit
    options.scale_mode = AlphaScaleMode::Contain;
    options.horizontal_alignment = HorizontalAlignment::Start;
    break;
  case 10: // RightFit
    options.scale_mode = AlphaScaleMode::Contain;
    options.horizontal_alignment = HorizontalAlignment::End;
    break;
  default:
    options.scale_mode = AlphaScaleMode::Fill;
    break;
  }
  return options;
}

} // namespace huxerui::alphavideo
