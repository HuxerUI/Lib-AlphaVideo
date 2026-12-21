#import <CoreFoundation/CoreFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#import <huxerui/macos/external_texture.h>

#include "compositor/compositor.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>

namespace huxerui::alphavideo::detail {

namespace {

struct MacOsMetalAlphaParams {
  float rgb_uv[4];
  float rgb_clamp[4];
  float alpha_uv[4];
  float alpha_clamp[4];
  float options[4]; // x: premultiplied, y: alpha_cutoff, z: flip_v (0/1), w: full_range_nv12 (0/1)
};

NSString* const kMacOsMetalAlphaShaderSource = @R"MSL(
#include <metal_stdlib>
using namespace metal;

struct MacOsMetalAlphaParams {
  float4 rgb_uv;
  float4 rgb_clamp;
  float4 alpha_uv;
  float4 alpha_clamp;
  float4 options;
};

kernel void alpha_composite_rgba(
    texture2d<float, access::sample> src [[texture(0)]],
    texture2d<float, access::write> dst [[texture(1)]],
    constant MacOsMetalAlphaParams& p [[buffer(0)]],
    uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= dst.get_width() || gid.y >= dst.get_height()) {
    return;
  }
  constexpr sampler linear_clamp(coord::normalized, address::clamp_to_edge, filter::linear);
  float2 uv = (float2(gid) + 0.5f) / float2(dst.get_width(), dst.get_height());
  float2 rgb_coord = clamp(p.rgb_uv.xy + uv * p.rgb_uv.zw, p.rgb_clamp.xy, p.rgb_clamp.zw);
  float2 alpha_coord = clamp(p.alpha_uv.xy + uv * p.alpha_uv.zw, p.alpha_clamp.xy, p.alpha_clamp.zw);
  if (p.options.z > 0.5f) {
    rgb_coord.y = 1.0f - rgb_coord.y;
    alpha_coord.y = 1.0f - alpha_coord.y;
  }

  float3 rgb = src.sample(linear_clamp, rgb_coord).rgb;
  float3 alpha_rgb = src.sample(linear_clamp, alpha_coord).rgb;
  float a = clamp(dot(alpha_rgb, float3(0.2126f, 0.7152f, 0.0722f)), 0.0f, 1.0f);
  if (a <= p.options.y) {
    dst.write(float4(0.0f, 0.0f, 0.0f, 0.0f), gid);
    return;
  }
  float3 out_rgb = (p.options.x > 0.5f) ? min(rgb, float3(a)) : (rgb * a);
  dst.write(float4(out_rgb, a), gid);
}

kernel void alpha_composite_nv12(
    texture2d<float, access::sample> y_plane [[texture(0)]],
    texture2d<float, access::sample> cbcr_plane [[texture(1)]],
    texture2d<float, access::write> dst [[texture(2)]],
    constant MacOsMetalAlphaParams& p [[buffer(0)]],
    uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= dst.get_width() || gid.y >= dst.get_height()) {
    return;
  }
  constexpr sampler linear_clamp(coord::normalized, address::clamp_to_edge, filter::linear);
  float2 uv = (float2(gid) + 0.5f) / float2(dst.get_width(), dst.get_height());
  float2 rgb_coord = clamp(p.rgb_uv.xy + uv * p.rgb_uv.zw, p.rgb_clamp.xy, p.rgb_clamp.zw);
  float2 alpha_coord = clamp(p.alpha_uv.xy + uv * p.alpha_uv.zw, p.alpha_clamp.xy, p.alpha_clamp.zw);
  if (p.options.z > 0.5f) {
    rgb_coord.y = 1.0f - rgb_coord.y;
    alpha_coord.y = 1.0f - alpha_coord.y;
  }

  float raw_y = y_plane.sample(linear_clamp, rgb_coord).r;
  float2 raw_cbcr = cbcr_plane.sample(linear_clamp, rgb_coord).rg;
  float raw_alpha_y = y_plane.sample(linear_clamp, alpha_coord).r;

  float y = raw_y;
  float cb = raw_cbcr.x - 0.5f;
  float cr = raw_cbcr.y - 0.5f;
  float a = raw_alpha_y;
  if (p.options.w < 0.5f) {
    y = clamp((raw_y - (16.0f / 255.0f)) * (255.0f / 219.0f), 0.0f, 1.0f);
    cb = (raw_cbcr.x - (128.0f / 255.0f)) * (255.0f / 224.0f);
    cr = (raw_cbcr.y - (128.0f / 255.0f)) * (255.0f / 224.0f);
    a = clamp((raw_alpha_y - (16.0f / 255.0f)) * (255.0f / 219.0f), 0.0f, 1.0f);
  }

  float3 rgb = clamp(float3(
      y + 1.5748f * cr,
      y - 0.187324f * cb - 0.468124f * cr,
      y + 1.8556f * cb), 0.0f, 1.0f);
  if (a <= p.options.y) {
    dst.write(float4(0.0f, 0.0f, 0.0f, 0.0f), gid);
    return;
  }
  float3 out_rgb = (p.options.x > 0.5f) ? min(rgb, float3(a)) : (rgb * a);
  dst.write(float4(out_rgb, a), gid);
}
)MSL";

struct CvPixelBufferGuard {
  CVPixelBufferRef ref = nullptr;
  ~CvPixelBufferGuard() {
    if (ref) {
      CVPixelBufferRelease(ref);
    }
  }
};

struct CvMetalTextureGuard {
  CVMetalTextureRef ref = nullptr;
  ~CvMetalTextureGuard() {
    if (ref) {
      CFRelease(ref);
    }
  }
};

class MacOsMetalAlphaCompositor final : public AlphaCompositor {
public:
  MacOsMetalAlphaCompositor() = default;
  ~MacOsMetalAlphaCompositor() override {
    Reset();
    ReleaseDevice();
  }

  CompositeResult Composite(
      const ExternalTexture& source,
      const AlphaVideoSource& spec,
      const std::optional<ParsedAlphaDescriptor>& parsed_metadata) override {
    @autoreleasepool {
      if (const auto* pb_tex = dynamic_cast<const macos::PixelBufferTexture*>(&source)) {
        return CompositePixelBuffer(*pb_tex, spec, parsed_metadata);
      }
      if (const auto* mtl_tex = dynamic_cast<const macos::MetalTexture*>(&source)) {
        return CompositeMetalTexture(*mtl_tex, spec, parsed_metadata);
      }
      return CompositeResult{
          .status = CompositeStatus::Failed,
          .error = "macOS AlphaCompositor expects a macos::PixelBufferTexture or macos::MetalTexture source",
      };
    }
  }

  void Reset() noexcept override {
    @autoreleasepool {
      if (output_texture_) {
        output_texture_->Finish();
        output_texture_.reset();
      }
      dst_tex_ = nil;
      dst_w_ = 0;
      dst_h_ = 0;
      cpu_upload_tex_ = nil;
      cpu_upload_w_ = 0;
      cpu_upload_h_ = 0;
      if (tex_cache_) {
        CVMetalTextureCacheFlush(tex_cache_, 0);
      }
    }
  }

private:
  void ReleaseDevice() noexcept {
    @autoreleasepool {
      Reset();
      if (tex_cache_) {
        CFRelease(tex_cache_);
        tex_cache_ = nullptr;
      }
      nv12_pipeline_ = nil;
      rgba_pipeline_ = nil;
      command_queue_ = nil;
      device_ = nil;
    }
  }

  bool EnsureDevice(id<MTLDevice> preferred_device, std::string& error) {
    id<MTLDevice> target_device = preferred_device ? preferred_device : MTLCreateSystemDefaultDevice();
    if (!target_device) {
      error = "No Metal GPU device available on macOS";
      return false;
    }

    if (device_ == target_device && command_queue_ && rgba_pipeline_ && nv12_pipeline_ && tex_cache_) {
      return true;
    }

    ReleaseDevice();
    device_ = target_device;
    command_queue_ = [device_ newCommandQueue];
    if (!command_queue_) {
      error = "Failed to create macOS Metal command queue";
      ReleaseDevice();
      return false;
    }

    NSError* ns_err = nil;
    id<MTLLibrary> lib = [device_ newLibraryWithSource:kMacOsMetalAlphaShaderSource options:nil error:&ns_err];
    if (!lib) {
      error = std::string("Failed to compile macOS Metal alpha shader: ") +
              (ns_err ? ns_err.localizedDescription.UTF8String : "unknown error");
      ReleaseDevice();
      return false;
    }

    id<MTLFunction> rgba_fn = [lib newFunctionWithName:@"alpha_composite_rgba"];
    id<MTLFunction> nv12_fn = [lib newFunctionWithName:@"alpha_composite_nv12"];
    if (!rgba_fn || !nv12_fn) {
      error = "macOS Metal alpha shader entrypoints were not found";
      ReleaseDevice();
      return false;
    }

    rgba_pipeline_ = [device_ newComputePipelineStateWithFunction:rgba_fn error:&ns_err];
    if (!rgba_pipeline_) {
      error = std::string("Failed to create macOS RGBA compute pipeline: ") +
              (ns_err ? ns_err.localizedDescription.UTF8String : "unknown error");
      ReleaseDevice();
      return false;
    }

    nv12_pipeline_ = [device_ newComputePipelineStateWithFunction:nv12_fn error:&ns_err];
    if (!nv12_pipeline_) {
      error = std::string("Failed to create macOS NV12 compute pipeline: ") +
              (ns_err ? ns_err.localizedDescription.UTF8String : "unknown error");
      ReleaseDevice();
      return false;
    }

    const CVReturn cv_res = CVMetalTextureCacheCreate(kCFAllocatorDefault, nullptr, device_, nullptr, &tex_cache_);
    if (cv_res != kCVReturnSuccess || !tex_cache_) {
      error = "CVMetalTextureCacheCreate failed on macOS with status " + std::to_string(cv_res);
      ReleaseDevice();
      return false;
    }

    return true;
  }

  bool EnsureOutputTarget(int width, int height, std::string& error) {
    if (dst_tex_ && output_texture_ && dst_w_ == width && dst_h_ == height) {
      return true;
    }
    if (output_texture_) {
      output_texture_->Finish();
      output_texture_.reset();
    }
    dst_tex_ = nil;
    dst_w_ = 0;
    dst_h_ = 0;

    MTLTextureDescriptor* desc = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                     width:static_cast<NSUInteger>(width)
                                    height:static_cast<NSUInteger>(height)
                                 mipmapped:NO];
    desc.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
    desc.storageMode = MTLStorageModePrivate;

    dst_tex_ = [device_ newTextureWithDescriptor:desc];
    if (!dst_tex_) {
      error = "Failed to allocate macOS Metal composite output texture";
      return false;
    }

    output_texture_ = std::make_shared<macos::MetalTexture>(
        Size{static_cast<float>(width), static_cast<float>(height)});
    dst_w_ = width;
    dst_h_ = height;
    return true;
  }

  id<MTLTexture> UploadCpuBgraPixelBuffer(CVPixelBufferRef pb, int width, int height, std::string& error) {
    if (!cpu_upload_tex_ || cpu_upload_w_ != width || cpu_upload_h_ != height) {
      MTLTextureDescriptor* desc = [MTLTextureDescriptor
          texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                       width:static_cast<NSUInteger>(width)
                                      height:static_cast<NSUInteger>(height)
                                   mipmapped:NO];
      desc.usage = MTLTextureUsageShaderRead;
      desc.storageMode = MTLStorageModeManaged;
      cpu_upload_tex_ = [device_ newTextureWithDescriptor:desc];
      cpu_upload_w_ = width;
      cpu_upload_h_ = height;
      if (!cpu_upload_tex_) {
        error = "Failed to allocate macOS staging Metal texture for non-IOSurface CVPixelBuffer";
        return nil;
      }
    }

    const CVReturn lock_res = CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    if (lock_res != kCVReturnSuccess) {
      error = "CVPixelBufferLockBaseAddress failed on macOS with status " + std::to_string(lock_res);
      return nil;
    }
    const void* base = CVPixelBufferGetBaseAddress(pb);
    const std::size_t stride = CVPixelBufferGetBytesPerRow(pb);
    if (base && stride >= static_cast<std::size_t>(width) * 4U) {
      MTLRegion region = MTLRegionMake2D(0, 0, static_cast<NSUInteger>(width), static_cast<NSUInteger>(height));
      [cpu_upload_tex_ replaceRegion:region mipmapLevel:0 withBytes:base bytesPerRow:stride];
    } else {
      CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
      error = "CVPixelBuffer base address or stride is invalid";
      return nil;
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    return cpu_upload_tex_;
  }

  CompositeResult DispatchAndPublish(
      id<MTLComputePipelineState> pipeline,
      id<MTLTexture> tex0,
      id<MTLTexture> tex1,
      const ResolvedCompositeParams& params,
      bool flip_v,
      bool full_range_nv12) {
    id<MTLCommandBuffer> cmd = [command_queue_ commandBuffer];
    if (!cmd) {
      return CompositeResult{.status = CompositeStatus::Failed, .error = "Failed to create macOS Metal command buffer"};
    }

    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    if (!enc) {
      return CompositeResult{.status = CompositeStatus::Failed, .error = "Failed to create macOS Metal compute encoder"};
    }

    MacOsMetalAlphaParams uniform{};
    uniform.rgb_uv[0] = params.rgb_uv.x;
    uniform.rgb_uv[1] = params.rgb_uv.y;
    uniform.rgb_uv[2] = params.rgb_uv.width;
    uniform.rgb_uv[3] = params.rgb_uv.height;
    uniform.rgb_clamp[0] = params.rgb_uv_min.x;
    uniform.rgb_clamp[1] = params.rgb_uv_min.y;
    uniform.rgb_clamp[2] = params.rgb_uv_max.x;
    uniform.rgb_clamp[3] = params.rgb_uv_max.y;
    uniform.alpha_uv[0] = params.alpha_uv.x;
    uniform.alpha_uv[1] = params.alpha_uv.y;
    uniform.alpha_uv[2] = params.alpha_uv.width;
    uniform.alpha_uv[3] = params.alpha_uv.height;
    uniform.alpha_clamp[0] = params.alpha_uv_min.x;
    uniform.alpha_clamp[1] = params.alpha_uv_min.y;
    uniform.alpha_clamp[2] = params.alpha_uv_max.x;
    uniform.alpha_clamp[3] = params.alpha_uv_max.y;
    uniform.options[0] = params.color_mode == AlphaColorMode::Premultiplied ? 1.0F : 0.0F;
    uniform.options[1] = params.alpha_cutoff;
    uniform.options[2] = flip_v ? 1.0F : 0.0F;
    uniform.options[3] = full_range_nv12 ? 1.0F : 0.0F;

    [enc setComputePipelineState:pipeline];
    if (tex1) {
      [enc setTexture:tex0 atIndex:0];
      [enc setTexture:tex1 atIndex:1];
      [enc setTexture:dst_tex_ atIndex:2];
    } else {
      [enc setTexture:tex0 atIndex:0];
      [enc setTexture:dst_tex_ atIndex:1];
    }
    [enc setBytes:&uniform length:sizeof(uniform) atIndex:0];

    const NSUInteger w = static_cast<NSUInteger>(params.output_width);
    const NSUInteger h = static_cast<NSUInteger>(params.output_height);
    const NSUInteger tg_w = std::max<NSUInteger>(1, std::min<NSUInteger>(16, pipeline.threadExecutionWidth));
    const NSUInteger tg_h =
        std::max<NSUInteger>(1, std::min<NSUInteger>(16, pipeline.maxTotalThreadsPerThreadgroup / tg_w));
    const MTLSize threads_per_group = MTLSizeMake(tg_w, tg_h, 1);
    const MTLSize groups = MTLSizeMake((w + tg_w - 1) / tg_w, (h + tg_h - 1) / tg_h, 1);
    [enc dispatchThreadgroups:groups threadsPerThreadgroup:threads_per_group];
    [enc endEncoding];

    [cmd commit];
    [cmd waitUntilCompleted];
    if (cmd.status == MTLCommandBufferStatusError) {
      return CompositeResult{
          .status = CompositeStatus::Failed,
          .error = std::string("macOS Metal alpha composite command failed: ") +
                   (cmd.error ? cmd.error.localizedDescription.UTF8String : "unknown error"),
      };
    }

    try {
      macos::MetalTexture::Frame pub{};
      pub.texture = dst_tex_;
      pub.origin = macos::MetalTexture::Origin::TopLeft;
      pub.alpha = macos::MetalTexture::Alpha::Premultiplied;
      output_texture_->Publish(pub);
    } catch (const std::exception& ex) {
      return CompositeResult{
          .status = CompositeStatus::Failed,
          .error = std::string("macos::MetalTexture::Publish failed: ") + ex.what(),
      };
    }

    return CompositeResult{
        .status = CompositeStatus::Published,
        .output = output_texture_,
        .resolved = params,
    };
  }

  CompositeResult CompositePixelBuffer(
      const macos::PixelBufferTexture& source,
      const AlphaVideoSource& spec,
      const std::optional<ParsedAlphaDescriptor>& parsed_metadata) {
    CvPixelBufferGuard pb_guard{source.AcquireFrame()};
    if (!pb_guard.ref) {
      return CompositeResult{.status = CompositeStatus::NoFrame};
    }

    const int src_w = static_cast<int>(CVPixelBufferGetWidth(pb_guard.ref));
    const int src_h = static_cast<int>(CVPixelBufferGetHeight(pb_guard.ref));
    const auto resolved = ResolveCompositeParams(src_w, src_h, spec, parsed_metadata);
    if (!resolved.Succeeded()) {
      return CompositeResult{.status = CompositeStatus::Failed, .error = resolved.error};
    }
    const ResolvedCompositeParams& params = *resolved.params;

    std::string err;
    if (!EnsureDevice(nil, err) || !EnsureOutputTarget(params.output_width, params.output_height, err)) {
      return CompositeResult{.status = CompositeStatus::Failed, .error = std::move(err)};
    }

    const OSType pixel_format = CVPixelBufferGetPixelFormatType(pb_guard.ref);
    if (pixel_format == kCVPixelFormatType_32BGRA) {
      CvMetalTextureGuard cv_tex_guard;
      id<MTLTexture> src_mtl = nil;
      const CVReturn res = CVMetalTextureCacheCreateTextureFromImage(
          kCFAllocatorDefault,
          tex_cache_,
          pb_guard.ref,
          nullptr,
          MTLPixelFormatBGRA8Unorm,
          static_cast<std::size_t>(src_w),
          static_cast<std::size_t>(src_h),
          0,
          &cv_tex_guard.ref);
      if (res == kCVReturnSuccess && cv_tex_guard.ref) {
        src_mtl = CVMetalTextureGetTexture(cv_tex_guard.ref);
      } else {
        src_mtl = UploadCpuBgraPixelBuffer(pb_guard.ref, src_w, src_h, err);
        if (!src_mtl) {
          return CompositeResult{.status = CompositeStatus::Failed, .error = std::move(err)};
        }
      }

      auto result = DispatchAndPublish(rgba_pipeline_, src_mtl, nil, params, false, false);
      CVMetalTextureCacheFlush(tex_cache_, 0);
      return result;
    }

    if (pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
        pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
      const std::size_t y_w = CVPixelBufferGetWidthOfPlane(pb_guard.ref, 0);
      const std::size_t y_h = CVPixelBufferGetHeightOfPlane(pb_guard.ref, 0);
      const std::size_t uv_w = CVPixelBufferGetWidthOfPlane(pb_guard.ref, 1);
      const std::size_t uv_h = CVPixelBufferGetHeightOfPlane(pb_guard.ref, 1);

      CvMetalTextureGuard y_guard;
      CvMetalTextureGuard uv_guard;
      const CVReturn r0 = CVMetalTextureCacheCreateTextureFromImage(
          kCFAllocatorDefault, tex_cache_, pb_guard.ref, nullptr, MTLPixelFormatR8Unorm, y_w, y_h, 0, &y_guard.ref);
      const CVReturn r1 = CVMetalTextureCacheCreateTextureFromImage(
          kCFAllocatorDefault, tex_cache_, pb_guard.ref, nullptr, MTLPixelFormatRG8Unorm, uv_w, uv_h, 1, &uv_guard.ref);
      if (r0 != kCVReturnSuccess || r1 != kCVReturnSuccess || !y_guard.ref || !uv_guard.ref) {
        return CompositeResult{
            .status = CompositeStatus::Failed,
            .error = "Failed to bind NV12 CVPixelBuffer planes into macOS CVMetalTextureCache",
        };
      }
      id<MTLTexture> y_tex = CVMetalTextureGetTexture(y_guard.ref);
      id<MTLTexture> uv_tex = CVMetalTextureGetTexture(uv_guard.ref);
      const bool full_range = (pixel_format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
      auto result = DispatchAndPublish(nv12_pipeline_, y_tex, uv_tex, params, false, full_range);
      CVMetalTextureCacheFlush(tex_cache_, 0);
      return result;
    }

    return CompositeResult{
        .status = CompositeStatus::Failed,
        .error = "Unsupported CVPixelBuffer pixel format on macOS: " +
                 std::to_string(static_cast<std::uint32_t>(pixel_format)),
    };
  }

  CompositeResult CompositeMetalTexture(
      const macos::MetalTexture& source,
      const AlphaVideoSource& spec,
      const std::optional<ParsedAlphaDescriptor>& parsed_metadata) {
    macos::MetalTexture::Origin origin = macos::MetalTexture::Origin::TopLeft;
    id<MTLTexture> src_mtl = source.AcquireFrame(origin);
    if (!src_mtl) {
      return CompositeResult{.status = CompositeStatus::NoFrame};
    }

    const int src_w = static_cast<int>(src_mtl.width);
    const int src_h = static_cast<int>(src_mtl.height);
    const auto resolved = ResolveCompositeParams(src_w, src_h, spec, parsed_metadata);
    if (!resolved.Succeeded()) {
      return CompositeResult{.status = CompositeStatus::Failed, .error = resolved.error};
    }
    const ResolvedCompositeParams& params = *resolved.params;

    std::string err;
    if (!EnsureDevice(src_mtl.device, err) || !EnsureOutputTarget(params.output_width, params.output_height, err)) {
      return CompositeResult{.status = CompositeStatus::Failed, .error = std::move(err)};
    }

    const bool flip_v = (origin == macos::MetalTexture::Origin::BottomLeft);
    return DispatchAndPublish(rgba_pipeline_, src_mtl, nil, params, flip_v, false);
  }

  id<MTLDevice> device_ = nil;
  id<MTLCommandQueue> command_queue_ = nil;
  id<MTLComputePipelineState> rgba_pipeline_ = nil;
  id<MTLComputePipelineState> nv12_pipeline_ = nil;
  CVMetalTextureCacheRef tex_cache_ = nullptr;

  id<MTLTexture> dst_tex_ = nil;
  int dst_w_ = 0;
  int dst_h_ = 0;

  id<MTLTexture> cpu_upload_tex_ = nil;
  int cpu_upload_w_ = 0;
  int cpu_upload_h_ = 0;

  std::shared_ptr<macos::MetalTexture> output_texture_;
};

} // namespace

std::unique_ptr<AlphaCompositor> CreatePlatformCompositor() {
  return std::make_unique<MacOsMetalAlphaCompositor>();
}

} // namespace huxerui::alphavideo::detail
