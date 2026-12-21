#include "packer_core.h"

#include <huxerui/alphavideo.h>
#include <huxerui/media_container.h>

#include "metadata/alpha_config_parser.h"
#include "metadata/mp4_vapc_scanner.h"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

using namespace huxerui;
using namespace huxerui::alphavideo;
using namespace huxerui::alphavideo::detail;
using namespace huxerui::alphavideo::packer;

namespace {

int g_failures = 0;

void Check(bool condition, const char* expr, int line) {
  if (!condition) {
    std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
    ++g_failures;
  }
}

#define EXPECT(cond) Check((cond), #cond, __LINE__)

void TestNaturalOrder() {
  EXPECT(NaturalLess("frame_2.png", "frame_10.png"));
  EXPECT(!NaturalLess("frame_10.png", "frame_2.png"));
  EXPECT(NaturalLess("img_001.png", "img_002.png"));
  EXPECT(NaturalLess("A1.png", "b2.png"));
}

void TestEndToEndVapHalfResAndAlphaPlayer() {
  const auto frames = GenerateDemoSequence(128, 128, 12);
  EXPECT(frames.size() == 12);

  const auto tmp_root = std::filesystem::temp_directory_path() / "huxerui_alphavideo_packer_e2e";
  std::error_code ec;
  std::filesystem::remove_all(tmp_root, ec);
  std::filesystem::create_directories(tmp_root, ec);

  // 1. Pack Tencent VAP Half-Res MP4 with real H.264 hardware encoder + FastStart MP4 muxer + vapc box!
  {
    const auto vap_path = tmp_root / "demo_vap.mp4";
    AlphaPackOptions opts{};
    opts.output_path = File(vap_path.string());
    opts.format = AlphaPackOutputFormat::TencentVapMp4;
    opts.layout = AlphaPackLayout::VapHalfResAlpha;
    opts.fps = 30;
    opts.dilate_transparent_edges = true;

    std::uint32_t last_progress = 0;
    const AlphaPackResult res = PackBitmapsToAlphaVideo(frames, opts, [&](std::uint32_t done, std::uint32_t total) {
      EXPECT(total == 12);
      last_progress = done;
    });

    if (!res.succeeded) {
      std::cerr << "[FAIL] VAP pack failed: " << res.error << "\n";
      ++g_failures;
      return;
    }

    EXPECT(last_progress == 12);
    EXPECT(res.encoded_frames == 12);
    EXPECT(res.mp4_bytes > 512);
    EXPECT(res.geometry.output_width == 128);
    EXPECT(res.geometry.output_height == 128);
    EXPECT(res.geometry.alpha_rect.width == 64.0F);
    EXPECT(res.geometry.alpha_rect.height == 64.0F);

    // Roundtrip 1: Scan real MP4 with Lib-AlphaVideo's vapc box scanner & parser!
    const auto scan = ScanMp4VapcBox(*res.video_output);
    EXPECT(scan.error.empty());
    EXPECT(scan.json.has_value());
    if (scan.json) {
      const auto parsed = ParseVapVapcJson(*scan.json);
      EXPECT(parsed.Succeeded());
      EXPECT(parsed.descriptor->declared_output_size.has_value());
      EXPECT(parsed.descriptor->declared_output_size->width == 128.0F);
      EXPECT(parsed.descriptor->declared_output_size->height == 128.0F);
      EXPECT(parsed.descriptor->pixel_layout.has_value());
      EXPECT(parsed.descriptor->pixel_layout->alpha_rect.width == 64.0F);
      EXPECT(parsed.descriptor->fps.has_value() && *parsed.descriptor->fps == 30.0);
    }

    // Roundtrip 2: Demux real MP4 with Lib-Media's MediaDemuxer and verify H.264 track & packet count!
    auto stream_res = res.video_output->OpenRandomAccess(FileAccessMode::ReadOnly, FileOpenMode::OpenExisting);
    EXPECT(stream_res.Succeeded());
    if (stream_res.Succeeded()) {
      auto demux_res = media::MediaDemuxer::Open(std::move(stream_res).Value());
      EXPECT(demux_res.Succeeded());
      if (demux_res.Succeeded()) {
        auto demux = std::move(demux_res).Value();
        const auto& tracks = demux.Tracks();
        EXPECT(tracks.size() == 1);
        EXPECT(tracks[0].kind == media::TrackKind::Video);
        EXPECT(!tracks[0].descriptions.empty());
        EXPECT(tracks[0].descriptions[0].codec == media::CodecId::H264);

        int packet_count = 0;
        for (;;) {
          auto item = demux.Read();
          EXPECT(item.Succeeded());
          if (!item.Succeeded() || !item.Value().has_value()) {
            break;
          }
          if (std::holds_alternative<media::ContainerPacket>(*item.Value())) {
            ++packet_count;
          }
        }
        EXPECT(packet_count == 12);
      }
    }
  }

  // 2. Pack ByteDance AlphaPlayer package (effect.mp4 + config.json v2)!
  {
    const auto pkg_dir = tmp_root / "demo_alphaplayer";
    AlphaPackOptions opts{};
    opts.output_path = File(pkg_dir.string());
    opts.format = AlphaPackOutputFormat::AlphaPlayerPackage;
    opts.layout = AlphaPackLayout::AlphaLeftRgbRight;
    opts.fps = 24;
    opts.alphaplayer_align = 2;

    const AlphaPackResult res = PackBitmapsToAlphaVideo(frames, opts);
    if (!res.succeeded) {
      std::cerr << "[FAIL] AlphaPlayer pack failed: " << res.error << "\n";
      ++g_failures;
      return;
    }

    EXPECT(res.encoded_frames == 12);
    EXPECT(res.primary_output.has_value());
    auto cfg_str = res.primary_output->ReadString();
    EXPECT(cfg_str.Succeeded());
    if (cfg_str.Succeeded()) {
      const auto parsed = ParseAlphaPlayerConfigJson(cfg_str.Value(), AlphaOrientationPreference::Portrait);
      EXPECT(parsed.Succeeded());
      EXPECT(parsed.descriptor->relative_media_path == "effect.mp4");
      EXPECT(parsed.descriptor->align == 2);
      EXPECT(parsed.descriptor->declared_output_size->width == 128.0F);
      EXPECT(parsed.descriptor->declared_output_size->height == 128.0F);
    }
  }

  std::filesystem::remove_all(tmp_root, ec);
}

} // namespace

int main() {
  TestNaturalOrder();
  TestEndToEndVapHalfResAndAlphaPlayer();

  if (g_failures == 0) {
    std::cout << "All alphavideo_packer_e2e_tests passed.\n";
    return EXIT_SUCCESS;
  }
  std::cerr << g_failures << " assertion(s) failed in alphavideo_packer_e2e_tests.\n";
  return EXIT_FAILURE;
}
