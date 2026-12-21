#include <huxerui/alphavideo.h>

#include "compositor/cpu_compositor.h"
#include "compositor/layout_math.h"
#include "metadata/alpha_config_parser.h"
#include "metadata/json_lite.h"
#include "metadata/mp4_vapc_scanner.h"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

using namespace huxerui;
using namespace huxerui::alphavideo;
using namespace huxerui::alphavideo::detail;

namespace {

int g_failures = 0;

void Check(bool condition, const char* expr, int line) {
  if (!condition) {
    std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
    ++g_failures;
  }
}

#define EXPECT(cond) Check((cond), #cond, __LINE__)
#define EXPECT_NEAR(a, b, eps) Check(std::fabs((a) - (b)) <= (eps), #a " ~= " #b, __LINE__)

void AppendBe32(std::vector<std::byte>& out, std::uint32_t v) {
  out.push_back(static_cast<std::byte>((v >> 24U) & 0xFFU));
  out.push_back(static_cast<std::byte>((v >> 16U) & 0xFFU));
  out.push_back(static_cast<std::byte>((v >> 8U) & 0xFFU));
  out.push_back(static_cast<std::byte>(v & 0xFFU));
}

void AppendBe64(std::vector<std::byte>& out, std::uint64_t v) {
  AppendBe32(out, static_cast<std::uint32_t>(v >> 32U));
  AppendBe32(out, static_cast<std::uint32_t>(v & 0xFFFFFFFFU));
}

void AppendFourCc(std::vector<std::byte>& out, const char tag[4]) {
  for (int i = 0; i < 4; ++i) {
    out.push_back(static_cast<std::byte>(tag[i]));
  }
}

void AppendString(std::vector<std::byte>& out, std::string_view text) {
  for (char c : text) {
    out.push_back(static_cast<std::byte>(static_cast<unsigned char>(c)));
  }
}

void AppendBox32(std::vector<std::byte>& out, const char tag[4], std::string_view payload) {
  AppendBe32(out, static_cast<std::uint32_t>(8U + payload.size()));
  AppendFourCc(out, tag);
  AppendString(out, payload);
}

void AppendBox64(std::vector<std::byte>& out, const char tag[4], std::string_view payload) {
  AppendBe32(out, 1U);
  AppendFourCc(out, tag);
  AppendBe64(out, static_cast<std::uint64_t>(16U + payload.size()));
  AppendString(out, payload);
}

void TestJsonLite() {
  const auto parsed = ParseJson(
      R"({"info":{"v":2,"f":90,"w":720,"h":720,"fps":30,"isVapx":0,"ok":true,"nil":null,"s":"a\"b\\c\u0041"}})");
  EXPECT(parsed.Succeeded());
  const auto* info = parsed.value->Find("info");
  EXPECT(info != nullptr && info->IsObject());
  EXPECT(info->Find("v")->AsInt64() == 2);
  EXPECT(info->Find("ok")->AsBool() == true);
  EXPECT(info->Find("nil")->IsNull());
  EXPECT(*info->Find("s")->AsString() == "a\"b\\cA");

  EXPECT(!ParseJson(R"({"bad": [1, 2,)").Succeeded());
  EXPECT(!ParseJson(R"({"ok": 1} trailing)").Succeeded());
}

void TestMp4VapcScanner() {
  const std::string vap_json =
      R"({"info":{"v":2,"f":60,"w":512,"h":512,"videoW":768,"videoH":512,"fps":30,"isVapx":0,"aFrame":[512,0,256,256],"rgbFrame":[0,0,512,512]}})";

  // 1. Standard 32-bit box at end of stream.
  {
    std::vector<std::byte> mp4;
    AppendBox32(mp4, "ftyp", "isom\0\0\0\0isom");
    AppendBox32(mp4, "mdat", "0123456789abcdef");
    AppendBox32(mp4, "vapc", vap_json);
    const auto scan = ScanMp4VapcBox(mp4);
    EXPECT(scan.error.empty());
    EXPECT(scan.json.has_value());
    EXPECT(*scan.json == vap_json);
  }

  // 2. 64-bit largesize box.
  {
    std::vector<std::byte> mp4;
    AppendBox32(mp4, "ftyp", "mp42");
    AppendBox64(mp4, "vapc", vap_json);
    const auto scan = ScanMp4VapcBox(mp4);
    EXPECT(scan.error.empty());
    EXPECT(scan.json.has_value());
    EXPECT(*scan.json == vap_json);
  }

  // 3. size == 0 box extending to EOF.
  {
    std::vector<std::byte> mp4;
    AppendBox32(mp4, "ftyp", "isom");
    AppendBe32(mp4, 0U);
    AppendFourCc(mp4, "vapc");
    AppendString(mp4, vap_json);
    const auto scan = ScanMp4VapcBox(mp4);
    EXPECT(scan.error.empty());
    EXPECT(scan.json.has_value());
    EXPECT(*scan.json == vap_json);
  }

  // 4. Plain MP4 without vapc returns nullopt with no error.
  {
    std::vector<std::byte> mp4;
    AppendBox32(mp4, "ftyp", "isom");
    AppendBox32(mp4, "moov", "dummy");
    const auto scan = ScanMp4VapcBox(mp4);
    EXPECT(scan.error.empty());
    EXPECT(!scan.json.has_value());
  }

  // 5. File-based scan roundtrip.
  {
    std::vector<std::byte> mp4;
    AppendBox32(mp4, "ftyp", "isom");
    AppendBox32(mp4, "vapc", vap_json);
    const auto tmp_path = std::filesystem::temp_directory_path() / "huxerui_alphavideo_test_vapc.mp4";
    {
      std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
      ofs.write(reinterpret_cast<const char*>(mp4.data()), static_cast<std::streamsize>(mp4.size()));
    }
    const auto scan = ScanMp4VapcBox(File(tmp_path.string()));
    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);
    EXPECT(scan.error.empty());
    EXPECT(scan.json.has_value());
    EXPECT(*scan.json == vap_json);
  }
}

void TestVapAndAlphaPlayerParsers() {
  // VAP v2 with half-res alpha + isVapx=1.
  {
    const std::string json =
        R"({"info":{"v":2,"f":120,"w":720,"h":720,"videoW":1120,"videoH":720,"fps":24,"isVapx":1,"aFrame":[720,0,360,360],"rgbFrame":[0,0,720,720]}})";
    const auto res = ParseVapVapcJson(json);
    EXPECT(res.Succeeded());
    EXPECT(res.descriptor->has_vapx_fusion == true);
    EXPECT(res.descriptor->fps.has_value() && *res.descriptor->fps == 24.0);
    EXPECT(res.descriptor->declared_output_size.has_value());
    EXPECT(res.descriptor->declared_output_size->width == 720.0F);
    EXPECT(res.descriptor->declared_output_size->height == 720.0F);
    EXPECT(res.descriptor->pixel_layout.has_value());
    EXPECT(res.descriptor->pixel_layout->rgb_rect.width == 720.0F);
    EXPECT(res.descriptor->pixel_layout->alpha_rect.x == 720.0F);
    EXPECT(res.descriptor->pixel_layout->alpha_rect.width == 360.0F);
    EXPECT(res.descriptor->pixel_layout->alpha_rect.height == 360.0F);
  }

  // ByteDance AlphaPlayer config.json v1 & v2 orientation selection.
  {
    const std::string cfg = R"({
      "portrait": {
        "path": "gift_p.mp4",
        "align": 2,
        "v": 2,
        "videoW": 1088,
        "videoH": 960,
        "w": 720,
        "h": 960,
        "rgbFrame": [0, 0, 720, 960],
        "aFrame": [720, 0, 360, 480]
      },
      "landscape": {
        "path": "gift_l.mp4",
        "align": 1,
        "v": 1
      }
    })";

    const auto p_res = ParseAlphaPlayerConfigJson(cfg, AlphaOrientationPreference::Auto, Size{390.0F, 844.0F});
    EXPECT(p_res.Succeeded());
    EXPECT(p_res.descriptor->relative_media_path == "gift_p.mp4");
    EXPECT(p_res.descriptor->align == 2);
    EXPECT(p_res.descriptor->declared_output_size.has_value());
    EXPECT(p_res.descriptor->declared_output_size->width == 720.0F);
    EXPECT(p_res.descriptor->declared_output_size->height == 960.0F);

    const auto l_res = ParseAlphaPlayerConfigJson(cfg, AlphaOrientationPreference::Auto, Size{1280.0F, 720.0F});
    EXPECT(l_res.Succeeded());
    EXPECT(l_res.descriptor->relative_media_path == "gift_l.mp4");
    EXPECT(l_res.descriptor->align == 1);
    EXPECT(l_res.descriptor->fallback_packing == AlphaPacking::AlphaLeftRgbRight);
  }

  // Verify all 11 AlphaPlayer align modes (0..10: ByteDance ScaleType enum).
  {
    const auto a0 = AlphaVideoViewOptions::FromAlphaPlayerAlign(0);
    EXPECT(a0.scale_mode == AlphaScaleMode::Fill);
    const auto a1 = AlphaVideoViewOptions::FromAlphaPlayerAlign(1);
    EXPECT(a1.scale_mode == AlphaScaleMode::Contain && a1.horizontal_alignment == HorizontalAlignment::Center &&
           a1.vertical_alignment == VerticalAlignment::Center);
    const auto a2 = AlphaVideoViewOptions::FromAlphaPlayerAlign(2);
    EXPECT(a2.scale_mode == AlphaScaleMode::Cover);
    const auto a3 = AlphaVideoViewOptions::FromAlphaPlayerAlign(3);
    EXPECT(a3.scale_mode == AlphaScaleMode::FitWidth && a3.vertical_alignment == VerticalAlignment::Start);
    const auto a4 = AlphaVideoViewOptions::FromAlphaPlayerAlign(4);
    EXPECT(a4.scale_mode == AlphaScaleMode::FitWidth && a4.vertical_alignment == VerticalAlignment::End);
    const auto a5 = AlphaVideoViewOptions::FromAlphaPlayerAlign(5);
    EXPECT(a5.scale_mode == AlphaScaleMode::FitHeight && a5.horizontal_alignment == HorizontalAlignment::Start);
    const auto a6 = AlphaVideoViewOptions::FromAlphaPlayerAlign(6);
    EXPECT(a6.scale_mode == AlphaScaleMode::FitHeight && a6.horizontal_alignment == HorizontalAlignment::End);
    const auto a7 = AlphaVideoViewOptions::FromAlphaPlayerAlign(7);
    EXPECT(a7.scale_mode == AlphaScaleMode::Contain && a7.vertical_alignment == VerticalAlignment::Start);
    const auto a8 = AlphaVideoViewOptions::FromAlphaPlayerAlign(8);
    EXPECT(a8.scale_mode == AlphaScaleMode::Contain && a8.vertical_alignment == VerticalAlignment::End);
    const auto a9 = AlphaVideoViewOptions::FromAlphaPlayerAlign(9);
    EXPECT(a9.scale_mode == AlphaScaleMode::Contain && a9.horizontal_alignment == HorizontalAlignment::Start);
    const auto a10 = AlphaVideoViewOptions::FromAlphaPlayerAlign(10);
    EXPECT(a10.scale_mode == AlphaScaleMode::Contain && a10.horizontal_alignment == HorizontalAlignment::End);
  }

  // Real-world ByteDance AlphaPlayer config.json with trailing comma (as in heartbeats/config.json).
  {
    const std::string trailing_json = R"({
      "portrait": {
        "align": 2,
        "path": "heartbeats.mp4",
      },
      "landscape": {
        "path": "heartbeats.mp4",
        "align": 8,
      },
    })";
    const auto parsed = ParseAlphaPlayerConfigJson(trailing_json, AlphaOrientationPreference::Portrait, {});
    EXPECT(parsed.Succeeded());
    EXPECT(parsed.descriptor->relative_media_path.has_value() &&
           *parsed.descriptor->relative_media_path == "heartbeats.mp4");
    EXPECT(parsed.descriptor->align.has_value() && *parsed.descriptor->align == 2);
  }
}

void TestFitAlphaVideo() {
  // Contain 200x100 into 100x100 -> 100x50 centered at y=25.
  {
    const Rect r = FitAlphaVideo({200.0F, 100.0F}, {100.0F, 100.0F}, {.scale_mode = AlphaScaleMode::Contain});
    EXPECT_NEAR(r.x, 0.0F, 1e-4F);
    EXPECT_NEAR(r.y, 25.0F, 1e-4F);
    EXPECT_NEAR(r.width, 100.0F, 1e-4F);
    EXPECT_NEAR(r.height, 50.0F, 1e-4F);
  }
  // Cover 200x100 into 100x100 aligned Start -> 200x100 at x=0.
  {
    const Rect r = FitAlphaVideo(
        {200.0F, 100.0F},
        {100.0F, 100.0F},
        {.scale_mode = AlphaScaleMode::Cover, .horizontal_alignment = HorizontalAlignment::Start});
    EXPECT_NEAR(r.x, 0.0F, 1e-4F);
    EXPECT_NEAR(r.width, 200.0F, 1e-4F);
    EXPECT_NEAR(r.height, 100.0F, 1e-4F);
  }
  // FitWidth 100x200 into 200x100 aligned End (Bottom) -> 200x400 at y=-300.
  {
    const Rect r = FitAlphaVideo(
        {100.0F, 200.0F},
        {200.0F, 100.0F},
        {.scale_mode = AlphaScaleMode::FitWidth, .vertical_alignment = VerticalAlignment::End});
    EXPECT_NEAR(r.y, -300.0F, 1e-4F);
    EXPECT_NEAR(r.width, 200.0F, 1e-4F);
    EXPECT_NEAR(r.height, 400.0F, 1e-4F);
  }
}

void TestCpuCompositorGoldenPixels() {
  // 1. AlphaLeftRgbRight 8x4 packed -> 4x4 output with seam anti-bleed + alpha_cutoff + semi-transparency.
  {
    constexpr int W = 8;
    constexpr int H = 4;
    std::vector<std::uint8_t> src(W * H * 4, 0);
    auto set_px = [&](int x, int y, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a = 255) {
      const std::size_t idx = (static_cast<std::size_t>(y) * W + static_cast<std::size_t>(x)) * 4U;
      src[idx + 0] = r;
      src[idx + 1] = g;
      src[idx + 2] = b;
      src[idx + 3] = a;
    };

    for (int y = 0; y < H; ++y) {
      // Col 0: full alpha (255), pure red RGB (255, 0, 0).
      set_px(0, y, 255, 255, 255);
      set_px(4, y, 255, 0, 0);
      // Col 1: ~50% alpha (128), green-blue RGB (0, 200, 100).
      set_px(1, y, 128, 128, 128);
      set_px(5, y, 0, 200, 100);
      // Col 2: low noise alpha (4/255 = 0.0157 <= 0.03 cutoff), bright white RGB (255, 255, 255).
      set_px(2, y, 4, 4, 4);
      set_px(6, y, 255, 255, 255);
      // Col 3 (SEAM EDGE!): alpha=0 on left edge x=3, bright magenta (255, 0, 255) on right seam x=4!
      // Verify x=3 alpha does NOT bleed magenta from x=4!
      set_px(3, y, 0, 0, 0);
      set_px(7, y, 100, 150, 200);
    }

    AlphaVideoSource spec;
    spec.packing = AlphaPacking::AlphaLeftRgbRight;
    spec.color_mode = AlphaColorMode::Straight;
    spec.alpha_cutoff = 0.03F;

    const auto resolved = ResolveCompositeParams(W, H, spec, std::nullopt);
    EXPECT(resolved.Succeeded());
    EXPECT(resolved.params->output_width == 4);
    EXPECT(resolved.params->output_height == 4);

    std::vector<std::uint8_t> dst(4 * 4 * 4, 0);
    CompositeCpuPixels(
        std::as_bytes(std::span(src)), W * 4, CpuPixelOrder::Rgba8888,
        std::as_writable_bytes(std::span(dst)), 4 * 4, CpuPixelOrder::Rgba8888,
        true, *resolved.params);

    auto px = [&](int x, int y) {
      const std::size_t idx = (static_cast<std::size_t>(y) * 4 + static_cast<std::size_t>(x)) * 4U;
      return std::array<int, 4>{dst[idx], dst[idx + 1], dst[idx + 2], dst[idx + 3]};
    };

    // Col 0: (255, 0, 0, 255)
    auto c0 = px(0, 1);
    EXPECT(c0[0] == 255 && c0[1] == 0 && c0[2] == 0 && c0[3] == 255);

    // Col 1: premultiplied (~50.2% alpha = 128 -> g ~= 100, b ~= 50)
    auto c1 = px(1, 1);
    EXPECT(std::abs(c1[0] - 0) <= 1);
    EXPECT(std::abs(c1[1] - 100) <= 1);
    EXPECT(std::abs(c1[2] - 50) <= 1);
    EXPECT(std::abs(c1[3] - 128) <= 1);

    // Col 2: suppressed by alpha_cutoff -> pure (0, 0, 0, 0)
    auto c2 = px(2, 1);
    EXPECT(c2[0] == 0 && c2[1] == 0 && c2[2] == 0 && c2[3] == 0);

    // Col 3: seam edge has alpha 0, must remain strictly (0, 0, 0, 0) with zero seam bleed!
    auto c3 = px(3, 1);
    EXPECT(c3[0] == 0 && c3[1] == 0 && c3[2] == 0 && c3[3] == 0);
  }

  // 2. Premultiplied color mode: must NOT double-darken RGB and must clamp RGB <= alpha.
  {
    constexpr int W = 4;
    constexpr int H = 2;
    std::vector<std::uint8_t> src(W * H * 4, 0);
    for (int y = 0; y < H; ++y) {
      // Left=RGB (premultiplied), Right=Alpha (RgbLeftAlphaRight)
      // x=0: RGB=(100, 50, 0), alpha=128 -> must remain (100, 50, 0, 128), NOT (50, 25, 0, 128)!
      // x=1: RGB=(220, 180, 100), alpha=128 (codec ringing rgb>a) -> clamped to (128, 128, 100, 128)!
      const std::size_t row = static_cast<std::size_t>(y) * W * 4U;
      src[row + 0] = 100; src[row + 1] = 50;  src[row + 2] = 0;   src[row + 3] = 255;
      src[row + 4] = 220; src[row + 5] = 180; src[row + 6] = 100; src[row + 7] = 255;
      src[row + 8] = 128; src[row + 9] = 128; src[row + 10] = 128; src[row + 11] = 255;
      src[row + 12] = 128; src[row + 13] = 128; src[row + 14] = 128; src[row + 15] = 255;
    }

    AlphaVideoSource spec;
    spec.packing = AlphaPacking::RgbLeftAlphaRight;
    spec.color_mode = AlphaColorMode::Premultiplied;
    const auto resolved = ResolveCompositeParams(W, H, spec, std::nullopt);
    EXPECT(resolved.Succeeded());

    std::vector<std::uint8_t> dst(2 * 2 * 4, 0);
    CompositeCpuPixels(
        std::as_bytes(std::span(src)), W * 4, CpuPixelOrder::Rgba8888,
        std::as_writable_bytes(std::span(dst)), 2 * 4, CpuPixelOrder::Rgba8888,
        true, *resolved.params);

    EXPECT(std::abs(int(dst[0]) - 100) <= 1);
    EXPECT(std::abs(int(dst[1]) - 50) <= 1);
    EXPECT(dst[2] == 0);
    EXPECT(std::abs(int(dst[3]) - 128) <= 1);

    EXPECT(std::abs(int(dst[4]) - 128) <= 1);
    EXPECT(std::abs(int(dst[5]) - 128) <= 1);
    EXPECT(std::abs(int(dst[6]) - 100) <= 1);
    EXPECT(std::abs(int(dst[7]) - 128) <= 1);
  }

  // 3. Half-resolution VAP Custom layout (6x4 packed: 4x4 RGB left, 2x2 Alpha top-right).
  {
    constexpr int W = 6;
    constexpr int H = 4;
    std::vector<std::uint8_t> src(W * H * 4, 0);
    auto set_px = [&](int x, int y, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
      const std::size_t idx = (static_cast<std::size_t>(y) * W + static_cast<std::size_t>(x)) * 4U;
      src[idx] = r; src[idx + 1] = g; src[idx + 2] = b; src[idx + 3] = 255;
    };
    for (int y = 0; y < 4; ++y) {
      for (int x = 0; x < 4; ++x) {
        set_px(x, y, 200, 100, 50);
      }
    }
    // 2x2 alpha region at [4..5, 0..1]: uniform 255.
    for (int y = 0; y < 2; ++y) {
      for (int x = 4; x < 6; ++x) {
        set_px(x, y, 255, 255, 255);
      }
    }

    AlphaVideoSource spec;
    spec.packing = AlphaPacking::Custom;
    spec.custom_layout = AlphaRegionLayout{
        .rgb_rect = Rect{0.0F, 0.0F, 4.0F / 6.0F, 1.0F},
        .alpha_rect = Rect{4.0F / 6.0F, 0.0F, 2.0F / 6.0F, 0.5F},
        .normalized = true,
    };

    const auto resolved = ResolveCompositeParams(W, H, spec, std::nullopt);
    EXPECT(resolved.Succeeded());
    EXPECT(resolved.params->output_width == 4);
    EXPECT(resolved.params->output_height == 4);

    std::vector<std::uint8_t> dst(4 * 4 * 4, 0);
    CompositeCpuPixels(
        std::as_bytes(std::span(src)), W * 4, CpuPixelOrder::Rgba8888,
        std::as_writable_bytes(std::span(dst)), 4 * 4, CpuPixelOrder::Rgba8888,
        true, *resolved.params);
    for (int i = 0; i < 16; ++i) {
      EXPECT(dst[i * 4 + 0] == 200);
      EXPECT(dst[i * 4 + 1] == 100);
      EXPECT(dst[i * 4 + 2] == 50);
      EXPECT(dst[i * 4 + 3] == 255);
    }
  }
}

} // namespace

int main() {
  TestJsonLite();
  TestMp4VapcScanner();
  TestVapAndAlphaPlayerParsers();
  TestFitAlphaVideo();
  TestCpuCompositorGoldenPixels();

  if (g_failures == 0) {
    std::cout << "All alphavideo_unit_tests passed.\n";
    return EXIT_SUCCESS;
  }
  std::cerr << g_failures << " assertion(s) failed in alphavideo_unit_tests.\n";
  return EXIT_FAILURE;
}
