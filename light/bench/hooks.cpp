// Stands between Sunshine and the encoder for two video units (linker option --wrap): keeps what the encoder gets, and
// lets it fail on purpose
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/mathematics.h>
}

#include "src/platform/windows/amf_split.h"

using encoder_t = platf::dxgi::amf_split_encoder_t;
using inputs_t = std::array<ID3D11Texture2D *, 2>;

std::atomic<int> fail_create = 0;  // so many creations fail
std::atomic<int> fail_encode = -1;  // number of the call that fails
std::atomic<int> lose_device = -1;  // number of the call before which the Direct3D 12 device gets lost
std::atomic<int> encode_calls = 0;
bool keep_parts = false;
bool kept_direct = false;
std::array<std::vector<std::uint8_t>, 2> kept_parts;
std::array<std::size_t, 2> kept_tops, kept_lines;
int split_for = 0;  // use the split that is made for this frame rate

static std::vector<std::uint8_t> read(ID3D11Texture2D *texture) {
  Microsoft::WRL::ComPtr<ID3D11Device> device;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
  texture->GetDevice(&device);
  device->GetImmediateContext(&ctx);
  D3D11_TEXTURE2D_DESC desc;
  texture->GetDesc(&desc);
  kept_direct = desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = desc.MiscFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  std::vector<std::uint8_t> data;
  D3D11_MAPPED_SUBRESOURCE map {};
  if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging))) {
    return data;
  }
  ctx->CopyResource(staging.Get(), texture);
  if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) {
    return data;
  }
  const std::size_t row = desc.Width * 2, rows = desc.Height * 3 / 2;
  data.resize(row * rows);
  for (std::size_t y = 0; y < rows; ++y) {
    std::memcpy(&data[y * row], (std::uint8_t *) map.pData + y * map.RowPitch, row);
  }
  ctx->Unmap(staging.Get(), 0);
  return data;
}

// Direct3D 12 has one device per card and program, so this is the one that the encoder uses. Other programs don't notice.
static void lose(ID3D11Texture2D *texture) {
  Microsoft::WRL::ComPtr<ID3D11Device> device;
  Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
  Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
  Microsoft::WRL::ComPtr<ID3D12Device5> same;
  texture->GetDevice(&device);
  if (FAILED(device.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) || FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&same)))) {
    printf("could not reach the Direct3D 12 device\n");
    return;
  }
  same->RemoveDevice();
  printf("Direct3D 12 device taken away, reason now 0x%08lx, Direct3D 11 still 0x%08lx\n", static_cast<unsigned long>(same->GetDeviceRemovedReason()), static_cast<unsigned long>(device->GetDeviceRemovedReason()));
}

extern "C" {
  std::unique_ptr<encoder_t> __real__ZN5platf4dxgi19amf_split_encoder_t6createEP12ID3D11DeviceRK14AVCodecContext(ID3D11Device *device, const AVCodecContext &ctx);
  bool __real__ZN5platf4dxgi19amf_split_encoder_t6encodeERKSt5arrayIP15ID3D11Texture2DLy2EERK7AVFrameRbRSt6vectorIhSaIhEE(encoder_t *self, const inputs_t &input, const AVFrame &frame, bool &idr, std::vector<std::uint8_t> &data);

  std::unique_ptr<encoder_t> __wrap__ZN5platf4dxgi19amf_split_encoder_t6createEP12ID3D11DeviceRK14AVCodecContext(ID3D11Device *device, const AVCodecContext &ctx) {
    if (fail_create > 0) {
      fail_create -= 1;
      return nullptr;
    }
    if (split_for && ctx.framerate.num != split_for * ctx.framerate.den) {
      auto other = ctx;  // the pictures keep their size
      other.bit_rate = av_rescale(ctx.bit_rate, std::int64_t(split_for) * ctx.framerate.den, ctx.framerate.num);
      other.rc_max_rate = av_rescale(ctx.rc_max_rate, std::int64_t(split_for) * ctx.framerate.den, ctx.framerate.num);
      other.framerate = {split_for, 1};
      return __real__ZN5platf4dxgi19amf_split_encoder_t6createEP12ID3D11DeviceRK14AVCodecContext(device, other);
    }
    return __real__ZN5platf4dxgi19amf_split_encoder_t6createEP12ID3D11DeviceRK14AVCodecContext(device, ctx);
  }

  bool __wrap__ZN5platf4dxgi19amf_split_encoder_t6encodeERKSt5arrayIP15ID3D11Texture2DLy2EERK7AVFrameRbRSt6vectorIhSaIhEE(encoder_t *self, const inputs_t &input, const AVFrame &frame, bool &idr, std::vector<std::uint8_t> &data) {
    if (keep_parts) {
      kept_parts = {read(input[0]), read(input[1])};
      for (int part = 0; part < 2; ++part) {
        kept_tops[part] = self->layout().top(part);
        kept_lines[part] = self->layout().lines(part);
      }
    }
    const int call = encode_calls++;
    if (call == fail_encode) {
      return false;
    }
    if (call == lose_device) {
      lose(input[0]);
    }
    return __real__ZN5platf4dxgi19amf_split_encoder_t6encodeERKSt5arrayIP15ID3D11Texture2DLy2EERK7AVFrameRbRSt6vectorIhSaIhEE(self, input, frame, idr, data);
  }
}
