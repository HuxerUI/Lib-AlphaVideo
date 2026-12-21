#include "compositor/compositor.h"
#include "compositor/cpu_compositor.h"

#include <gtk/gtk.h>
#include <huxerui/linux/external_texture.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace huxerui::alphavideo::detail {

namespace {

constexpr const char* kGskAlphaGlShaderSource = R"GLSL(
uniform sampler2D u_texture1;
uniform vec4 u_rgb_uv;
uniform vec4 u_rgb_clamp;
uniform vec4 u_alpha_uv;
uniform vec4 u_alpha_clamp;
uniform vec4 u_options; // x: premultiplied, y: alpha_cutoff, z: flip_v, w: unused

void mainImage(out vec4 fragColor, in vec2 fragCoord, in vec2 resolution, in vec2 uv) {
  vec2 rgb_coord = clamp(u_rgb_uv.xy + uv * u_rgb_uv.zw, u_rgb_clamp.xy, u_rgb_clamp.zw);
  vec2 alpha_coord = clamp(u_alpha_uv.xy + uv * u_alpha_uv.zw, u_alpha_clamp.xy, u_alpha_clamp.zw);
  if (u_options.z > 0.5) {
    rgb_coord.y = 1.0 - rgb_coord.y;
    alpha_coord.y = 1.0 - alpha_coord.y;
  }

  vec3 rgb = GskTexture(u_texture1, rgb_coord).rgb;
  vec3 alpha_rgb = GskTexture(u_texture1, alpha_coord).rgb;
  float a = clamp(dot(alpha_rgb, vec3(0.2126, 0.7152, 0.0722)), 0.0, 1.0);
  if (a <= u_options.y) {
    fragColor = vec4(0.0, 0.0, 0.0, 0.0);
    return;
  }
  vec3 out_rgb = (u_options.x > 0.5) ? min(rgb, vec3(a)) : (rgb * a);
  fragColor = vec4(out_rgb, a);
}
)GLSL";

class LinuxGtkAlphaCompositor final : public AlphaCompositor {
public:
  LinuxGtkAlphaCompositor() = default;
  ~LinuxGtkAlphaCompositor() override {
    Reset();
    ReleaseGskResources();
  }

  CompositeResult Composite(
      const ExternalTexture& source,
      const AlphaVideoSource& spec,
      const std::optional<ParsedAlphaDescriptor>& parsed_metadata) override {
    std::shared_ptr<const linux::GdkFrame> frame;
    if (const auto* gdk_source = dynamic_cast<const linux::GdkTexture*>(&source)) {
      frame = gdk_source->AcquireFrame();
    } else if (const auto* gl_source = dynamic_cast<const linux::GlTexture*>(&source)) {
      frame = gl_source->AcquireFrame();
    } else {
      return CompositeResult{
          .status = CompositeStatus::Failed,
          .error = "Linux AlphaCompositor expects a linux::GdkTexture or linux::GlTexture source",
      };
    }

    if (!frame) {
      return CompositeResult{.status = CompositeStatus::NoFrame};
    }
    ::GdkTexture* src_gdk = frame->Texture();
    if (!src_gdk) {
      return CompositeResult{.status = CompositeStatus::NoFrame};
    }

    const int src_w = gdk_texture_get_width(src_gdk);
    const int src_h = gdk_texture_get_height(src_gdk);
    const auto resolved = ResolveCompositeParams(src_w, src_h, spec, parsed_metadata);
    if (!resolved.Succeeded()) {
      return CompositeResult{.status = CompositeStatus::Failed, .error = resolved.error};
    }
    const ResolvedCompositeParams& params = *resolved.params;

    EnsureOutputTexture(params.output_width, params.output_height);
    const bool flip_v = (frame->TextureOrigin() == linux::GlTexture::Origin::BottomLeft);

    ::GdkTexture* out_gdk = TryCompositeWithGskGl(src_gdk, src_w, src_h, params, flip_v);
    if (!out_gdk) {
      std::string cpu_err;
      out_gdk = CompositeWithCpuFallback(src_gdk, src_w, src_h, params, flip_v, cpu_err);
      if (!out_gdk) {
        return CompositeResult{.status = CompositeStatus::Failed, .error = std::move(cpu_err)};
      }
    }

    try {
      output_texture_->Publish(out_gdk);
      g_object_unref(out_gdk);
    } catch (const std::exception& ex) {
      g_object_unref(out_gdk);
      return CompositeResult{
          .status = CompositeStatus::Failed,
          .error = std::string("linux::GdkTexture::Publish failed: ") + ex.what(),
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
    src_rgba_.clear();
    flipped_rgba_.clear();
    dst_rgba_.clear();
  }

private:
  void ReleaseGskResources() noexcept {
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    if (gsk_shader_) {
      g_object_unref(gsk_shader_);
      gsk_shader_ = nullptr;
    }
    if (gsk_renderer_) {
      gsk_renderer_unrealize(gsk_renderer_);
      g_object_unref(gsk_renderer_);
      gsk_renderer_ = nullptr;
    }
    G_GNUC_END_IGNORE_DEPRECATIONS
    gsk_probed_ = false;
    gsk_available_ = false;
  }

  void EnsureOutputTexture(int width, int height) {
    if (output_texture_ && dst_w_ == width && dst_h_ == height) {
      return;
    }
    if (output_texture_) {
      output_texture_->Finish();
      output_texture_.reset();
    }
    output_texture_ = std::make_shared<linux::GdkTexture>(
        Size{static_cast<float>(width), static_cast<float>(height)});
    dst_w_ = width;
    dst_h_ = height;
  }

  bool ProbeGskGl() {
    if (gsk_probed_) {
      return gsk_available_;
    }
    gsk_probed_ = true;
    gsk_available_ = false;

    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    GdkDisplay* display = gdk_display_get_default();
    if (!display) {
      return false;
    }

    GskRenderer* renderer = gsk_gl_renderer_new();
    if (!renderer) {
      return false;
    }

    GError* err = nullptr;
    if (!gsk_renderer_realize_for_display(renderer, display, &err)) {
      if (err) {
        g_error_free(err);
      }
      g_object_unref(renderer);
      return false;
    }

    GBytes* source_bytes = g_bytes_new_static(kGskAlphaGlShaderSource, std::strlen(kGskAlphaGlShaderSource));
    GskGLShader* shader = gsk_gl_shader_new_from_bytes(source_bytes);
    g_bytes_unref(source_bytes);
    if (!shader) {
      gsk_renderer_unrealize(renderer);
      g_object_unref(renderer);
      return false;
    }

    if (!gsk_gl_shader_compile(shader, renderer, &err)) {
      if (err) {
        g_error_free(err);
      }
      g_object_unref(shader);
      gsk_renderer_unrealize(renderer);
      g_object_unref(renderer);
      return false;
    }

    gsk_renderer_ = renderer;
    gsk_shader_ = shader;
    gsk_available_ = true;
    G_GNUC_END_IGNORE_DEPRECATIONS
    return true;
  }

  ::GdkTexture* TryCompositeWithGskGl(
      ::GdkTexture* src_gdk,
      int src_w,
      int src_h,
      const ResolvedCompositeParams& params,
      bool flip_v) {
    if (!ProbeGskGl()) {
      return nullptr;
    }

    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    graphene_rect_t out_bounds =
        GRAPHENE_RECT_INIT(0.0F, 0.0F, static_cast<float>(params.output_width), static_cast<float>(params.output_height));
    graphene_rect_t src_bounds =
        GRAPHENE_RECT_INIT(0.0F, 0.0F, static_cast<float>(src_w), static_cast<float>(src_h));

    GskRenderNode* child = gsk_texture_node_new(src_gdk, &src_bounds);
    if (!child) {
      return nullptr;
    }

    graphene_vec4_t rgb_uv;
    graphene_vec4_init(&rgb_uv, params.rgb_uv.x, params.rgb_uv.y, params.rgb_uv.width, params.rgb_uv.height);
    graphene_vec4_t rgb_clamp;
    graphene_vec4_init(&rgb_clamp, params.rgb_uv_min.x, params.rgb_uv_min.y, params.rgb_uv_max.x, params.rgb_uv_max.y);
    graphene_vec4_t alpha_uv;
    graphene_vec4_init(&alpha_uv, params.alpha_uv.x, params.alpha_uv.y, params.alpha_uv.width, params.alpha_uv.height);
    graphene_vec4_t alpha_clamp;
    graphene_vec4_init(
        &alpha_clamp, params.alpha_uv_min.x, params.alpha_uv_min.y, params.alpha_uv_max.x, params.alpha_uv_max.y);
    graphene_vec4_t options;
    graphene_vec4_init(
        &options,
        params.color_mode == AlphaColorMode::Premultiplied ? 1.0F : 0.0F,
        params.alpha_cutoff,
        flip_v ? 1.0F : 0.0F,
        0.0F);

    GBytes* args = gsk_gl_shader_format_args(
        gsk_shader_,
        "u_rgb_uv", &rgb_uv,
        "u_rgb_clamp", &rgb_clamp,
        "u_alpha_uv", &alpha_uv,
        "u_alpha_clamp", &alpha_clamp,
        "u_options", &options,
        nullptr);

    GskRenderNode* children[1] = {child};
    GskRenderNode* shader_node = gsk_gl_shader_node_new(gsk_shader_, &out_bounds, args, children, 1);
    g_bytes_unref(args);
    gsk_render_node_unref(child);
    if (!shader_node) {
      return nullptr;
    }

    ::GdkTexture* rendered = gsk_renderer_render_texture(gsk_renderer_, shader_node, &out_bounds);
    gsk_render_node_unref(shader_node);
    G_GNUC_END_IGNORE_DEPRECATIONS

    if (!rendered) {
      ReleaseGskResources();
      gsk_probed_ = true;
      gsk_available_ = false;
    }
    return rendered;
  }

  ::GdkTexture* CompositeWithCpuFallback(
      ::GdkTexture* src_gdk,
      int src_w,
      int src_h,
      const ResolvedCompositeParams& params,
      bool flip_v,
      std::string& error) {
    const std::size_t src_stride = static_cast<std::size_t>(src_w) * 4U;
    const std::size_t src_bytes = src_stride * static_cast<std::size_t>(src_h);
    src_rgba_.resize(src_bytes);

    GdkTextureDownloader* downloader = gdk_texture_downloader_new(src_gdk);
    if (!downloader) {
      error = "gdk_texture_downloader_new failed";
      return nullptr;
    }
    gdk_texture_downloader_set_format(downloader, GDK_MEMORY_R8G8B8A8);
    gdk_texture_downloader_download_into(
        downloader, reinterpret_cast<guchar*>(src_rgba_.data()), src_stride);
    gdk_texture_downloader_free(downloader);

    const std::uint8_t* sample_src = src_rgba_.data();
    if (flip_v) {
      flipped_rgba_.resize(src_bytes);
      for (int y = 0; y < src_h; ++y) {
        const std::size_t dst_row = static_cast<std::size_t>(src_h - 1 - y) * src_stride;
        const std::size_t src_row = static_cast<std::size_t>(y) * src_stride;
        std::memcpy(flipped_rgba_.data() + dst_row, src_rgba_.data() + src_row, src_stride);
      }
      sample_src = flipped_rgba_.data();
    }

    const std::size_t dst_stride = static_cast<std::size_t>(params.output_width) * 4U;
    const std::size_t dst_bytes = dst_stride * static_cast<std::size_t>(params.output_height);
    dst_rgba_.resize(dst_bytes);

    CompositeCpuPixels(
        std::as_bytes(std::span<const std::uint8_t>(sample_src, src_bytes)),
        src_stride,
        CpuPixelOrder::Rgba8888,
        std::as_writable_bytes(std::span<std::uint8_t>(dst_rgba_.data(), dst_rgba_.size())),
        dst_stride,
        CpuPixelOrder::Rgba8888,
        /*dst_premultiplied=*/true,
        params);

    GBytes* bytes = g_bytes_new(dst_rgba_.data(), dst_rgba_.size());
    if (!bytes) {
      error = "g_bytes_new failed for Linux alpha composite output";
      return nullptr;
    }
    ::GdkTexture* out_gdk = gdk_memory_texture_new(
        params.output_width,
        params.output_height,
        GDK_MEMORY_R8G8B8A8_PREMULTIPLIED,
        bytes,
        dst_stride);
    g_bytes_unref(bytes);
    if (!out_gdk) {
      error = "gdk_memory_texture_new failed";
      return nullptr;
    }
    return out_gdk;
  }

  GskRenderer* gsk_renderer_ = nullptr;
  GskGLShader* gsk_shader_ = nullptr;
  bool gsk_probed_ = false;
  bool gsk_available_ = false;

  std::vector<std::uint8_t> src_rgba_;
  std::vector<std::uint8_t> flipped_rgba_;
  std::vector<std::uint8_t> dst_rgba_;

  int dst_w_ = 0;
  int dst_h_ = 0;
  std::shared_ptr<linux::GdkTexture> output_texture_;
};

} // namespace

std::unique_ptr<AlphaCompositor> CreatePlatformCompositor() {
  return std::make_unique<LinuxGtkAlphaCompositor>();
}

} // namespace huxerui::alphavideo::detail
