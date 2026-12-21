#include "compositor/compositor.h"

#include <huxerui/windows/external_texture.h>

#if !defined(HUXERUI_WINDOWS_7_COMPAT)
#include <d3d11.h>
#include <dxgi.h>
#include <windows.h>
#include <wrl/client.h>

#include "alpha_shaders_dxbc.h"
#endif

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

namespace huxerui::alphavideo::detail {

namespace {

#if defined(HUXERUI_WINDOWS_7_COMPAT)

class Win7UnsupportedCompositor final : public AlphaCompositor {
public:
  CompositeResult Composite(
      const ExternalTexture&,
      const AlphaVideoSource&,
      const std::optional<ParsedAlphaDescriptor>&) override {
    return CompositeResult{
        .status = CompositeStatus::Failed,
        .error = "Windows D3D11 alpha video compositing is unavailable in HUXERUI_WINDOWS_7_COMPAT builds",
    };
  }

  void Reset() noexcept override {}
};

#else

using Microsoft::WRL::ComPtr;

struct alignas(16) AlphaParamsCBuffer {
  float rgb_uv[4];
  float rgb_clamp[4];
  float alpha_uv[4];
  float alpha_clamp[4];
  float options[4];
};
static_assert(sizeof(AlphaParamsCBuffer) == 80, "AlphaParamsCBuffer must match HLSL cbuffer layout");

std::string FormatHr(const char* prefix, HRESULT hr) {
  std::ostringstream oss;
  oss << prefix << " (HRESULT=0x" << std::hex << static_cast<std::uint32_t>(hr) << ")";
  return oss.str();
}

class D3D11AlphaCompositor final : public AlphaCompositor {
public:
  D3D11AlphaCompositor() = default;
  ~D3D11AlphaCompositor() override {
    Reset();
    ReleaseDevice();
  }

  CompositeResult Composite(
      const ExternalTexture& source,
      const AlphaVideoSource& spec,
      const std::optional<ParsedAlphaDescriptor>& parsed_metadata) override {
    const auto* d3d_source = dynamic_cast<const windows::D3D11Texture*>(&source);
    if (!d3d_source) {
      return CompositeResult{
          .status = CompositeStatus::Failed,
          .error = "Windows AlphaCompositor expects a huxerui::windows::D3D11Texture source",
      };
    }

    const std::shared_ptr<const windows::D3D11Frame> frame = d3d_source->AcquireFrame();
    if (!frame) {
      return CompositeResult{.status = CompositeStatus::NoFrame};
    }

    const int src_w = frame->PixelWidth();
    const int src_h = frame->PixelHeight();
    const auto resolved = ResolveCompositeParams(src_w, src_h, spec, parsed_metadata);
    if (!resolved.Succeeded()) {
      return CompositeResult{
          .status = CompositeStatus::Failed,
          .error = resolved.error,
      };
    }
    const ResolvedCompositeParams& params = *resolved.params;

    // Attempt once; if the device was lost/removed, rebuild the device & pipeline and retry once.
    for (int attempt = 0; attempt < 2; ++attempt) {
      std::string err;
      if (!EnsureDevice(err)) {
        return CompositeResult{.status = CompositeStatus::Failed, .error = std::move(err)};
      }
      if (!EnsureSourceTexture(src_w, src_h, err) ||
          !EnsureOutputTarget(params.output_width, params.output_height, err)) {
        if (attempt == 0 && IsDeviceLost()) {
          ReleaseDevice();
          continue;
        }
        return CompositeResult{.status = CompositeStatus::Failed, .error = std::move(err)};
      }

      bool copied = false;
      try {
        copied = frame->TryCopyTo(*context_.Get(), *src_copy_tex_.Get());
      } catch (const std::exception& ex) {
        if (attempt == 0 && IsDeviceLost()) {
          ReleaseDevice();
          continue;
        }
        return CompositeResult{
            .status = CompositeStatus::Failed,
            .error = std::string("D3D11Frame::TryCopyTo failed: ") + ex.what(),
        };
      }

      if (!copied) {
        return CompositeResult{.status = CompositeStatus::BusyRetry};
      }

      if (!RenderComposite(params, err)) {
        if (attempt == 0 && IsDeviceLost()) {
          ReleaseDevice();
          continue;
        }
        return CompositeResult{.status = CompositeStatus::Failed, .error = std::move(err)};
      }

      // Wait until the GPU has completed both TryCopyTo and our composite draw before releasing `frame`
      // (required by D3D11Frame::TryCopyTo lifetime contract) and before publishing `dst_tex_`.
      if (!WaitForGpuCompletion(err)) {
        if (attempt == 0 && IsDeviceLost()) {
          ReleaseDevice();
          continue;
        }
        return CompositeResult{.status = CompositeStatus::Failed, .error = std::move(err)};
      }

      try {
        output_texture_->Publish(windows::D3D11Texture::Frame{
            .texture = dst_tex_.Get(),
            .alpha = windows::D3D11Texture::Alpha::Premultiplied,
        });
      } catch (const std::exception& ex) {
        if (attempt == 0 && IsDeviceLost()) {
          ReleaseDevice();
          continue;
        }
        return CompositeResult{
            .status = CompositeStatus::Failed,
            .error = std::string("D3D11Texture::Publish failed: ") + ex.what(),
        };
      }

      return CompositeResult{
          .status = CompositeStatus::Published,
          .output = output_texture_,
          .resolved = params,
      };
    }

    return CompositeResult{
        .status = CompositeStatus::Failed,
        .error = "D3D11 alpha compositing failed after device-lost recovery retry",
    };
  }

  void Reset() noexcept override {
    if (output_texture_) {
      output_texture_->Finish();
      output_texture_.reset();
    }
    src_srv_.Reset();
    src_copy_tex_.Reset();
    src_w_ = 0;
    src_h_ = 0;

    dst_rtv_.Reset();
    dst_tex_.Reset();
    dst_w_ = 0;
    dst_h_ = 0;
  }

private:
  bool IsDeviceLost() const noexcept {
    if (!device_) {
      return false;
    }
    return device_->GetDeviceRemovedReason() != S_OK;
  }

  void ReleaseDevice() noexcept {
    Reset();
    event_query_.Reset();
    blend_state_.Reset();
    rasterizer_state_.Reset();
    depth_stencil_state_.Reset();
    sampler_.Reset();
    cbuffer_.Reset();
    pixel_shader_.Reset();
    vertex_shader_.Reset();
    context_.Reset();
    device_.Reset();
  }

  bool EnsureDevice(std::string& error) {
    if (device_ && context_ && vertex_shader_ && pixel_shader_ && cbuffer_ && sampler_ &&
        blend_state_ && rasterizer_state_ && depth_stencil_state_ && event_query_) {
      if (!IsDeviceLost()) {
        return true;
      }
      ReleaseDevice();
    }

    constexpr UINT create_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    constexpr std::array<D3D_FEATURE_LEVEL, 3> feature_levels = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
    };

    D3D_FEATURE_LEVEL obtained = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        create_flags,
        feature_levels.data(),
        static_cast<UINT>(feature_levels.size()),
        D3D11_SDK_VERSION,
        &device_,
        &obtained,
        &context_);
    if (FAILED(hr)) {
      hr = D3D11CreateDevice(
          nullptr,
          D3D_DRIVER_TYPE_WARP,
          nullptr,
          create_flags,
          feature_levels.data(),
          static_cast<UINT>(feature_levels.size()),
          D3D11_SDK_VERSION,
          &device_,
          &obtained,
          &context_);
    }
    if (FAILED(hr) || !device_ || !context_) {
      error = FormatHr("D3D11CreateDevice failed", hr);
      return false;
    }

    hr = device_->CreateVertexShader(
        dxbc::kAlphaVsBytecode, sizeof(dxbc::kAlphaVsBytecode), nullptr, &vertex_shader_);
    if (FAILED(hr)) {
      error = FormatHr("CreateVertexShader failed", hr);
      ReleaseDevice();
      return false;
    }

    hr = device_->CreatePixelShader(
        dxbc::kAlphaPsBytecode, sizeof(dxbc::kAlphaPsBytecode), nullptr, &pixel_shader_);
    if (FAILED(hr)) {
      error = FormatHr("CreatePixelShader failed", hr);
      ReleaseDevice();
      return false;
    }

    D3D11_BUFFER_DESC cb_desc{};
    cb_desc.ByteWidth = sizeof(AlphaParamsCBuffer);
    cb_desc.Usage = D3D11_USAGE_DYNAMIC;
    cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = device_->CreateBuffer(&cb_desc, nullptr, &cbuffer_);
    if (FAILED(hr)) {
      error = FormatHr("CreateBuffer(AlphaParams) failed", hr);
      ReleaseDevice();
      return false;
    }

    D3D11_SAMPLER_DESC samp_desc{};
    samp_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samp_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    samp_desc.MinLOD = 0.0F;
    samp_desc.MaxLOD = D3D11_FLOAT32_MAX;
    hr = device_->CreateSamplerState(&samp_desc, &sampler_);
    if (FAILED(hr)) {
      error = FormatHr("CreateSamplerState failed", hr);
      ReleaseDevice();
      return false;
    }

    D3D11_BLEND_DESC blend_desc{};
    blend_desc.RenderTarget[0].BlendEnable = FALSE;
    blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    hr = device_->CreateBlendState(&blend_desc, &blend_state_);
    if (FAILED(hr)) {
      error = FormatHr("CreateBlendState failed", hr);
      ReleaseDevice();
      return false;
    }

    D3D11_RASTERIZER_DESC rast_desc{};
    rast_desc.FillMode = D3D11_FILL_SOLID;
    rast_desc.CullMode = D3D11_CULL_NONE;
    rast_desc.DepthClipEnable = FALSE;
    hr = device_->CreateRasterizerState(&rast_desc, &rasterizer_state_);
    if (FAILED(hr)) {
      error = FormatHr("CreateRasterizerState failed", hr);
      ReleaseDevice();
      return false;
    }

    D3D11_DEPTH_STENCIL_DESC ds_desc{};
    ds_desc.DepthEnable = FALSE;
    ds_desc.StencilEnable = FALSE;
    hr = device_->CreateDepthStencilState(&ds_desc, &depth_stencil_state_);
    if (FAILED(hr)) {
      error = FormatHr("CreateDepthStencilState failed", hr);
      ReleaseDevice();
      return false;
    }

    D3D11_QUERY_DESC query_desc{};
    query_desc.Query = D3D11_QUERY_EVENT;
    hr = device_->CreateQuery(&query_desc, &event_query_);
    if (FAILED(hr)) {
      error = FormatHr("CreateQuery(EVENT) failed", hr);
      ReleaseDevice();
      return false;
    }

    return true;
  }

  bool EnsureSourceTexture(int width, int height, std::string& error) {
    if (src_copy_tex_ && src_srv_ && src_w_ == width && src_h_ == height) {
      return true;
    }
    src_srv_.Reset();
    src_copy_tex_.Reset();
    src_w_ = 0;
    src_h_ = 0;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = 0;
    desc.MiscFlags = 0;

    HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &src_copy_tex_);
    if (FAILED(hr)) {
      error = FormatHr("CreateTexture2D(source copy) failed", hr);
      return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
    srv_desc.Format = desc.Format;
    srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv_desc.Texture2D.MostDetailedMip = 0;
    srv_desc.Texture2D.MipLevels = 1;
    hr = device_->CreateShaderResourceView(src_copy_tex_.Get(), &srv_desc, &src_srv_);
    if (FAILED(hr)) {
      error = FormatHr("CreateShaderResourceView(source copy) failed", hr);
      src_copy_tex_.Reset();
      return false;
    }

    src_w_ = width;
    src_h_ = height;
    return true;
  }

  bool EnsureOutputTarget(int width, int height, std::string& error) {
    if (dst_tex_ && dst_rtv_ && output_texture_ && dst_w_ == width && dst_h_ == height) {
      return true;
    }

    if (output_texture_) {
      output_texture_->Finish();
      output_texture_.reset();
    }
    dst_rtv_.Reset();
    dst_tex_.Reset();
    dst_w_ = 0;
    dst_h_ = 0;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = 0;
    desc.MiscFlags = 0;

    HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &dst_tex_);
    if (FAILED(hr)) {
      error = FormatHr("CreateTexture2D(composite output) failed", hr);
      return false;
    }

    hr = device_->CreateRenderTargetView(dst_tex_.Get(), nullptr, &dst_rtv_);
    if (FAILED(hr)) {
      error = FormatHr("CreateRenderTargetView(composite output) failed", hr);
      dst_tex_.Reset();
      return false;
    }

    output_texture_ = std::make_shared<windows::D3D11Texture>(
        Size{static_cast<float>(width), static_cast<float>(height)});
    dst_w_ = width;
    dst_h_ = height;
    return true;
  }

  bool RenderComposite(const ResolvedCompositeParams& params, std::string& error) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hr = context_->Map(cbuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(hr)) {
      error = FormatHr("ID3D11DeviceContext::Map(AlphaParams) failed", hr);
      return false;
    }

    AlphaParamsCBuffer cb{};
    cb.rgb_uv[0] = params.rgb_uv.x;
    cb.rgb_uv[1] = params.rgb_uv.y;
    cb.rgb_uv[2] = params.rgb_uv.width;
    cb.rgb_uv[3] = params.rgb_uv.height;
    cb.rgb_clamp[0] = params.rgb_uv_min.x;
    cb.rgb_clamp[1] = params.rgb_uv_min.y;
    cb.rgb_clamp[2] = params.rgb_uv_max.x;
    cb.rgb_clamp[3] = params.rgb_uv_max.y;
    cb.alpha_uv[0] = params.alpha_uv.x;
    cb.alpha_uv[1] = params.alpha_uv.y;
    cb.alpha_uv[2] = params.alpha_uv.width;
    cb.alpha_uv[3] = params.alpha_uv.height;
    cb.alpha_clamp[0] = params.alpha_uv_min.x;
    cb.alpha_clamp[1] = params.alpha_uv_min.y;
    cb.alpha_clamp[2] = params.alpha_uv_max.x;
    cb.alpha_clamp[3] = params.alpha_uv_max.y;
    cb.options[0] = params.color_mode == AlphaColorMode::Premultiplied ? 1.0F : 0.0F;
    cb.options[1] = params.alpha_cutoff;
    cb.options[2] = 0.0F;
    cb.options[3] = 0.0F;
    *static_cast<AlphaParamsCBuffer*>(mapped.pData) = cb;
    context_->Unmap(cbuffer_.Get(), 0);

    D3D11_VIEWPORT viewport{};
    viewport.TopLeftX = 0.0F;
    viewport.TopLeftY = 0.0F;
    viewport.Width = static_cast<float>(params.output_width);
    viewport.Height = static_cast<float>(params.output_height);
    viewport.MinDepth = 0.0F;
    viewport.MaxDepth = 1.0F;

    ID3D11RenderTargetView* rtv = dst_rtv_.Get();
    ID3D11ShaderResourceView* srv = src_srv_.Get();
    ID3D11SamplerState* samp = sampler_.Get();
    ID3D11Buffer* cbuf = cbuffer_.Get();
    const float blend_factor[4] = {0.0F, 0.0F, 0.0F, 0.0F};

    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vertex_shader_.Get(), nullptr, 0);
    context_->PSSetShader(pixel_shader_.Get(), nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, &cbuf);
    context_->PSSetShaderResources(0, 1, &srv);
    context_->PSSetSamplers(0, 1, &samp);
    context_->RSSetState(rasterizer_state_.Get());
    context_->RSSetViewports(1, &viewport);
    context_->OMSetBlendState(blend_state_.Get(), blend_factor, 0xFFFFFFFFU);
    context_->OMSetDepthStencilState(depth_stencil_state_.Get(), 0);
    context_->OMSetRenderTargets(1, &rtv, nullptr);

    context_->Draw(3, 0);

    // Unbind resources cleanly so subsequent copy/publish calls never hit resource hazard warnings.
    ID3D11ShaderResourceView* null_srv = nullptr;
    ID3D11RenderTargetView* null_rtv = nullptr;
    context_->PSSetShaderResources(0, 1, &null_srv);
    context_->OMSetRenderTargets(1, &null_rtv, nullptr);
    return true;
  }

  bool WaitForGpuCompletion(std::string& error) {
    context_->End(event_query_.Get());
    context_->Flush();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    for (;;) {
      const HRESULT hr = context_->GetData(event_query_.Get(), nullptr, 0, 0);
      if (hr == S_OK) {
        return true;
      }
      if (hr != S_FALSE) {
        error = FormatHr("D3D11 event query wait failed", hr);
        return false;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        error = "Timed out waiting for D3D11 alpha composite completion";
        return false;
      }
      std::this_thread::yield();
    }
  }

  ComPtr<ID3D11Device> device_;
  ComPtr<ID3D11DeviceContext> context_;
  ComPtr<ID3D11VertexShader> vertex_shader_;
  ComPtr<ID3D11PixelShader> pixel_shader_;
  ComPtr<ID3D11Buffer> cbuffer_;
  ComPtr<ID3D11SamplerState> sampler_;
  ComPtr<ID3D11BlendState> blend_state_;
  ComPtr<ID3D11RasterizerState> rasterizer_state_;
  ComPtr<ID3D11DepthStencilState> depth_stencil_state_;
  ComPtr<ID3D11Query> event_query_;

  ComPtr<ID3D11Texture2D> src_copy_tex_;
  ComPtr<ID3D11ShaderResourceView> src_srv_;
  int src_w_ = 0;
  int src_h_ = 0;

  ComPtr<ID3D11Texture2D> dst_tex_;
  ComPtr<ID3D11RenderTargetView> dst_rtv_;
  int dst_w_ = 0;
  int dst_h_ = 0;

  std::shared_ptr<windows::D3D11Texture> output_texture_;
};

#endif

} // namespace

std::unique_ptr<AlphaCompositor> CreatePlatformCompositor() {
#if defined(HUXERUI_WINDOWS_7_COMPAT)
  return std::make_unique<Win7UnsupportedCompositor>();
#else
  return std::make_unique<D3D11AlphaCompositor>();
#endif
}

} // namespace huxerui::alphavideo::detail
