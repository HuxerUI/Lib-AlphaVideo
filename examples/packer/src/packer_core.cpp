#include "packer_core.h"

#include <huxerui/media_codec.h>
#include <huxerui/media_container.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string_view>
#include <thread>

namespace huxerui::alphavideo::packer {

namespace {

constexpr double kPi = 3.14159265358979323846;

std::uint32_t AlignUp(std::uint32_t value, std::uint32_t alignment) noexcept {
  return ((value + alignment - 1U) / alignment) * alignment;
}

std::uint8_t ClampU8(double v) noexcept {
  if (v <= 0.0) {
    return 0;
  }
  if (v >= 255.0) {
    return 255;
  }
  return static_cast<std::uint8_t>(std::lround(v));
}

std::uint8_t ClampRange(double v, int lo, int hi) noexcept {
  const int rounded = static_cast<int>(std::lround(v));
  return static_cast<std::uint8_t>(std::clamp(rounded, lo, hi));
}

std::filesystem::path PathFromUtf8(std::string_view utf8) {
  return std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

std::string PathToUtf8(const std::filesystem::path& p) {
  const auto u8 = p.u8string();
  return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

char ToLowerAscii(char c) noexcept {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool IsImageExtension(std::string_view ext) noexcept {
  std::string lower;
  lower.reserve(ext.size());
  for (char c : ext) {
    lower.push_back(ToLowerAscii(c));
  }
  return lower == ".png" || lower == ".jpg" || lower == ".jpeg";
}

/// Fills transparent pixels adjacent to opaque regions with their neighbors' average RGB to prevent dark fringes
/// caused by 4:2:0 YUV chroma subsampling along alpha edges.
void DilateTransparentRgb(std::vector<std::uint8_t>& rgba, std::uint32_t w, std::uint32_t h, int passes) {
  const std::size_t pixel_count = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  std::vector<std::uint8_t> valid(pixel_count, 0);
  for (std::size_t i = 0; i < pixel_count; ++i) {
    valid[i] = (rgba[i * 4U + 3U] > 0U) ? 1U : 0U;
  }

  std::vector<std::uint8_t> next_rgba = rgba;
  std::vector<std::uint8_t> next_valid = valid;

  for (int pass = 0; pass < passes; ++pass) {
    bool changed = false;
    for (std::uint32_t y = 0; y < h; ++y) {
      for (std::uint32_t x = 0; x < w; ++x) {
        const std::size_t idx = static_cast<std::size_t>(y) * w + x;
        if (valid[idx] != 0U) {
          continue;
        }
        int sum_r = 0;
        int sum_g = 0;
        int sum_b = 0;
        int count = 0;
        for (int dy = -1; dy <= 1; ++dy) {
          const int ny = static_cast<int>(y) + dy;
          if (ny < 0 || ny >= static_cast<int>(h)) {
            continue;
          }
          for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) {
              continue;
            }
            const int nx = static_cast<int>(x) + dx;
            if (nx < 0 || nx >= static_cast<int>(w)) {
              continue;
            }
            const std::size_t nidx = static_cast<std::size_t>(ny) * w + static_cast<std::size_t>(nx);
            if (valid[nidx] != 0U) {
              sum_r += rgba[nidx * 4U + 0U];
              sum_g += rgba[nidx * 4U + 1U];
              sum_b += rgba[nidx * 4U + 2U];
              ++count;
            }
          }
        }
        if (count > 0) {
          next_rgba[idx * 4U + 0U] = static_cast<std::uint8_t>(sum_r / count);
          next_rgba[idx * 4U + 1U] = static_cast<std::uint8_t>(sum_g / count);
          next_rgba[idx * 4U + 2U] = static_cast<std::uint8_t>(sum_b / count);
          next_valid[idx] = 1U;
          changed = true;
        }
      }
    }
    rgba.swap(next_rgba);
    valid.swap(next_valid);
    if (!changed) {
      break;
    }
    next_rgba = rgba;
    next_valid = valid;
  }
}

/// Composes one RGBA8 frame into a packed RGB24 canvas according to `geom`, `color_mode`, and `dilate_edges`,
/// then converts the packed RGB24 canvas into a BT.709 Limited-range NV12 `media::VideoFrame`.
media::VideoFrame PackRgbaToNv12Frame(
    const Bitmap& bitmap,
    const AlphaPackGeometry& geom,
    AlphaColorMode color_mode,
    bool dilate_edges,
    std::uint32_t frame_index,
    std::uint32_t fps) {
  const std::uint32_t src_w = bitmap.PixelWidth();
  const std::uint32_t src_h = bitmap.PixelHeight();
  const auto src_span = bitmap.Pixels();

  // Copy into even output_width x output_height working RGBA8 buffer (edge-replicating 1px if odd source size).
  std::vector<std::uint8_t> work(static_cast<std::size_t>(geom.output_width) * geom.output_height * 4U, 0);
  for (std::uint32_t y = 0; y < geom.output_height; ++y) {
    const std::uint32_t sy = std::min(y, src_h - 1U);
    for (std::uint32_t x = 0; x < geom.output_width; ++x) {
      const std::uint32_t sx = std::min(x, src_w - 1U);
      const std::size_t s_off = (static_cast<std::size_t>(sy) * src_w + sx) * 4U;
      const std::size_t d_off = (static_cast<std::size_t>(y) * geom.output_width + x) * 4U;
      work[d_off + 0U] = static_cast<std::uint8_t>(src_span[s_off + 0U]);
      work[d_off + 1U] = static_cast<std::uint8_t>(src_span[s_off + 1U]);
      work[d_off + 2U] = static_cast<std::uint8_t>(src_span[s_off + 2U]);
      work[d_off + 3U] = static_cast<std::uint8_t>(src_span[s_off + 3U]);
    }
  }

  if (color_mode == AlphaColorMode::Straight && dilate_edges) {
    DilateTransparentRgb(work, geom.output_width, geom.output_height, 3);
  }

  const std::uint32_t cw = geom.coded_width;
  const std::uint32_t ch = geom.coded_height;
  std::vector<std::uint8_t> packed_rgb(static_cast<std::size_t>(cw) * ch * 3U, 0);

  const auto rgb_x0 = static_cast<std::uint32_t>(geom.rgb_rect.x);
  const auto rgb_y0 = static_cast<std::uint32_t>(geom.rgb_rect.y);
  const auto rgb_w = static_cast<std::uint32_t>(geom.rgb_rect.width);
  const auto rgb_h = static_cast<std::uint32_t>(geom.rgb_rect.height);

  // Fill RGB partition.
  for (std::uint32_t y = 0; y < rgb_h; ++y) {
    for (std::uint32_t x = 0; x < rgb_w; ++x) {
      const std::size_t s_off = (static_cast<std::size_t>(y) * geom.output_width + x) * 4U;
      const std::size_t d_off = (static_cast<std::size_t>(rgb_y0 + y) * cw + (rgb_x0 + x)) * 3U;
      std::uint8_t r = work[s_off + 0U];
      std::uint8_t g = work[s_off + 1U];
      std::uint8_t b = work[s_off + 2U];
      const std::uint8_t a = work[s_off + 3U];
      if (color_mode == AlphaColorMode::Premultiplied) {
        r = static_cast<std::uint8_t>((static_cast<unsigned>(r) * a + 127U) / 255U);
        g = static_cast<std::uint8_t>((static_cast<unsigned>(g) * a + 127U) / 255U);
        b = static_cast<std::uint8_t>((static_cast<unsigned>(b) * a + 127U) / 255U);
      }
      packed_rgb[d_off + 0U] = r;
      packed_rgb[d_off + 1U] = g;
      packed_rgb[d_off + 2U] = b;
    }
  }

  // Fill grayscale Alpha partition (supports both 1:1 full-res and VAP half-res bilinear downsampling).
  const auto alpha_x0 = static_cast<std::uint32_t>(geom.alpha_rect.x);
  const auto alpha_y0 = static_cast<std::uint32_t>(geom.alpha_rect.y);
  const auto alpha_w = static_cast<std::uint32_t>(geom.alpha_rect.width);
  const auto alpha_h = static_cast<std::uint32_t>(geom.alpha_rect.height);

  for (std::uint32_t y = 0; y < alpha_h; ++y) {
    for (std::uint32_t x = 0; x < alpha_w; ++x) {
      std::uint8_t a_val = 0;
      if (alpha_w == geom.output_width && alpha_h == geom.output_height) {
        a_val = work[(static_cast<std::size_t>(y) * geom.output_width + x) * 4U + 3U];
      } else {
        const double sx = ((static_cast<double>(x) + 0.5) * geom.output_width / alpha_w) - 0.5;
        const double sy = ((static_cast<double>(y) + 0.5) * geom.output_height / alpha_h) - 0.5;
        const int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, static_cast<int>(geom.output_width) - 1);
        const int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, static_cast<int>(geom.output_height) - 1);
        const int x1 = std::min(x0 + 1, static_cast<int>(geom.output_width) - 1);
        const int y1 = std::min(y0 + 1, static_cast<int>(geom.output_height) - 1);
        const double fx = std::clamp(sx - x0, 0.0, 1.0);
        const double fy = std::clamp(sy - y0, 0.0, 1.0);
        const auto sample_a = [&](int px, int py) -> double {
          return static_cast<double>(
              work[(static_cast<std::size_t>(py) * geom.output_width + static_cast<std::size_t>(px)) * 4U + 3U]);
        };
        const double top = sample_a(x0, y0) * (1.0 - fx) + sample_a(x1, y0) * fx;
        const double bot = sample_a(x0, y1) * (1.0 - fx) + sample_a(x1, y1) * fx;
        a_val = ClampU8(top * (1.0 - fy) + bot * fy);
      }
      const std::size_t d_off = (static_cast<std::size_t>(alpha_y0 + y) * cw + (alpha_x0 + x)) * 3U;
      packed_rgb[d_off + 0U] = a_val;
      packed_rgb[d_off + 1U] = a_val;
      packed_rgb[d_off + 2U] = a_val;
    }
  }

  // Convert packed RGB24 -> BT.709 Limited NV12 (Y plane + interleaved UV plane).
  auto y_storage = std::make_shared<Bytes>(static_cast<std::size_t>(cw) * ch);
  auto uv_storage = std::make_shared<Bytes>(static_cast<std::size_t>(cw) * (ch / 2U));

  for (std::uint32_t y = 0; y < ch; ++y) {
    for (std::uint32_t x = 0; x < cw; ++x) {
      const std::size_t off = (static_cast<std::size_t>(y) * cw + x) * 3U;
      const double r = packed_rgb[off + 0U];
      const double g = packed_rgb[off + 1U];
      const double b = packed_rgb[off + 2U];
      const double luma = 16.0 + 0.182586 * r + 0.614231 * g + 0.062007 * b;
      (*y_storage)[static_cast<std::size_t>(y) * cw + x] = static_cast<std::byte>(ClampRange(luma, 16, 235));
    }
  }

  for (std::uint32_t cy = 0; cy < ch / 2U; ++cy) {
    for (std::uint32_t cx = 0; cx < cw / 2U; ++cx) {
      double r_sum = 0.0;
      double g_sum = 0.0;
      double b_sum = 0.0;
      for (std::uint32_t dy = 0; dy < 2U; ++dy) {
        for (std::uint32_t dx = 0; dx < 2U; ++dx) {
          const std::size_t off = (static_cast<std::size_t>(cy * 2U + dy) * cw + (cx * 2U + dx)) * 3U;
          r_sum += packed_rgb[off + 0U];
          g_sum += packed_rgb[off + 1U];
          b_sum += packed_rgb[off + 2U];
        }
      }
      const double r = r_sum * 0.25;
      const double g = g_sum * 0.25;
      const double b = b_sum * 0.25;
      const double cb = 128.0 - 0.100644 * r - 0.338572 * g + 0.439216 * b;
      const double cr = 128.0 + 0.439216 * r - 0.398942 * g - 0.040274 * b;
      const std::size_t uv_off = static_cast<std::size_t>(cy) * cw + cx * 2U;
      (*uv_storage)[uv_off + 0U] = static_cast<std::byte>(ClampRange(cb, 16, 240));
      (*uv_storage)[uv_off + 1U] = static_cast<std::byte>(ClampRange(cr, 16, 240));
    }
  }

  media::VideoFormat fmt{};
  fmt.width = cw;
  fmt.height = ch;
  fmt.visible = media::VideoRectangle{0, 0, cw, ch};
  fmt.pixel_format = media::VideoPixelFormat::NV12;
  fmt.aspect_width = 1;
  fmt.aspect_height = 1;
  fmt.primaries = media::ColorPrimaries::BT709;
  fmt.transfer = media::ColorTransfer::BT709;
  fmt.matrix = media::ColorMatrix::BT709;
  fmt.range = media::ColorRange::Limited;

  constexpr std::uint32_t kTimescale = 90000U;
  const std::int64_t ticks_per_frame = static_cast<std::int64_t>(kTimescale / fps);
  const media::MediaTimestamp pts{static_cast<std::int64_t>(frame_index) * ticks_per_frame, kTimescale};
  const media::MediaTimestamp dur{ticks_per_frame, kTimescale};

  std::vector<media::VideoPlane> planes;
  planes.push_back(media::VideoPlane{
      .data = BufferReference(*y_storage, y_storage),
      .row_stride = cw,
      .pixel_stride = 1,
  });
  planes.push_back(media::VideoPlane{
      .data = BufferReference(*uv_storage, uv_storage),
      .row_stride = cw,
      .pixel_stride = 2,
  });

  return media::VideoFrame(fmt, pts, dur, std::move(planes));
}

std::string BuildVapVapcJson(
    const AlphaPackGeometry& geom,
    std::uint32_t frame_count,
    std::uint32_t fps) {
  std::ostringstream oss;
  oss << "{\"info\":{"
      << "\"v\":2,"
      << "\"f\":" << frame_count << ","
      << "\"w\":" << geom.output_width << ","
      << "\"h\":" << geom.output_height << ","
      << "\"videoW\":" << geom.coded_width << ","
      << "\"videoH\":" << geom.coded_height << ","
      << "\"fps\":" << fps << ","
      << "\"isVapx\":0,"
      << "\"rgbFrame\":[" << static_cast<int>(geom.rgb_rect.x) << "," << static_cast<int>(geom.rgb_rect.y) << ","
      << static_cast<int>(geom.rgb_rect.width) << "," << static_cast<int>(geom.rgb_rect.height) << "],"
      << "\"aFrame\":[" << static_cast<int>(geom.alpha_rect.x) << "," << static_cast<int>(geom.alpha_rect.y) << ","
      << static_cast<int>(geom.alpha_rect.width) << "," << static_cast<int>(geom.alpha_rect.height) << "]"
      << "}}";
  return oss.str();
}

std::string BuildAlphaPlayerConfigJson(
    const AlphaPackGeometry& geom,
    std::string_view mp4_filename,
    int align) {
  auto write_entry = [&](std::ostringstream& oss) {
    oss << "{"
        << "\"path\":\"" << mp4_filename << "\","
        << "\"align\":" << align << ","
        << "\"v\":2,"
        << "\"w\":" << geom.output_width << ","
        << "\"h\":" << geom.output_height << ","
        << "\"videoW\":" << geom.coded_width << ","
        << "\"videoH\":" << geom.coded_height << ","
        << "\"rgbFrame\":[" << static_cast<int>(geom.rgb_rect.x) << "," << static_cast<int>(geom.rgb_rect.y) << ","
        << static_cast<int>(geom.rgb_rect.width) << "," << static_cast<int>(geom.rgb_rect.height) << "],"
        << "\"aFrame\":[" << static_cast<int>(geom.alpha_rect.x) << "," << static_cast<int>(geom.alpha_rect.y) << ","
        << static_cast<int>(geom.alpha_rect.width) << "," << static_cast<int>(geom.alpha_rect.height) << "]"
        << "}";
  };
  std::ostringstream oss;
  oss << "{\n  \"portrait\": ";
  write_entry(oss);
  oss << ",\n  \"landscape\": ";
  write_entry(oss);
  oss << "\n}\n";
  return oss.str();
}

bool AppendMp4VapcBox(const File& mp4_file, const std::string& json_payload, std::string& error) {
  const std::uint64_t total_size = 8ULL + static_cast<std::uint64_t>(json_payload.size());
  if (total_size > 0xFFFFFFFFULL) {
    error = "vapc JSON payload exceeds 32-bit ISO-BMFF box limit";
    return false;
  }
  const auto sz32 = static_cast<std::uint32_t>(total_size);
  std::array<char, 8> header = {
      static_cast<char>((sz32 >> 24U) & 0xFFU),
      static_cast<char>((sz32 >> 16U) & 0xFFU),
      static_cast<char>((sz32 >> 8U) & 0xFFU),
      static_cast<char>(sz32 & 0xFFU),
      'v', 'a', 'p', 'c',
  };

  std::ofstream ofs(PathFromUtf8(mp4_file.Path()), std::ios::binary | std::ios::app);
  if (!ofs) {
    error = "Failed to open MP4 file to append vapc box: " + mp4_file.Path();
    return false;
  }
  ofs.write(header.data(), static_cast<std::streamsize>(header.size()));
  ofs.write(json_payload.data(), static_cast<std::streamsize>(json_payload.size()));
  if (!ofs) {
    error = "Failed while writing vapc box payload to " + mp4_file.Path();
    return false;
  }
  return true;
}

AlphaPacking ToAlphaPacking(AlphaPackLayout layout) noexcept {
  switch (layout) {
  case AlphaPackLayout::AlphaLeftRgbRight: return AlphaPacking::AlphaLeftRgbRight;
  case AlphaPackLayout::RgbLeftAlphaRight: return AlphaPacking::RgbLeftAlphaRight;
  case AlphaPackLayout::AlphaTopRgbBottom: return AlphaPacking::AlphaTopRgbBottom;
  case AlphaPackLayout::RgbTopAlphaBottom: return AlphaPacking::RgbTopAlphaBottom;
  case AlphaPackLayout::VapHalfResAlpha: return AlphaPacking::Auto;
  }
  return AlphaPacking::AlphaLeftRgbRight;
}

} // namespace

bool NaturalLess(std::string_view lhs, std::string_view rhs) noexcept {
  std::size_t i = 0;
  std::size_t j = 0;
  while (i < lhs.size() && j < rhs.size()) {
    const bool d1 = (lhs[i] >= '0' && lhs[i] <= '9');
    const bool d2 = (rhs[j] >= '0' && rhs[j] <= '9');
    if (d1 && d2) {
      std::size_t e1 = i;
      while (e1 < lhs.size() && lhs[e1] >= '0' && lhs[e1] <= '9') {
        ++e1;
      }
      std::size_t e2 = j;
      while (e2 < rhs.size() && rhs[e2] >= '0' && rhs[e2] <= '9') {
        ++e2;
      }
      // Strip leading zeros for numeric comparison.
      std::size_t s1 = i;
      while (s1 + 1 < e1 && lhs[s1] == '0') {
        ++s1;
      }
      std::size_t s2 = j;
      while (s2 + 1 < e2 && rhs[s2] == '0') {
        ++s2;
      }
      const std::size_t len1 = e1 - s1;
      const std::size_t len2 = e2 - s2;
      if (len1 != len2) {
        return len1 < len2;
      }
      for (std::size_t k = 0; k < len1; ++k) {
        if (lhs[s1 + k] != rhs[s2 + k]) {
          return lhs[s1 + k] < rhs[s2 + k];
        }
      }
      if ((e1 - i) != (e2 - j)) {
        return (e1 - i) < (e2 - j);
      }
      i = e1;
      j = e2;
    } else {
      const char c1 = ToLowerAscii(lhs[i]);
      const char c2 = ToLowerAscii(rhs[j]);
      if (c1 != c2) {
        return c1 < c2;
      }
      ++i;
      ++j;
    }
  }
  return lhs.size() < rhs.size();
}

std::vector<File> ScanImageSequenceDirectory(const File& directory, std::string& error) {
  std::vector<File> result;
  std::error_code ec;
  const std::filesystem::path dir_path = PathFromUtf8(directory.Path());
  if (!std::filesystem::exists(dir_path, ec) || !std::filesystem::is_directory(dir_path, ec)) {
    error = "Directory does not exist: " + directory.Path();
    return result;
  }

  std::vector<std::pair<std::string, std::string>> entries;
  for (const auto& entry : std::filesystem::directory_iterator(dir_path, ec)) {
    if (ec) {
      error = "Failed reading directory: " + directory.Path();
      return {};
    }
    if (!entry.is_regular_file(ec)) {
      continue;
    }
    const std::string ext = PathToUtf8(entry.path().extension());
    if (IsImageExtension(ext)) {
      entries.emplace_back(PathToUtf8(entry.path().filename()), PathToUtf8(entry.path()));
    }
  }

  std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
    return NaturalLess(a.first, b.first);
  });

  result.reserve(entries.size());
  for (const auto& [name, full_path] : entries) {
    (void)name;
    result.emplace_back(full_path);
  }
  if (result.empty()) {
    error = "No PNG or JPEG sequence frames found in: " + directory.Path();
  }
  return result;
}

AlphaPackGeometry ComputePackGeometry(
    std::uint32_t source_width,
    std::uint32_t source_height,
    AlphaPackLayout layout,
    AlphaPackOutputFormat format) noexcept {
  AlphaPackGeometry geom{};
  geom.output_width = AlignUp(std::max<std::uint32_t>(source_width, 2U), 2U);
  geom.output_height = AlignUp(std::max<std::uint32_t>(source_height, 2U), 2U);
  const float fw = static_cast<float>(geom.output_width);
  const float fh = static_cast<float>(geom.output_height);

  switch (layout) {
  case AlphaPackLayout::AlphaLeftRgbRight:
    geom.coded_width = geom.output_width * 2U;
    geom.coded_height = geom.output_height;
    geom.alpha_rect = Rect{0.0F, 0.0F, fw, fh};
    geom.rgb_rect = Rect{fw, 0.0F, fw, fh};
    break;
  case AlphaPackLayout::RgbLeftAlphaRight:
    geom.coded_width = geom.output_width * 2U;
    geom.coded_height = geom.output_height;
    geom.rgb_rect = Rect{0.0F, 0.0F, fw, fh};
    geom.alpha_rect = Rect{fw, 0.0F, fw, fh};
    break;
  case AlphaPackLayout::AlphaTopRgbBottom:
    geom.coded_width = geom.output_width;
    geom.coded_height = geom.output_height * 2U;
    geom.alpha_rect = Rect{0.0F, 0.0F, fw, fh};
    geom.rgb_rect = Rect{0.0F, fh, fw, fh};
    break;
  case AlphaPackLayout::RgbTopAlphaBottom:
    geom.coded_width = geom.output_width;
    geom.coded_height = geom.output_height * 2U;
    geom.rgb_rect = Rect{0.0F, 0.0F, fw, fh};
    geom.alpha_rect = Rect{0.0F, fh, fw, fh};
    break;
  case AlphaPackLayout::VapHalfResAlpha: {
    const std::uint32_t alpha_w = AlignUp((geom.output_width + 1U) / 2U, 2U);
    const std::uint32_t alpha_h = AlignUp((geom.output_height + 1U) / 2U, 2U);
    geom.rgb_rect = Rect{0.0F, 0.0F, fw, fh};
    geom.alpha_rect = Rect{fw, 0.0F, static_cast<float>(alpha_w), static_cast<float>(alpha_h)};
    geom.coded_width = AlignUp(geom.output_width + alpha_w, 16U);
    geom.coded_height = AlignUp(std::max(geom.output_height, alpha_h), 16U);
    break;
  }
  }

  // Plain SplitMp4 relies on exact 50/50 split ratios without outer macroblock padding;
  // VAP and AlphaPlayer v2 carry explicit pixel rects so macroblock alignment is always safe.
  if (format != AlphaPackOutputFormat::SplitMp4 && layout != AlphaPackLayout::VapHalfResAlpha) {
    geom.coded_width = AlignUp(geom.coded_width, 16U);
    geom.coded_height = AlignUp(geom.coded_height, 16U);
  }
  return geom;
}

namespace {

struct DemoVec3 {
  double x = 0.0;
  double y = 0.0;
  double z = 0.0;
};

struct DemoVec2 {
  double x = 0.0;
  double y = 0.0;
};

DemoVec3 operator+(const DemoVec3& a, const DemoVec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
DemoVec3 operator-(const DemoVec3& a, const DemoVec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
DemoVec3 operator*(const DemoVec3& a, double s) { return {a.x * s, a.y * s, a.z * s}; }

double DemoDot(const DemoVec3& a, const DemoVec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
DemoVec3 DemoCross(const DemoVec3& a, const DemoVec3& b) {
  return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
DemoVec3 DemoNormalize(const DemoVec3& v) {
  const double len = std::sqrt(DemoDot(v, v));
  return len > 1e-9 ? v * (1.0 / len) : DemoVec3{0.0, 0.0, 1.0};
}
DemoVec3 DemoRotX(const DemoVec3& v, double a) {
  const double c = std::cos(a);
  const double s = std::sin(a);
  return {v.x, v.y * c - v.z * s, v.y * s + v.z * c};
}
DemoVec3 DemoRotY(const DemoVec3& v, double a) {
  const double c = std::cos(a);
  const double s = std::sin(a);
  return {v.x * c + v.z * s, v.y, -v.x * s + v.z * c};
}
DemoVec3 DemoRotZ(const DemoVec3& v, double a) {
  const double c = std::cos(a);
  const double s = std::sin(a);
  return {v.x * c - v.y * s, v.x * s + v.y * c, v.z};
}
double DemoSmoothStep(double e0, double e1, double x) {
  const double t = std::clamp((x - e0) / (e1 - e0), 0.0, 1.0);
  return t * t * (3.0 - 2.0 * t);
}

struct DemoCanvas {
  int w = 0;
  int h = 0;
  std::vector<float> p;

  DemoCanvas(int width, int height)
      : w(width), h(height), p(static_cast<std::size_t>(width) * height * 4U, 0.0F) {}

  void BlendOver(int x, int y, double sr, double sg, double sb, double sa) {
    if (x < 0 || y < 0 || x >= w || y >= h || sa <= 1e-5) {
      return;
    }
    sa = std::clamp(sa, 0.0, 1.0);
    const std::size_t off = (static_cast<std::size_t>(y) * w + x) * 4U;
    const double inv = 1.0 - sa;
    p[off + 0] = static_cast<float>(sr * sa + p[off + 0] * inv);
    p[off + 1] = static_cast<float>(sg * sa + p[off + 1] * inv);
    p[off + 2] = static_cast<float>(sb * sa + p[off + 2] * inv);
    p[off + 3] = static_cast<float>(sa + p[off + 3] * inv);
  }

  void AddGlow(int x, int y, double sr, double sg, double sb, double intensity, double alpha_weight = 0.85) {
    if (x < 0 || y < 0 || x >= w || y >= h || intensity <= 1e-5) {
      return;
    }
    const std::size_t off = (static_cast<std::size_t>(y) * w + x) * 4U;
    const double a_add = std::clamp(intensity * alpha_weight, 0.0, 1.0);
    const double da = p[off + 3];
    const double new_a = std::clamp(da + a_add * (1.0 - da * 0.65), 0.0, 1.0);
    p[off + 0] = static_cast<float>(std::min(1.8, p[off + 0] + sr * intensity));
    p[off + 1] = static_cast<float>(std::min(1.8, p[off + 1] + sg * intensity));
    p[off + 2] = static_cast<float>(std::min(1.8, p[off + 2] + sb * intensity));
    p[off + 3] = static_cast<float>(new_a);
  }

  Bitmap ToStraightRgba8() const {
    Bytes out(static_cast<std::size_t>(w) * h * 4U, std::byte{0});
    for (int i = 0; i < w * h; ++i) {
      const std::size_t off = static_cast<std::size_t>(i) * 4U;
      const double a = std::clamp(static_cast<double>(p[off + 3]), 0.0, 1.0);
      if (a <= 1e-4) {
        continue;
      }
      auto tonemap = [](double v) {
        v = std::max(0.0, v);
        return v / (1.0 + 0.22 * v) * 1.22;
      };
      out[off + 0] = static_cast<std::byte>(ClampU8(tonemap(p[off + 0] / a) * 255.0));
      out[off + 1] = static_cast<std::byte>(ClampU8(tonemap(p[off + 1] / a) * 255.0));
      out[off + 2] = static_cast<std::byte>(ClampU8(tonemap(p[off + 2] / a) * 255.0));
      out[off + 3] = static_cast<std::byte>(ClampU8(a * 255.0));
    }
    return Bitmap::FromRgba8(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), std::move(out), 1.0F);
  }
};

DemoVec2 DemoProject(const DemoVec3& v, double cx, double cy, double scale) {
  const double inv_z = 4.6 / std::max(0.5, 4.6 - v.z);
  return {cx + v.x * scale * inv_z, cy - v.y * scale * inv_z};
}

double DemoDistToSegment(double px, double py, double ax, double ay, double bx, double by, double& out_t) {
  const double vx = bx - ax;
  const double vy = by - ay;
  const double len2 = vx * vx + vy * vy;
  out_t = len2 > 1e-9 ? std::clamp(((px - ax) * vx + (py - ay) * vy) / len2, 0.0, 1.0) : 0.0;
  return std::hypot(px - (ax + vx * out_t), py - (ay + vy * out_t));
}

void DemoDrawGlowDisc(DemoCanvas& c, double cx, double cy, double radius, double r, double g, double b, double peak,
                      double falloff_pow, double alpha_weight) {
  const int x0 = std::max(0, static_cast<int>(std::floor(cx - radius)));
  const int y0 = std::max(0, static_cast<int>(std::floor(cy - radius)));
  const int x1 = std::min(c.w - 1, static_cast<int>(std::ceil(cx + radius)));
  const int y1 = std::min(c.h - 1, static_cast<int>(std::ceil(cy + radius)));
  for (int y = y0; y <= y1; ++y) {
    for (int x = x0; x <= x1; ++x) {
      const double d = std::hypot(x + 0.5 - cx, y + 0.5 - cy) / radius;
      if (d >= 1.0) {
        continue;
      }
      c.AddGlow(x, y, r, g, b, std::pow(1.0 - d, falloff_pow) * peak, alpha_weight);
    }
  }
}

void DemoDrawStarFlare(DemoCanvas& c, double cx, double cy, double arm_len, double r, double g, double b,
                       double strength, double rot) {
  const int x0 = std::max(0, static_cast<int>(std::floor(cx - arm_len)));
  const int y0 = std::max(0, static_cast<int>(std::floor(cy - arm_len)));
  const int x1 = std::min(c.w - 1, static_cast<int>(std::ceil(cx + arm_len)));
  const int y1 = std::min(c.h - 1, static_cast<int>(std::ceil(cy + arm_len)));
  const double ca = std::cos(rot);
  const double sa = std::sin(rot);
  for (int y = y0; y <= y1; ++y) {
    for (int x = x0; x <= x1; ++x) {
      const double dx = x + 0.5 - cx;
      const double dy = y + 0.5 - cy;
      const double dist = std::hypot(dx, dy);
      if (dist > arm_len) {
        continue;
      }
      const double lx = dx * ca + dy * sa;
      const double ly = -dx * sa + dy * ca;
      const double core = std::exp(-(dist * dist) / (arm_len * arm_len * 0.018));
      const double sh = std::exp(-std::fabs(ly) * 0.65) * std::pow(std::clamp(1.0 - std::fabs(lx) / arm_len, 0.0, 1.0), 2.4);
      const double sv = std::exp(-std::fabs(lx) * 0.65) * std::pow(std::clamp(1.0 - std::fabs(ly) / arm_len, 0.0, 1.0), 2.4);
      const double val = (core * 1.15 + (sh + sv) * 0.72) * strength;
      if (val > 0.004) {
        c.AddGlow(x, y, r, g, b, val, 0.92);
      }
    }
  }
}

void DemoDrawRibbon(DemoCanvas& c, DemoVec2 p0, DemoVec2 p1, double thickness, double r0, double g0, double b0,
                    double a0, double r1, double g1, double b1, double a1, bool additive) {
  const double pad = thickness + 2.5;
  const int x0 = std::max(0, static_cast<int>(std::floor(std::min(p0.x, p1.x) - pad)));
  const int y0 = std::max(0, static_cast<int>(std::floor(std::min(p0.y, p1.y) - pad)));
  const int x1 = std::min(c.w - 1, static_cast<int>(std::ceil(std::max(p0.x, p1.x) + pad)));
  const int y1 = std::min(c.h - 1, static_cast<int>(std::ceil(std::max(p0.y, p1.y) + pad)));
  for (int y = y0; y <= y1; ++y) {
    for (int x = x0; x <= x1; ++x) {
      double seg_t = 0.0;
      const double d = DemoDistToSegment(x + 0.5, y + 0.5, p0.x, p0.y, p1.x, p1.y, seg_t);
      const double cov = 1.0 - DemoSmoothStep(thickness * 0.5 - 0.85, thickness * 0.5 + 0.85, d);
      if (cov <= 1e-4) {
        continue;
      }
      const double cr = r0 + (r1 - r0) * seg_t;
      const double cg = g0 + (g1 - g0) * seg_t;
      const double cb = b0 + (b1 - b0) * seg_t;
      const double ca = (a0 + (a1 - a0) * seg_t) * cov;
      if (additive) {
        c.AddGlow(x, y, cr, cg, cb, ca, 0.88);
      } else {
        c.BlendOver(x, y, cr, cg, cb, ca);
      }
    }
  }
}

void DemoDrawCrystalTri(DemoCanvas& c, const DemoVec3& v0, const DemoVec3& v1, const DemoVec3& v2, double cx,
                        double cy, double scale, double phase_rad) {
  DemoVec3 n = DemoNormalize(DemoCross(v1 - v0, v2 - v0));
  const DemoVec3 centroid = (v0 + v1 + v2) * (1.0 / 3.0);
  const DemoVec3 view_dir = DemoNormalize(DemoVec3{0.0, 0.0, 4.6} - centroid);
  const double ndotv = DemoDot(n, view_dir);
  const bool back_face = ndotv < 0.0;
  if (back_face) {
    n = n * -1.0;
  }

  const DemoVec2 p0 = DemoProject(v0, cx, cy, scale);
  const DemoVec2 p1 = DemoProject(v1, cx, cy, scale);
  const DemoVec2 p2 = DemoProject(v2, cx, cy, scale);
  const double area = (p1.x - p0.x) * (p2.y - p0.y) - (p1.y - p0.y) * (p2.x - p0.x);
  if (std::fabs(area) < 1e-4) {
    return;
  }

  const int x0 = std::max(0, static_cast<int>(std::floor(std::min({p0.x, p1.x, p2.x}) - 2.0)));
  const int y0 = std::max(0, static_cast<int>(std::floor(std::min({p0.y, p1.y, p2.y}) - 2.0)));
  const int x1 = std::min(c.w - 1, static_cast<int>(std::ceil(std::max({p0.x, p1.x, p2.x}) + 2.0)));
  const int y1 = std::min(c.h - 1, static_cast<int>(std::ceil(std::max({p0.y, p1.y, p2.y}) + 2.0)));

  const DemoVec3 key_light = DemoNormalize({-0.55, 0.72, 0.65});
  const DemoVec3 rim_light = DemoNormalize({0.78, 0.30, 0.48});
  const DemoVec3 fill_light = DemoNormalize({0.0, -0.75, 0.55});
  const double diff_key = std::max(0.0, DemoDot(n, key_light));
  const double diff_rim = std::max(0.0, DemoDot(n, rim_light));
  const double diff_fill = std::max(0.0, DemoDot(n, fill_light));
  const double spec_key = std::pow(std::max(0.0, DemoDot(n, DemoNormalize(key_light + view_dir))), 38.0);
  const double spec_rim = std::pow(std::max(0.0, DemoDot(n, DemoNormalize(rim_light + view_dir))), 26.0);
  const double fresnel = std::pow(1.0 - std::fabs(ndotv), 2.3);

  const double disp = 0.5 + 0.5 * std::sin(n.x * 3.1 + n.y * 2.4 + phase_rad);
  double base_r = back_face ? (0.48 + 0.32 * diff_key) : (0.96 * (1.0 - 0.35 * disp) + 0.55 * disp);
  double base_g = back_face ? (0.36 + 0.26 * diff_rim) : (0.76 * (1.0 - 0.25 * disp) + 0.80 * disp);
  double base_b = back_face ? (0.78 + 0.20 * diff_fill) : (0.42 * (1.0 - 0.65 * disp) + 1.00 * disp);

  const double fr = base_r * (0.28 + 0.65 * diff_key + 0.25 * diff_fill) + 0.35 * diff_rim * 0.65 +
                    spec_key * 1.35 + spec_rim * 0.41 + fresnel * 0.45;
  const double fg = base_g * (0.28 + 0.65 * diff_key + 0.25 * diff_fill) + 0.35 * diff_rim * 0.85 +
                    spec_key * 1.25 + spec_rim * 0.51 + fresnel * 0.42;
  const double fb = base_b * (0.30 + 0.62 * diff_key + 0.30 * diff_fill) + 0.35 * diff_rim * 1.15 +
                    spec_key * 1.10 + spec_rim * 0.63 + fresnel * 0.52;
  const double facet_alpha = back_face ? (0.58 + 0.18 * fresnel) : (0.76 + 0.22 * fresnel + 0.12 * spec_key);

  auto edge_dist = [](double px, double py, const DemoVec2& a, const DemoVec2& b, double sign) {
    const double dx = b.x - a.x;
    const double dy = b.y - a.y;
    const double len = std::max(1e-6, std::hypot(dx, dy));
    return sign * ((px - a.x) * dy - (py - a.y) * dx) / len;
  };
  const double orient = area > 0.0 ? -1.0 : 1.0;

  for (int y = y0; y <= y1; ++y) {
    for (int x = x0; x <= x1; ++x) {
      const double px = x + 0.5;
      const double py = y + 0.5;
      const double min_d = std::min({edge_dist(px, py, p0, p1, orient), edge_dist(px, py, p1, p2, orient),
                                     edge_dist(px, py, p2, p0, orient)});
      if (min_d < -1.0) {
        continue;
      }
      const double cov = DemoSmoothStep(-0.85, 0.85, min_d);
      const double ridge = (!back_face) ? (1.0 - DemoSmoothStep(0.0, 2.0, std::max(0.0, min_d))) * 0.48 : 0.0;
      c.BlendOver(x, y, fr + ridge * 1.05, fg + ridge * 0.96, fb + ridge * 0.85,
                  std::clamp(facet_alpha + ridge * 0.25, 0.0, 1.0) * cov);
    }
  }
}

void DemoDrawRingHalf(DemoCanvas& c, double cx, double cy, double scale, double radius, double tilt_x, double tilt_y,
                      double spin, bool front_half, bool is_outer, double t, double px_scale) {
  constexpr int kSegs = 120;
  auto ring_pt = [&](double ang) -> DemoVec3 {
    DemoVec3 p{std::cos(ang) * radius, std::sin(ang) * radius, 0.0};
    return DemoRotY(DemoRotX(DemoRotZ(p, spin), tilt_x), tilt_y);
  };

  for (int i = 0; i < kSegs; ++i) {
    const double a0 = (2.0 * kPi * i) / kSegs;
    const double a1 = (2.0 * kPi * (i + 1)) / kSegs;
    const DemoVec3 v0 = ring_pt(a0);
    const DemoVec3 v1 = ring_pt(a1);
    const double zmid = 0.5 * (v0.z + v1.z);
    if ((zmid >= 0.0) != front_half) {
      continue;
    }
    const DemoVec2 p0 = DemoProject(v0, cx, cy, scale);
    const DemoVec2 p1 = DemoProject(v1, cx, cy, scale);
    const double sheen = std::pow(0.5 + 0.5 * std::cos(a0 - t * 4.0 * kPi + (is_outer ? 0.4 : -1.1)), 6.0);
    const double depth = 0.55 + 0.45 * std::clamp((zmid / radius + 1.0) * 0.5, 0.0, 1.0);

    if (is_outer) {
      const double r = (0.86 + 0.35 * sheen) * depth;
      const double g = (0.68 + 0.35 * sheen) * depth;
      const double b = (0.34 + 0.38 * sheen) * depth;
      const double thick = (3.4 + 1.2 * depth) * px_scale;
      DemoDrawRibbon(c, p0, p1, thick, r, g, b, 0.92, r, g, b, 0.92, false);
      if (sheen > 0.35) {
        DemoDrawRibbon(c, p0, p1, thick * 1.9, 1.0, 0.88, 0.55, sheen * 0.28, 1.0, 0.88, 0.55, sheen * 0.28, true);
      }
      if (i % 4 == 0) {
        const double inner_r = (i % 12 == 0) ? (radius - 0.13) : (radius - 0.075);
        const DemoVec3 tk = DemoRotY(DemoRotX(DemoRotZ({std::cos(a0) * inner_r, std::sin(a0) * inner_r, 0.0}, spin), tilt_x), tilt_y);
        DemoDrawRibbon(c, p0, DemoProject(tk, cx, cy, scale), ((i % 12 == 0) ? 2.1 : 1.25) * px_scale,
                       1.0 * depth, 0.85 * depth, 0.52 * depth, 0.85, 0.95 * depth, 0.78 * depth, 0.44 * depth, 0.35, false);
      }
    } else {
      const double r = (0.58 + 0.45 * sheen) * depth;
      const double g = (0.78 + 0.35 * sheen) * depth;
      const double b = (1.00 + 0.25 * sheen) * depth;
      DemoDrawRibbon(c, p0, p1, (2.2 + 0.8 * depth) * px_scale, r, g, b, 0.84, r, g, b, 0.84, false);
    }
  }

  if (!is_outer) {
    for (int sat = 0; sat < 3; ++sat) {
      const double head_ang = t * 2.0 * kPi + (sat * 2.0 * kPi / 3.0);
      constexpr int kSteps = 20;
      for (int s = 0; s < kSteps; ++s) {
        const double f0 = static_cast<double>(s) / kSteps;
        const double f1 = static_cast<double>(s + 1) / kSteps;
        const DemoVec3 v0 = ring_pt(head_ang - 1.05 * f0);
        const DemoVec3 v1 = ring_pt(head_ang - 1.05 * f1);
        if ((0.5 * (v0.z + v1.z) >= 0.0) != front_half) {
          continue;
        }
        const double tr = (sat == 0) ? 1.0 : (sat == 1 ? 0.52 : 0.82);
        const double tg = (sat == 0) ? 0.86 : (sat == 1 ? 0.84 : 0.62);
        const double tb = (sat == 0) ? 0.48 : (sat == 1 ? 1.00 : 1.00);
        DemoDrawRibbon(c, DemoProject(v0, cx, cy, scale), DemoProject(v1, cx, cy, scale),
                       5.2 * px_scale * (1.0 - f0 * 0.78), tr, tg, tb, std::pow(1.0 - f0, 1.8) * 0.78, tr, tg, tb,
                       std::pow(1.0 - f1, 1.8) * 0.78, true);
      }
      const DemoVec3 hv = ring_pt(head_ang);
      if ((hv.z >= 0.0) == front_half) {
        const DemoVec2 hp = DemoProject(hv, cx, cy, scale);
        DemoDrawStarFlare(c, hp.x, hp.y, 18.0 * px_scale, (sat == 0) ? 1.0 : 0.72, 0.92, (sat == 0) ? 0.70 : 1.0,
                          0.92, head_ang * 0.5);
      }
    }
  }
}

Bitmap RenderCrystalAstrolabeFrame(int width, int height, int f, int frame_count) {
  DemoCanvas canvas(width, height);
  const double t = (frame_count > 1) ? (static_cast<double>(f) / static_cast<double>(frame_count)) : 0.0;
  const double phase = t * 2.0 * kPi;
  const double cx = width * 0.5;
  const double cy = height * 0.5;
  const double min_dim = static_cast<double>(std::min(width, height));
  const double scale = min_dim * 0.295;
  const double px_scale = min_dim / 512.0;
  const double bob = 0.045 * std::sin(phase * 2.0);

  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      const double dx = (x + 0.5 - cx) / (width * 0.48);
      const double dy = (y + 0.5 - cy) / (height * 0.48);
      const double r = std::hypot(dx, dy);
      if (r >= 0.98) {
        continue;
      }
      const double ang = std::atan2(dy, dx);
      const double edge_fade = 1.0 - DemoSmoothStep(0.76, 0.98, r);
      const double gold_w = (std::exp(-r * r * 5.2) * (0.48 + 0.06 * std::sin(phase * 2.0)) +
                             std::pow(0.5 + 0.5 * std::cos(ang * 8.0 - phase), 3.0) * std::exp(-r * r * 3.8) *
                                 DemoSmoothStep(0.08, 0.25, r) * 0.22) *
                            edge_fade;
      const double cool_w = std::exp(-std::pow((r - 0.56) * 4.2, 2.0)) * 0.14 * edge_fade;
      if (gold_w + cool_w > 0.002) {
        canvas.AddGlow(x, y, 1.0, 0.80, 0.38, gold_w, 0.72);
        canvas.AddGlow(x, y, 0.40, 0.66, 1.0, cool_w, 0.65);
      }
    }
  }

  const double outer_tx = 1.08 + 0.08 * std::sin(phase);
  const double outer_ty = 0.22 * std::cos(phase);
  const double inner_tx = -0.96 + 0.10 * std::cos(phase);
  const double inner_ty = -0.35 + 0.12 * std::sin(phase);

  DemoDrawRingHalf(canvas, cx, cy, scale, 1.24, outer_tx, outer_ty, phase * 0.5, false, true, t, px_scale);
  DemoDrawRingHalf(canvas, cx, cy, scale, 0.94, inner_tx, inner_ty, -phase, false, false, t, px_scale);

  constexpr int kSides = 8;
  auto xform = [&](DemoVec3 p) -> DemoVec3 {
    p = DemoRotX(DemoRotZ(DemoRotY(p, phase), 0.18 * std::sin(phase)), 0.16);
    p.y += bob;
    return p;
  };
  const DemoVec3 top_apex = xform({0.0, 0.84, 0.0});
  const DemoVec3 bot_apex = xform({0.0, -0.92, 0.0});
  std::array<DemoVec3, kSides> crown{};
  std::array<DemoVec3, kSides> girdle{};
  for (int i = 0; i < kSides; ++i) {
    const double ag = (2.0 * kPi * i) / kSides;
    const double ac = ag + (kPi / kSides);
    girdle[i] = xform({std::cos(ag) * 0.50, 0.08, std::sin(ag) * 0.50});
    crown[i] = xform({std::cos(ac) * 0.34, 0.48, std::sin(ac) * 0.34});
  }

  struct Tri {
    DemoVec3 a, b, c;
    double z_avg;
  };
  std::vector<Tri> tris;
  tris.reserve(kSides * 4);
  auto push_tri = [&](const DemoVec3& a, const DemoVec3& b, const DemoVec3& c) {
    tris.push_back({a, b, c, (a.z + b.z + c.z) / 3.0});
  };
  for (int i = 0; i < kSides; ++i) {
    const int next = (i + 1) % kSides;
    push_tri(top_apex, crown[i], crown[next]);
    push_tri(crown[i], girdle[i], girdle[next]);
    push_tri(crown[i], girdle[next], crown[next]);
    push_tri(girdle[i], bot_apex, girdle[next]);
  }
  std::sort(tris.begin(), tris.end(), [](const Tri& l, const Tri& r) { return l.z_avg < r.z_avg; });
  for (const auto& tri : tris) {
    DemoDrawCrystalTri(canvas, tri.a, tri.b, tri.c, cx, cy, scale, phase);
  }

  DemoDrawRingHalf(canvas, cx, cy - scale * (0.94 + bob), scale * 0.36, 0.72, 1.28, 0.0, phase * 2.0, false, true, t, px_scale);
  DemoDrawRingHalf(canvas, cx, cy - scale * (0.94 + bob), scale * 0.36, 0.72, 1.28, 0.0, phase * 2.0, true, true, t, px_scale);
  DemoDrawRingHalf(canvas, cx, cy, scale, 0.94, inner_tx, inner_ty, -phase, true, false, t, px_scale);
  DemoDrawRingHalf(canvas, cx, cy, scale, 1.24, outer_tx, outer_ty, phase * 0.5, true, true, t, px_scale);

  const DemoVec2 top_2d = DemoProject(top_apex, cx, cy, scale);
  DemoDrawStarFlare(canvas, top_2d.x, top_2d.y, 28.0 * px_scale, 1.0, 0.94, 0.78, 0.70 + 0.30 * std::sin(phase * 3.0), phase * 0.25);

  for (int i = 0; i < kSides; i += 2) {
    if (girdle[i].z > 0.28) {
      const DemoVec2 gp = DemoProject(girdle[i], cx, cy, scale);
      const double s = DemoSmoothStep(0.28, 0.50, girdle[i].z);
      DemoDrawStarFlare(canvas, gp.x, gp.y, 22.0 * px_scale * s, 0.92, 0.96, 1.0, 0.75 * s, -phase * 0.5);
    }
  }

  for (int i = 0; i < 34; ++i) {
    auto hash01 = [](double v) {
      const double h = std::fmod(v, 1.0);
      return h < 0.0 ? h + 1.0 : h;
    };
    const double u1 = hash01(std::sin(i * 12.9898 + 4.1414) * 43758.5453);
    const double u2 = hash01(std::sin(i * 78.233 + 1.618) * 24634.6345);
    const double u3 = hash01(std::sin(i * 39.425 + 7.123) * 19283.4712);
    const double life = std::fmod(t + u1, 1.0);
    const double env = std::sin(life * kPi) * std::sin(life * kPi);
    const double orbit_r = (0.42 + 0.95 * u2) * scale;
    const double theta = u3 * 2.0 * kPi + life * 1.4;
    const double px = cx + std::cos(theta) * orbit_r;
    const double py = cy + (0.62 - 1.30 * life) * scale + std::sin(theta * 2.0) * 14.0 * px_scale;
    const bool bokeh = (i % 4 == 0);
    const double rad = (bokeh ? (7.0 + 7.0 * u3) : (2.4 + 2.6 * u3)) * px_scale;
    const bool warm = (i % 3 != 0);
    DemoDrawGlowDisc(canvas, px, py, bokeh ? rad : rad * 1.8, warm ? 1.0 : 0.65, warm ? 0.84 : 0.88,
                     warm ? 0.46 : 1.0, (bokeh ? 0.34 : 0.82) * env, bokeh ? 1.5 : 2.2, bokeh ? 0.72 : 0.90);
  }
  return canvas.ToStraightRgba8();
}

} // namespace

std::vector<Bitmap> GenerateDemoSequence(
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t frame_count) {
  std::vector<Bitmap> frames(frame_count);
  if (frame_count == 0U || width == 0U || height == 0U) {
    return frames;
  }
  const unsigned int num_threads = std::max(1U, std::min({8U, frame_count, std::thread::hardware_concurrency()}));
  if (num_threads <= 1U || frame_count <= 4U) {
    for (std::uint32_t f = 0; f < frame_count; ++f) {
      frames[f] = RenderCrystalAstrolabeFrame(static_cast<int>(width), static_cast<int>(height),
                                              static_cast<int>(f), static_cast<int>(frame_count));
    }
    return frames;
  }
  std::vector<std::thread> pool;
  pool.reserve(num_threads);
  for (unsigned int tid = 0; tid < num_threads; ++tid) {
    pool.emplace_back([&, tid]() {
      for (std::uint32_t f = tid; f < frame_count; f += num_threads) {
        frames[f] = RenderCrystalAstrolabeFrame(static_cast<int>(width), static_cast<int>(height),
                                                static_cast<int>(f), static_cast<int>(frame_count));
      }
    });
  }
  for (auto& th : pool) {
    th.join();
  }
  return frames;
}

AlphaPackResult PackBitmapsToAlphaVideo(
    const std::vector<Bitmap>& frames,
    const AlphaPackOptions& options,
    const std::function<void(std::uint32_t, std::uint32_t)>& on_progress) {
  AlphaPackResult result{};
  if (frames.empty()) {
    result.error = "No input frames supplied";
    return result;
  }
  if (!frames[0].HasValue() || frames[0].PixelWidth() == 0 || frames[0].PixelHeight() == 0) {
    result.error = "First input frame has empty pixel storage";
    return result;
  }
  if (options.fps == 0 || options.fps > 120) {
    result.error = "FPS must be between 1 and 120";
    return result;
  }
  if (options.format == AlphaPackOutputFormat::SplitMp4 && options.layout == AlphaPackLayout::VapHalfResAlpha) {
    result.error = "VapHalfResAlpha requires TencentVapMp4 or AlphaPlayerPackage output so metadata rectangles are preserved";
    return result;
  }

  const std::uint32_t base_w = frames[0].PixelWidth();
  const std::uint32_t base_h = frames[0].PixelHeight();
  const AlphaPackGeometry geom = ComputePackGeometry(base_w, base_h, options.layout, options.format);
  result.geometry = geom;

  // Determine destination MP4 path and ensure parent directory exists.
  File mp4_file = options.output_path;
  std::optional<File> config_file;
  if (options.format == AlphaPackOutputFormat::AlphaPlayerPackage) {
    if (!options.output_path.CreateDirectories()) {
      result.error = "Failed to create AlphaPlayer package directory: " + options.output_path.Path();
      return result;
    }
    mp4_file = options.output_path.Child("effect.mp4");
    config_file = options.output_path.Child("config.json");
  } else {
    if (auto parent = mp4_file.Parent()) {
      (void)parent->CreateDirectories();
    }
  }
  (void)mp4_file.Delete();

  // Compute sensible default bitrate scaled by coded pixel area and FPS.
  std::uint32_t bitrate = options.bitrate;
  if (bitrate == 0) {
    const double bits = static_cast<double>(geom.coded_width) * geom.coded_height * options.fps * 0.18;
    bitrate = static_cast<std::uint32_t>(std::clamp(bits, 800'000.0, 24'000'000.0));
  }

  std::mutex wake_mutex;
  std::condition_variable wake_cv;
  bool wake_flag = false;

  auto make_config = [&](media::H264Profile profile) {
    media::VideoEncoderConfig cfg{};
    cfg.codec = media::CodecId::H264;
    cfg.profile = profile;
    cfg.input.width = geom.coded_width;
    cfg.input.height = geom.coded_height;
    cfg.input.visible = media::VideoRectangle{0, 0, geom.coded_width, geom.coded_height};
    cfg.input.pixel_format = media::VideoPixelFormat::NV12;
    cfg.input.aspect_width = 1;
    cfg.input.aspect_height = 1;
    cfg.input.primaries = media::ColorPrimaries::BT709;
    cfg.input.transfer = media::ColorTransfer::BT709;
    cfg.input.matrix = media::ColorMatrix::BT709;
    cfg.input.range = media::ColorRange::Limited;
    cfg.frame_rate_numerator = options.fps;
    cfg.frame_rate_denominator = 1;
    cfg.bitrate = bitrate;
    cfg.key_frame_interval = options.fps;
    cfg.max_b_frames = 0;
    cfg.input_storage = media::VideoStorage::Cpu;
    cfg.wakeup = [&] {
      {
        std::lock_guard lock(wake_mutex);
        wake_flag = true;
      }
      wake_cv.notify_all();
    };
    return cfg;
  };

  auto enc_res = media::VideoEncoder::Create(make_config(media::H264Profile::High));
  if (!enc_res.Succeeded()) {
    enc_res = media::VideoEncoder::Create(make_config(media::H264Profile::Main));
  }
  if (!enc_res.Succeeded()) {
    enc_res = media::VideoEncoder::Create(make_config(media::H264Profile::Baseline));
  }
  if (!enc_res.Succeeded()) {
    result.error = "Failed to initialize H.264 VideoEncoder: " + enc_res.Error().message;
    return result;
  }
  media::VideoEncoder encoder = std::move(enc_res).Value();

  std::optional<media::MediaMuxer> muxer;
  bool saw_eos = false;
  std::uint32_t written_packets = 0;
  std::string fatal_error;

  constexpr std::uint32_t kTimescale = 90000U;
  const std::int64_t ticks_per_frame = static_cast<std::int64_t>(kTimescale / options.fps);

  auto drain_encoder = [&]() -> bool {
    for (;;) {
      auto read_res = encoder.TryRead();
      if (!read_res.Succeeded()) {
        fatal_error = "VideoEncoder::TryRead failed: " + read_res.Error().message;
        return false;
      }
      if (!read_res.Value().has_value()) {
        return true;
      }
      auto& item = *read_res.Value();
      if (const auto* vfmt = std::get_if<media::VideoEncodeFormat>(&item)) {
        if (!muxer.has_value()) {
          auto stream_res = mp4_file.OpenRandomAccess(FileAccessMode::ReadWrite, FileOpenMode::CreateNew);
          if (!stream_res.Succeeded()) {
            fatal_error = "Failed to open output MP4 stream: " + stream_res.Error().message;
            return false;
          }

          media::MediaSampleDescription desc{};
          desc.codec = vfmt->codec;
          desc.framing = media::PacketFraming::LengthPrefixedNals;
          desc.initialization_data = vfmt->initialization_data;
          desc.coded_width = vfmt->width;
          desc.coded_height = vfmt->height;
          desc.visible = vfmt->visible;
          desc.sample_entry = "avc1";

          media::MediaTrack track{};
          track.id = 1;
          track.kind = media::TrackKind::Video;
          track.timescale = kTimescale;
          track.descriptions.push_back(std::move(desc));
          track.default_duration = media::MediaTimestamp{ticks_per_frame, kTimescale};

          const std::array<media::MediaTrack, 1> tracks = {std::move(track)};
          media::MediaMuxerOptions mux_opts{};
          mux_opts.layout = media::ContainerLayout::FastStart;
          auto mux_res = media::MediaMuxer::Open(
              std::move(stream_res).Value(), media::ContainerFormat::Mp4, tracks, mux_opts);
          if (!mux_res.Succeeded()) {
            fatal_error = "MediaMuxer::Open failed: " + mux_res.Error().message;
            return false;
          }
          muxer.emplace(std::move(mux_res).Value());
        }
      } else if (const auto* pkt = std::get_if<media::EncodedPacket>(&item)) {
        if (!muxer.has_value()) {
          fatal_error = "VideoEncoder emitted a packet before VideoEncodeFormat";
          return false;
        }
        media::ContainerPacket cp{};
        cp.track_id = 1;
        cp.data = pkt->data;
        cp.pts = pkt->pts.Rescale(kTimescale).value_or(pkt->pts);
        cp.dts = pkt->dts ? pkt->dts->Rescale(kTimescale).value_or(*pkt->dts) : cp.pts;
        cp.duration = pkt->duration ? pkt->duration->Rescale(kTimescale).value_or(*pkt->duration)
                                    : media::MediaTimestamp{ticks_per_frame, kTimescale};
        cp.sync_sample = pkt->key_frame;
        cp.sample_description_index = 1;

        auto write_res = muxer->TryWrite(cp);
        if (!write_res.Succeeded()) {
          fatal_error = "MediaMuxer::TryWrite failed: " + write_res.Error().message;
          return false;
        }
        ++written_packets;
      } else if (std::holds_alternative<media::EndOfStream>(item)) {
        saw_eos = true;
        return true;
      }
    }
  };

  auto wait_for_wakeup = [&]() {
    std::unique_lock lock(wake_mutex);
    wake_cv.wait_for(lock, std::chrono::milliseconds(15), [&] { return wake_flag; });
    wake_flag = false;
  };

  const auto total_frames = static_cast<std::uint32_t>(frames.size());
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);

  for (std::uint32_t i = 0; i < total_frames; ++i) {
    Bitmap normalized = frames[i];
    if (!normalized.HasValue()) {
      result.error = "Input frame " + std::to_string(i) + " is empty";
      encoder.Close();
      return result;
    }
    if (normalized.PixelWidth() != base_w || normalized.PixelHeight() != base_h) {
      normalized = normalized.Resize(base_w, base_h, ImageSampling::Linear);
    }

    const media::VideoFrame vf =
        PackRgbaToNv12Frame(normalized, geom, options.color_mode, options.dilate_transparent_edges, i, options.fps);
    if (!vf.Validate()) {
      result.error = "Generated NV12 frame failed VideoFrame::Validate()";
      encoder.Close();
      return result;
    }

    for (;;) {
      if (!drain_encoder()) {
        encoder.Close();
        result.error = fatal_error;
        return result;
      }
      auto sub = encoder.TrySubmit(vf);
      if (!sub.Succeeded()) {
        encoder.Close();
        result.error = "VideoEncoder::TrySubmit failed: " + sub.Error().message;
        return result;
      }
      if (sub.Value() == media::SubmitStatus::Accepted) {
        break;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        encoder.Close();
        result.error = "Timed out waiting for VideoEncoder input capacity";
        return result;
      }
      wait_for_wakeup();
    }

    if (on_progress) {
      on_progress(i + 1U, total_frames);
    }
  }

  // Seal input and drain until EndOfStream.
  for (;;) {
    auto fin = encoder.Finish();
    if (fin.Succeeded()) {
      break;
    }
    if (fin.Error().code == media::CodecErrorCode::InvalidState &&
        std::chrono::steady_clock::now() < deadline) {
      if (!drain_encoder()) {
        encoder.Close();
        result.error = fatal_error;
        return result;
      }
      wait_for_wakeup();
      continue;
    }
    encoder.Close();
    result.error = "VideoEncoder::Finish failed: " + fin.Error().message;
    return result;
  }

  while (!saw_eos) {
    if (!drain_encoder()) {
      encoder.Close();
      result.error = fatal_error;
      return result;
    }
    if (!saw_eos) {
      if (std::chrono::steady_clock::now() >= deadline) {
        encoder.Close();
        result.error = "Timed out waiting for VideoEncoder EndOfStream";
        return result;
      }
      wait_for_wakeup();
    }
  }

  encoder.Close();

  if (!muxer.has_value()) {
    result.error = "VideoEncoder produced no video format or packets";
    return result;
  }

  auto mux_fin = muxer->Finish();
  if (!mux_fin.Succeeded()) {
    result.error = "MediaMuxer::Finish failed: " + mux_fin.Error().message;
    return result;
  }
  muxer.reset();

  // Append metadata according to selected output format.
  if (options.format == AlphaPackOutputFormat::TencentVapMp4) {
    const std::string vap_json = BuildVapVapcJson(geom, total_frames, options.fps);
    std::string box_err;
    if (!AppendMp4VapcBox(mp4_file, vap_json, box_err)) {
      result.error = std::move(box_err);
      return result;
    }
    result.primary_output = mp4_file;
    result.playback_source = AlphaVideoSource::FromFile(mp4_file, AlphaPacking::Auto, options.color_mode);
  } else if (options.format == AlphaPackOutputFormat::AlphaPlayerPackage) {
    const std::string cfg_json = BuildAlphaPlayerConfigJson(geom, "effect.mp4", options.alphaplayer_align);
    if (!config_file->WriteString(cfg_json)) {
      result.error = "Failed to write AlphaPlayer config.json: " + config_file->Path();
      return result;
    }
    result.primary_output = *config_file;
    result.playback_source = AlphaVideoSource::FromAlphaPlayerPackage(
        *config_file, AlphaOrientationPreference::Auto, options.color_mode);
  } else {
    result.primary_output = mp4_file;
    result.playback_source =
        AlphaVideoSource::FromFile(mp4_file, ToAlphaPacking(options.layout), options.color_mode);
  }

  std::error_code ec;
  result.mp4_bytes = static_cast<std::uint64_t>(std::filesystem::file_size(PathFromUtf8(mp4_file.Path()), ec));
  result.video_output = mp4_file;
  result.encoded_frames = written_packets;
  result.succeeded = true;
  return result;
}

} // namespace huxerui::alphavideo::packer
