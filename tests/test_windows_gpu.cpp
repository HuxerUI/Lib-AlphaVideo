#include <huxerui/alphavideo.h>
#include <huxerui/windows/external_texture.h>

#include "compositor/compositor.h"
#include "compositor/cpu_compositor.h"

#include <d3d11.h>
#include <dxgi.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <vector>

using namespace huxerui;
using namespace huxerui::alphavideo;
using namespace huxerui::alphavideo::detail;
using Microsoft::WRL::ComPtr;

namespace {

int g_failures = 0;

void Check(bool condition, const char* expr, int line) {
  if (!condition) {
    std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
    ++g_failures;
  }
}

#define EXPECT(cond) Check((cond), #cond, __LINE__)

struct D3DTestDevice {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;

  bool Init() {
    constexpr std::array<D3D_FEATURE_LEVEL, 3> levels = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
    };
    D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels.data(),
        static_cast<UINT>(levels.size()),
        D3D11_SDK_VERSION,
        &device,
        &got,
        &context);
    if (FAILED(hr)) {
      hr = D3D11CreateDevice(
          nullptr,
          D3D_DRIVER_TYPE_WARP,
          nullptr,
          D3D11_CREATE_DEVICE_BGRA_SUPPORT,
          levels.data(),
          static_cast<UINT>(levels.size()),
          D3D11_SDK_VERSION,
          &device,
          &got,
          &context);
    }
    return SUCCEEDED(hr) && device && context;
  }

  ComPtr<ID3D11Texture2D> UploadBgra(int w, int h, const std::vector<std::uint8_t>& bgra) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(w);
    desc.Height = static_cast<UINT>(h);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = bgra.data();
    init.SysMemPitch = static_cast<UINT>(w * 4);

    ComPtr<ID3D11Texture2D> tex;
    HRESULT hr = device->CreateTexture2D(&desc, &init, &tex);
    EXPECT(SUCCEEDED(hr) && tex != nullptr);
    return tex;
  }

  std::vector<std::uint8_t> ReadbackD3D11Texture(const windows::D3D11Texture& out_tex, int& out_w, int& out_h) {
    auto frame = out_tex.AcquireFrame();
    EXPECT(frame != nullptr);
    if (!frame) return {};

    out_w = frame->PixelWidth();
    out_h = frame->PixelHeight();

    D3D11_TEXTURE2D_DESC def_desc{};
    def_desc.Width = static_cast<UINT>(out_w);
    def_desc.Height = static_cast<UINT>(out_h);
    def_desc.MipLevels = 1;
    def_desc.ArraySize = 1;
    def_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    def_desc.SampleDesc.Count = 1;
    def_desc.Usage = D3D11_USAGE_DEFAULT;
    def_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    ComPtr<ID3D11Texture2D> copy_dst;
    EXPECT(SUCCEEDED(device->CreateTexture2D(&def_desc, nullptr, &copy_dst)));
    EXPECT(frame->TryCopyTo(*context.Get(), *copy_dst.Get()));

    D3D11_TEXTURE2D_DESC stg_desc = def_desc;
    stg_desc.Usage = D3D11_USAGE_STAGING;
    stg_desc.BindFlags = 0;
    stg_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ComPtr<ID3D11Texture2D> staging;
    EXPECT(SUCCEEDED(device->CreateTexture2D(&stg_desc, nullptr, &staging)));
    context->CopyResource(staging.Get(), copy_dst.Get());
    context->Flush();

    D3D11_MAPPED_SUBRESOURCE mapped{};
    EXPECT(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)));

    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h) * 4U);
    const auto* base = static_cast<const std::uint8_t*>(mapped.pData);
    for (int y = 0; y < out_h; ++y) {
      const std::uint8_t* row = base + static_cast<std::size_t>(y) * mapped.RowPitch;
      for (int x = 0; x < out_w; ++x) {
        const std::size_t dst_idx = (static_cast<std::size_t>(y) * out_w + static_cast<std::size_t>(x)) * 4U;
        // Convert BGRA -> RGBA for comparison against CompositeCpuPixels.
        rgba[dst_idx + 0] = row[x * 4 + 2];
        rgba[dst_idx + 1] = row[x * 4 + 1];
        rgba[dst_idx + 2] = row[x * 4 + 0];
        rgba[dst_idx + 3] = row[x * 4 + 3];
      }
    }
    context->Unmap(staging.Get(), 0);
    return rgba;
  }
};

void VerifyGpuMatchesCpu(
    D3DTestDevice& d3d,
    AlphaCompositor& compositor,
    int src_w,
    int src_h,
    const std::vector<std::uint8_t>& src_bgra,
    const AlphaVideoSource& spec,
    int max_channel_diff = 2) {
  auto src_d3d_tex = d3d.UploadBgra(src_w, src_h, src_bgra);
  auto src_ext = std::make_shared<windows::D3D11Texture>(Size{static_cast<float>(src_w), static_cast<float>(src_h)});
  src_ext->Publish(windows::D3D11Texture::Frame{
      .texture = src_d3d_tex.Get(),
      .alpha = windows::D3D11Texture::Alpha::Opaque,
  });

  const CompositeResult res = compositor.Composite(*src_ext, spec, std::nullopt);
  EXPECT(res.status == CompositeStatus::Published);
  EXPECT(res.output != nullptr);
  EXPECT(res.resolved.has_value());
  if (res.status != CompositeStatus::Published || !res.output || !res.resolved) {
    std::cerr << "Composite failed: " << res.error << "\n";
    return;
  }

  const auto* out_d3d = dynamic_cast<const windows::D3D11Texture*>(res.output.get());
  EXPECT(out_d3d != nullptr);
  if (!out_d3d) return;

  int out_w = 0;
  int out_h = 0;
  const auto gpu_rgba = d3d.ReadbackD3D11Texture(*out_d3d, out_w, out_h);
  EXPECT(out_w == res.resolved->output_width);
  EXPECT(out_h == res.resolved->output_height);

  // Compare against CPU reference compositor!
  std::vector<std::uint8_t> cpu_rgba(static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h) * 4U);
  CompositeCpuPixels(
      std::as_bytes(std::span(src_bgra)),
      static_cast<std::size_t>(src_w) * 4U,
      CpuPixelOrder::Bgra8888,
      std::as_writable_bytes(std::span(cpu_rgba)),
      static_cast<std::size_t>(out_w) * 4U,
      CpuPixelOrder::Rgba8888,
      /*dst_premultiplied=*/true,
      *res.resolved);

  int worst_diff = 0;
  for (std::size_t i = 0; i < cpu_rgba.size(); ++i) {
    const int d = std::abs(static_cast<int>(gpu_rgba[i]) - static_cast<int>(cpu_rgba[i]));
    worst_diff = std::max(worst_diff, d);
  }
  if (worst_diff > max_channel_diff) {
    std::cerr << "[FAIL] GPU vs CPU mismatch: worst_diff=" << worst_diff << " > " << max_channel_diff << "\n";
    ++g_failures;
  }
}

void RunAllGpuTests() {
  D3DTestDevice d3d;
  EXPECT(d3d.Init());
  if (!d3d.device) {
    return;
  }

  auto compositor = CreatePlatformCompositor();
  EXPECT(compositor != nullptr);

  // Test 1: AlphaLeftRgbRight (64x32 -> 32x32) with gradient, seam boundary, 50% alpha & cutoff noise.
  {
    constexpr int W = 64;
    constexpr int H = 32;
    std::vector<std::uint8_t> bgra(W * H * 4, 0);
    auto set_bgra = [&](int x, int y, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
      const std::size_t idx = (static_cast<std::size_t>(y) * W + static_cast<std::size_t>(x)) * 4U;
      bgra[idx + 0] = b;
      bgra[idx + 1] = g;
      bgra[idx + 2] = r;
      bgra[idx + 3] = 255;
    };

    for (int y = 0; y < H; ++y) {
      for (int x = 0; x < 32; ++x) {
        std::uint8_t a = static_cast<std::uint8_t>((x * 255) / 31);
        if (x < 4) a = 5;       // cutoff region
        if (x == 31) a = 0;     // seam edge: strictly transparent!
        set_bgra(x, y, a, a, a);
        set_bgra(x + 32, y, static_cast<std::uint8_t>(255 - y * 7), static_cast<std::uint8_t>(x * 8), 220);
      }
    }

    AlphaVideoSource spec;
    spec.packing = AlphaPacking::AlphaLeftRgbRight;
    spec.color_mode = AlphaColorMode::Straight;
    spec.alpha_cutoff = 0.03F;
    VerifyGpuMatchesCpu(d3d, *compositor, W, H, bgra, spec, 2);
  }

  // Test 2: Half-resolution VAP Custom layout (48x32 packed: 32x32 RGB left, 16x16 Alpha top-right).
  {
    constexpr int W = 48;
    constexpr int H = 32;
    std::vector<std::uint8_t> bgra(W * H * 4, 0);
    auto set_bgra = [&](int x, int y, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
      const std::size_t idx = (static_cast<std::size_t>(y) * W + static_cast<std::size_t>(x)) * 4U;
      bgra[idx + 0] = b;
      bgra[idx + 1] = g;
      bgra[idx + 2] = r;
      bgra[idx + 3] = 255;
    };
    for (int y = 0; y < 32; ++y) {
      for (int x = 0; x < 32; ++x) {
        set_bgra(x, y, 240, 120, 60);
      }
    }
    for (int y = 0; y < 16; ++y) {
      for (int x = 0; x < 16; ++x) {
        const std::uint8_t a = static_cast<std::uint8_t>((x + y) * 8);
        set_bgra(32 + x, y, a, a, a);
      }
    }

    AlphaVideoSource spec;
    spec.packing = AlphaPacking::Custom;
    spec.custom_layout = AlphaRegionLayout{
        .rgb_rect = Rect{0.0F, 0.0F, 32.0F / 48.0F, 1.0F},
        .alpha_rect = Rect{32.0F / 48.0F, 0.0F, 16.0F / 48.0F, 16.0F / 32.0F},
        .normalized = true,
    };
    VerifyGpuMatchesCpu(d3d, *compositor, W, H, bgra, spec, 2);
  }

  // Test 3: Vertical split (RgbTopAlphaBottom) + Premultiplied color mode + Resize (32x64 -> 32x32).
  {
    constexpr int W = 32;
    constexpr int H = 64;
    std::vector<std::uint8_t> bgra(W * H * 4, 0);
    auto set_bgra = [&](int x, int y, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
      const std::size_t idx = (static_cast<std::size_t>(y) * W + static_cast<std::size_t>(x)) * 4U;
      bgra[idx + 0] = b;
      bgra[idx + 1] = g;
      bgra[idx + 2] = r;
      bgra[idx + 3] = 255;
    };
    for (int y = 0; y < 32; ++y) {
      for (int x = 0; x < 32; ++x) {
        set_bgra(x, y, 160, 80, 40);
        set_bgra(x, y + 32, 128, 128, 128);
      }
    }

    AlphaVideoSource spec;
    spec.packing = AlphaPacking::RgbTopAlphaBottom;
    spec.color_mode = AlphaColorMode::Premultiplied;
    VerifyGpuMatchesCpu(d3d, *compositor, W, H, bgra, spec, 2);
  }

  compositor->Reset();
}

} // namespace

int main() {
  RunAllGpuTests();
  if (g_failures == 0) {
    std::cout << "All alphavideo_windows_gpu_tests passed.\n";
    return EXIT_SUCCESS;
  }
  std::cerr << g_failures << " assertion(s) failed in alphavideo_windows_gpu_tests.\n";
  return EXIT_FAILURE;
}
