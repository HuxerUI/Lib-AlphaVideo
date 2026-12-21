#include "compositor/compositor.h"

#include <emscripten/val.h>
#include <huxerui/web/external_texture.h>

#include <memory>
#include <stdexcept>
#include <string>

namespace huxerui::alphavideo::detail {

namespace {

struct VideoFrameGuard {
  emscripten::val frame = emscripten::val::undefined();
  ~VideoFrameGuard() {
    if (!frame.isUndefined() && !frame.isNull()) {
      try {
        frame.call<void>("close");
      } catch (...) {
      }
    }
  }
};

class WebAlphaCompositor final : public AlphaCompositor {
public:
  WebAlphaCompositor() = default;
  ~WebAlphaCompositor() override {
    Reset();
    if (handle_ > 0) {
      try {
        auto helper = emscripten::val::global("__huxeruiAlphaVideoCompositor");
        if (!helper.isUndefined() && !helper.isNull()) {
          helper.call<void>("destroy", handle_);
        }
      } catch (...) {
      }
      handle_ = 0;
    }
  }

  CompositeResult Composite(
      const ExternalTexture& source,
      const AlphaVideoSource& spec,
      const std::optional<ParsedAlphaDescriptor>& parsed_metadata) override {
    const auto* vf_source = dynamic_cast<const web::VideoFrameTexture*>(&source);
    if (!vf_source) {
      return CompositeResult{
          .status = CompositeStatus::Failed,
          .error = "Web AlphaCompositor expects a huxerui::web::VideoFrameTexture source",
      };
    }

    VideoFrameGuard src_guard{vf_source->AcquireFrame()};
    if (src_guard.frame.isUndefined()) {
      return CompositeResult{.status = CompositeStatus::NoFrame};
    }
    if (src_guard.frame.isNull()) {
      return CompositeResult{
          .status = CompositeStatus::Failed,
          .error = "web::VideoFrameTexture::AcquireFrame returned null",
      };
    }

    int src_w = src_guard.frame["displayWidth"].isNumber() ? src_guard.frame["displayWidth"].as<int>() : 0;
    int src_h = src_guard.frame["displayHeight"].isNumber() ? src_guard.frame["displayHeight"].as<int>() : 0;
    if (src_w <= 0 || src_h <= 0) {
      src_w = src_guard.frame["codedWidth"].isNumber() ? src_guard.frame["codedWidth"].as<int>() : 0;
      src_h = src_guard.frame["codedHeight"].isNumber() ? src_guard.frame["codedHeight"].as<int>() : 0;
    }

    const auto resolved = ResolveCompositeParams(src_w, src_h, spec, parsed_metadata);
    if (!resolved.Succeeded()) {
      return CompositeResult{.status = CompositeStatus::Failed, .error = resolved.error};
    }
    const ResolvedCompositeParams& params = *resolved.params;

    auto helper = emscripten::val::global("__huxeruiAlphaVideoCompositor");
    if (helper.isUndefined() || helper.isNull()) {
      return CompositeResult{
          .status = CompositeStatus::Failed,
          .error = "Web AlphaCompositor JS runtime (__huxeruiAlphaVideoCompositor) is not loaded",
      };
    }

    if (handle_ <= 0) {
      handle_ = helper.call<int>("create");
    }

    EnsureOutputTexture(params.output_width, params.output_height);

    VideoFrameGuard dst_guard;
    try {
      dst_guard.frame = helper.call<emscripten::val>(
          "composite",
          handle_,
          src_guard.frame,
          params.output_width,
          params.output_height,
          params.rgb_uv.x,
          params.rgb_uv.y,
          params.rgb_uv.width,
          params.rgb_uv.height,
          params.rgb_uv_min.x,
          params.rgb_uv_min.y,
          params.rgb_uv_max.x,
          params.rgb_uv_max.y,
          params.alpha_uv.x,
          params.alpha_uv.y,
          params.alpha_uv.width,
          params.alpha_uv.height,
          params.alpha_uv_min.x,
          params.alpha_uv_min.y,
          params.alpha_uv_max.x,
          params.alpha_uv_max.y,
          params.color_mode == AlphaColorMode::Premultiplied ? 1.0F : 0.0F,
          params.alpha_cutoff);
    } catch (const std::exception& ex) {
      return CompositeResult{
          .status = CompositeStatus::Failed,
          .error = std::string("WebGL alpha composite failed: ") + ex.what(),
      };
    }

    if (dst_guard.frame.isUndefined() || dst_guard.frame.isNull()) {
      return CompositeResult{
          .status = CompositeStatus::Failed,
          .error = "WebGL alpha composite returned an empty VideoFrame",
      };
    }

    try {
      output_texture_->Publish(dst_guard.frame);
    } catch (const std::exception& ex) {
      return CompositeResult{
          .status = CompositeStatus::Failed,
          .error = std::string("web::VideoFrameTexture::Publish failed: ") + ex.what(),
      };
    }

    return CompositeResult{
        .status = CompositeStatus::Published,
        .output = output_texture_,
        .resolved = params,
    };
  }

  void Reset() noexcept override {
    if (output_texture_) {
      output_texture_->Finish();
      output_texture_.reset();
    }
    dst_w_ = 0;
    dst_h_ = 0;
    if (handle_ > 0) {
      try {
        auto helper = emscripten::val::global("__huxeruiAlphaVideoCompositor");
        if (!helper.isUndefined() && !helper.isNull()) {
          helper.call<void>("reset", handle_);
        }
      } catch (...) {
      }
    }
  }

private:
  void EnsureOutputTexture(int width, int height) {
    if (output_texture_ && dst_w_ == width && dst_h_ == height) {
      return;
    }
    if (output_texture_) {
      output_texture_->Finish();
      output_texture_.reset();
    }
    output_texture_ = std::make_shared<web::VideoFrameTexture>(
        Size{static_cast<float>(width), static_cast<float>(height)});
    dst_w_ = width;
    dst_h_ = height;
  }

  int handle_ = 0;
  int dst_w_ = 0;
  int dst_h_ = 0;
  std::shared_ptr<web::VideoFrameTexture> output_texture_;
};

} // namespace

std::unique_ptr<AlphaCompositor> CreatePlatformCompositor() {
  return std::make_unique<WebAlphaCompositor>();
}

} // namespace huxerui::alphavideo::detail
