#include "compositor/cpu_compositor.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>

namespace huxerui::alphavideo::detail {

namespace {

struct FloatRgb {
  float r = 0.0F;
  float g = 0.0F;
  float b = 0.0F;
};

FloatRgb LoadRgb(const std::uint8_t* px, CpuPixelOrder order) noexcept {
  constexpr float kInv255 = 1.0F / 255.0F;
  if (order == CpuPixelOrder::Bgra8888) {
    return {px[2] * kInv255, px[1] * kInv255, px[0] * kInv255};
  }
  return {px[0] * kInv255, px[1] * kInv255, px[2] * kInv255};
}

FloatRgb SampleBilinear(
    const std::uint8_t* base,
    std::size_t stride,
    int width,
    int height,
    CpuPixelOrder order,
    float u,
    float v) noexcept {
  const float fx = u * static_cast<float>(width) - 0.5F;
  const float fy = v * static_cast<float>(height) - 0.5F;
  const int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, width - 1);
  const int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, height - 1);
  const int x1 = std::min(x0 + 1, width - 1);
  const int y1 = std::min(y0 + 1, height - 1);
  const float tx = std::clamp(fx - static_cast<float>(x0), 0.0F, 1.0F);
  const float ty = std::clamp(fy - static_cast<float>(y0), 0.0F, 1.0F);

  const std::uint8_t* row0 = base + static_cast<std::size_t>(y0) * stride;
  const std::uint8_t* row1 = base + static_cast<std::size_t>(y1) * stride;
  const FloatRgb c00 = LoadRgb(row0 + static_cast<std::size_t>(x0) * 4, order);
  const FloatRgb c10 = LoadRgb(row0 + static_cast<std::size_t>(x1) * 4, order);
  const FloatRgb c01 = LoadRgb(row1 + static_cast<std::size_t>(x0) * 4, order);
  const FloatRgb c11 = LoadRgb(row1 + static_cast<std::size_t>(x1) * 4, order);

  const float w00 = (1.0F - tx) * (1.0F - ty);
  const float w10 = tx * (1.0F - ty);
  const float w01 = (1.0F - tx) * ty;
  const float w11 = tx * ty;
  return {
      c00.r * w00 + c10.r * w10 + c01.r * w01 + c11.r * w11,
      c00.g * w00 + c10.g * w10 + c01.g * w01 + c11.g * w11,
      c00.b * w00 + c10.b * w10 + c01.b * w01 + c11.b * w11,
  };
}

std::uint8_t ToByte(float value) noexcept {
  return static_cast<std::uint8_t>(std::lround(std::clamp(value, 0.0F, 1.0F) * 255.0F));
}

} // namespace

void CompositeCpuPixels(
    std::span<const std::byte> src_pixels,
    std::size_t src_stride,
    CpuPixelOrder src_order,
    std::span<std::byte> dst_pixels,
    std::size_t dst_stride,
    CpuPixelOrder dst_order,
    bool dst_premultiplied,
    const ResolvedCompositeParams& params) noexcept {
  if (params.source_width <= 0 || params.source_height <= 0 || params.output_width <= 0 || params.output_height <= 0) {
    return;
  }
  const auto* src_base = reinterpret_cast<const std::uint8_t*>(src_pixels.data());
  auto* dst_base = reinterpret_cast<std::uint8_t*>(dst_pixels.data());

  const float inv_out_w = 1.0F / static_cast<float>(params.output_width);
  const float inv_out_h = 1.0F / static_cast<float>(params.output_height);

  for (int y = 0; y < params.output_height; ++y) {
    const float py = (static_cast<float>(y) + 0.5F) * inv_out_h;
    const float rgb_v = std::clamp(params.rgb_uv.y + py * params.rgb_uv.height, params.rgb_uv_min.y, params.rgb_uv_max.y);
    const float alpha_v = std::clamp(params.alpha_uv.y + py * params.alpha_uv.height, params.alpha_uv_min.y, params.alpha_uv_max.y);
    std::uint8_t* dst_row = dst_base + static_cast<std::size_t>(y) * dst_stride;

    for (int x = 0; x < params.output_width; ++x) {
      const float px = (static_cast<float>(x) + 0.5F) * inv_out_w;
      const float rgb_u = std::clamp(params.rgb_uv.x + px * params.rgb_uv.width, params.rgb_uv_min.x, params.rgb_uv_max.x);
      const float alpha_u = std::clamp(params.alpha_uv.x + px * params.alpha_uv.width, params.alpha_uv_min.x, params.alpha_uv_max.x);

      const FloatRgb rgb = SampleBilinear(src_base, src_stride, params.source_width, params.source_height, src_order, rgb_u, rgb_v);
      const FloatRgb mask = SampleBilinear(src_base, src_stride, params.source_width, params.source_height, src_order, alpha_u, alpha_v);

      float a = std::clamp(0.2126F * mask.r + 0.7152F * mask.g + 0.0722F * mask.b, 0.0F, 1.0F);
      if (params.alpha_cutoff > 0.0F && a <= params.alpha_cutoff) {
        a = 0.0F;
      }

      float out_r = rgb.r;
      float out_g = rgb.g;
      float out_b = rgb.b;
      if (dst_premultiplied) {
        if (params.color_mode == AlphaColorMode::Straight) {
          out_r *= a;
          out_g *= a;
          out_b *= a;
        } else {
          out_r = std::min(out_r, a);
          out_g = std::min(out_g, a);
          out_b = std::min(out_b, a);
        }
      } else {
        if (params.color_mode == AlphaColorMode::Premultiplied) {
          if (a > 1e-5F) {
            out_r = std::min(out_r / a, 1.0F);
            out_g = std::min(out_g / a, 1.0F);
            out_b = std::min(out_b / a, 1.0F);
          } else {
            out_r = out_g = out_b = 0.0F;
          }
        } else if (a <= 0.0F) {
          out_r = out_g = out_b = 0.0F;
        }
      }

      std::uint8_t* dst = dst_row + static_cast<std::size_t>(x) * 4;
      if (dst_order == CpuPixelOrder::Bgra8888) {
        dst[0] = ToByte(out_b);
        dst[1] = ToByte(out_g);
        dst[2] = ToByte(out_r);
        dst[3] = ToByte(a);
      } else {
        dst[0] = ToByte(out_r);
        dst[1] = ToByte(out_g);
        dst[2] = ToByte(out_b);
        dst[3] = ToByte(a);
      }
    }
  }
}

Bitmap CompositeBitmap(const Bitmap& source, const ResolvedCompositeParams& params) {
  if (!source.HasValue()) {
    throw std::invalid_argument("CompositeBitmap requires a valid source Bitmap");
  }
  if (static_cast<int>(source.PixelWidth()) != params.source_width ||
      static_cast<int>(source.PixelHeight()) != params.source_height) {
    throw std::invalid_argument("Source Bitmap dimensions do not match ResolvedCompositeParams");
  }
  const std::size_t out_stride = static_cast<std::size_t>(params.output_width) * 4;
  Bytes out_bytes(out_stride * static_cast<std::size_t>(params.output_height));
  CompositeCpuPixels(
      source.Pixels(),
      static_cast<std::size_t>(source.PixelWidth()) * 4,
      CpuPixelOrder::Rgba8888,
      out_bytes,
      out_stride,
      CpuPixelOrder::Rgba8888,
      false,
      params);
  return Bitmap::FromRgba8(
      static_cast<std::uint32_t>(params.output_width),
      static_cast<std::uint32_t>(params.output_height),
      std::move(out_bytes),
      source.Scale());
}

} // namespace huxerui::alphavideo::detail
