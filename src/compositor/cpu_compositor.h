#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include <huxerui/bitmap.h>
#include "compositor/layout_math.h"

namespace huxerui::alphavideo::detail {

/// Byte order of packed 4-byte-per-pixel CPU images used by the reference compositor.
enum class CpuPixelOrder {
  Rgba8888,
  Bgra8888,
};

/// Composites a top-down 8-bit 4-channel source buffer into a top-down output buffer using bilinear sampling,
/// half-texel seam clamping, Rec.709 alpha luminance extraction, and premultiplied-or-straight output encoding.
///
/// @param src_pixels Source bytes (at least `(params.source_height - 1) * src_stride + params.source_width * 4`).
/// @param src_stride Source row stride in bytes.
/// @param src_order Byte order of source pixels.
/// @param dst_pixels Destination buffer (at least `(params.output_height - 1) * dst_stride + params.output_width * 4`).
/// @param dst_stride Destination row stride in bytes.
/// @param dst_order Byte order of destination pixels.
/// @param dst_premultiplied True to emit premultiplied alpha `(rgb * a, a)`; false to emit straight alpha `(rgb, a)`.
/// @param params Resolved source/output dimensions, clamped UVs, color mode, and alpha cutoff.
void CompositeCpuPixels(
    std::span<const std::byte> src_pixels,
    std::size_t src_stride,
    CpuPixelOrder src_order,
    std::span<std::byte> dst_pixels,
    std::size_t dst_stride,
    CpuPixelOrder dst_order,
    bool dst_premultiplied,
    const ResolvedCompositeParams& params) noexcept;

/// Convenience helper producing a straight-alpha HuxerUI Bitmap (for headless tests and golden pixel verification).
Bitmap CompositeBitmap(const Bitmap& source, const ResolvedCompositeParams& params);

} // namespace huxerui::alphavideo::detail
