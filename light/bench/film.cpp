// Stands in for Windows' desktop duplication (linker option --wrap): moving pictures (pics.bin) at any rate, so that
// tests don't depend on the refresh rate of the screen. Everything behind it is Sunshine's own code.
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "src/platform/windows/display.h"

#include <wrl/client.h>

using namespace platf::dxgi;
using Microsoft::WRL::ComPtr;

std::atomic<int> film_rate = 0;  // pictures per second, 0 = the real desktop
std::atomic<int> film_picture = 0;  // which picture of pics.bin
std::atomic<int> film_dx = 48, film_dy = 6;  // movement per picture
std::atomic<long long> film_given = 0, film_missed = 0;  // pictures that were taken, and those that came in between
std::atomic<int> film_only = 0;  // more than 0: only so many pictures, then none

namespace {
  constexpr int W = 3840, H = 2160, count = 16;

  std::uint16_t to_half(float value) {
    if (value <= 6.1e-5f) {
      return 0;
    }
    std::uint32_t bits;
    memcpy(&bits, &value, 4);
    const int exponent = int(bits >> 23) - 127 + 15;
    return std::uint16_t(exponent << 10 | (bits >> 13 & 1023));
  }

  // The brightness values are PQ code values of 10 bits, the desktop has linear light in units of 80 nits
  const std::vector<std::uint16_t> &base() {
    static std::vector<std::uint16_t> pixels;
    static int loaded = -1;
    if (loaded == film_picture) {
      return pixels;
    }
    std::vector<std::uint16_t> p(std::size_t(W) * H * 3 / 2);
    FILE *f = fopen("pics.bin", "rb");
    if (!f || _fseeki64(f, (long long) p.size() * 2 * film_picture, SEEK_SET) || fread(p.data(), 2, p.size(), f) != p.size()) {
      printf("film: pics.bin is missing\n");
      exit(1);
    }
    fclose(f);
    std::vector<float> light(1024);
    for (int v = 0; v < 1024; ++v) {
      const double e = std::pow(v / 1023.0, 1 / 78.84375);
      light[v] = float(10000 * std::pow(std::max(e - 0.8359375, 0.0) / (18.8515625 - 18.6875 * e), 1 / 0.1593017578125) / 80);
    }
    pixels.resize(std::size_t(W) * H * 4);
    for (int y = 0; y < H; ++y) {
      const auto line = &p[std::size_t(y) * W];
      auto o = &pixels[std::size_t(y) * W * 4];
      for (int x = 0; x < W; ++x, o += 4) {
        // The file has no colours, so they are made of the brightness of another place
        const float l = light[line[x] >> 6], a = (line[(x + 1300) % W] >> 6) / 1023.f;
        o[0] = to_half(l * (0.6f + 0.8f * a));
        o[1] = to_half(l);
        o[2] = to_half(l * (1.4f - 0.8f * a));
        o[3] = 0x3C00;
      }
    }
    loaded = film_picture;
    return pixels;
  }

  class film_t: public IDXGIOutputDuplication {
  public:
    film_t(ID3D11Device *device, const DXGI_OUTDUPL_DESC &like):
        desc {like},
        rate {film_rate} {
      desc.ModeDesc.RefreshRate = {(UINT) rate, 1};
      ComPtr<ID3D11DeviceContext> ctx;
      device->GetImmediateContext(&ctx);
      D3D11_TEXTURE2D_DESC d {W, H, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
      D3D11_SUBRESOURCE_DATA data {base().data(), W * 8, 0};
      ComPtr<ID3D11Texture2D> whole;
      device->CreateTexture2D(&d, &data, &whole);
      for (int k = 0; k < count; ++k) {
        device->CreateTexture2D(&d, nullptr, &pictures[k]);
        if (!pictures[k]) {
          printf("film: no memory on the card\n");
          exit(1);
        }
        const UINT dx = film_dx * k % W, dy = film_dy * k % H;
        for (int part = 0; part < 4; ++part) {
          const bool right = part & 1, below = part & 2;
          const D3D11_BOX box {right ? 0 : dx, below ? 0 : dy, 0, right ? dx : W, below ? dy : H, 1};
          if (box.left < box.right && box.top < box.bottom) {
            ctx->CopySubresourceRegion(pictures[k].Get(), 0, right ? W - dx : 0, below ? H - dy : 0, 0, whole.Get(), 0, &box);
          }
        }
      }
      ctx->Flush();
      QueryPerformanceFrequency(&frequency);
      QueryPerformanceCounter(&start);
      timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }

    ~film_t() {
      CloseHandle(timer);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **object) override {
      if (id == __uuidof(IUnknown) || id == __uuidof(IDXGIObject) || id == __uuidof(IDXGIOutputDuplication)) {
        *object = this;
        AddRef();
        return S_OK;
      }
      *object = nullptr;
      return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
      return InterlockedIncrement(&references);
    }

    ULONG STDMETHODCALLTYPE Release() override {
      const auto left = InterlockedDecrement(&references);
      if (!left) {
        delete this;
      }
      return left;
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void *) override {
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown *) override {
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT *, void *) override {
      return DXGI_ERROR_NOT_FOUND;
    }

    HRESULT STDMETHODCALLTYPE GetParent(REFIID, void **) override {
      return E_NOINTERFACE;
    }

    void STDMETHODCALLTYPE GetDesc(DXGI_OUTDUPL_DESC *to) override {
      *to = desc;
    }

    HRESULT STDMETHODCALLTYPE AcquireNextFrame(UINT timeout, DXGI_OUTDUPL_FRAME_INFO *info, IDXGIResource **resource) override {
      const auto due = [&](long long n) {
        return start.QuadPart + n * frequency.QuadPart / rate;
      };
      LARGE_INTEGER now;
      QueryPerformanceCounter(&now);
      const long long limit = now.QuadPart + timeout * frequency.QuadPart / 1000;
      const bool over = film_only > 0 && last >= film_only;
      const auto until = over ? limit : std::min(due(last + 1), limit);
      while (now.QuadPart < until) {
        const long long left = (until - now.QuadPart) * 10'000'000 / frequency.QuadPart;  // 100 ns
        if (left > 6000) {
          LARGE_INTEGER wait;
          wait.QuadPart = -(left - 5000);
          SetWaitableTimer(timer, &wait, 0, nullptr, nullptr, FALSE);
          WaitForSingleObject(timer, INFINITE);
        } else {
          YieldProcessor();
        }
        QueryPerformanceCounter(&now);
      }
      if (over || now.QuadPart < due(last + 1)) {
        return DXGI_ERROR_WAIT_TIMEOUT;
      }
      const long long number = std::max(last + 1, (now.QuadPart - start.QuadPart) * rate / frequency.QuadPart);
      *info = {};
      info->LastPresentTime.QuadPart = due(number);
      info->AccumulatedFrames = UINT(number - last);
      film_given += 1;
      film_missed += number - last - 1;
      last = number;
      const int place = number % (2 * count - 2);
      return pictures[place < count ? place : 2 * count - 2 - place]->QueryInterface(IID_PPV_ARGS(resource));
    }

    HRESULT STDMETHODCALLTYPE GetFrameDirtyRects(UINT, RECT *, UINT *needed) override {
      *needed = 0;
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetFrameMoveRects(UINT, DXGI_OUTDUPL_MOVE_RECT *, UINT *needed) override {
      *needed = 0;
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetFramePointerShape(UINT, void *, UINT *needed, DXGI_OUTDUPL_POINTER_SHAPE_INFO *) override {
      *needed = 0;
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE MapDesktopSurface(DXGI_MAPPED_RECT *) override {
      return DXGI_ERROR_UNSUPPORTED;
    }

    HRESULT STDMETHODCALLTYPE UnMapDesktopSurface() override {
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ReleaseFrame() override {
      return S_OK;
    }

  private:
    volatile LONG references = 1;
    DXGI_OUTDUPL_DESC desc;
    int rate;
    ComPtr<ID3D11Texture2D> pictures[count];
    LARGE_INTEGER frequency, start;
    long long last = 0;
    HANDLE timer;
  };
}  // namespace

extern "C" {
  int __real__ZN5platf4dxgi13duplication_t4initEPNS0_14display_base_tERKN5video8config_tE(duplication_t *self, display_base_t *display, const ::video::config_t &config);

  int __wrap__ZN5platf4dxgi13duplication_t4initEPNS0_14display_base_tERKN5video8config_tE(duplication_t *self, display_base_t *display, const ::video::config_t &config) {
    const int result = __real__ZN5platf4dxgi13duplication_t4initEPNS0_14display_base_tERKN5video8config_tE(self, display, config);
    if (result || !film_rate) {
      return result;
    }
    DXGI_OUTDUPL_DESC desc;
    self->dup->GetDesc(&desc);
    // The film has its own size, whatever the desktop has at the moment
    desc.ModeDesc.Width = W;
    desc.ModeDesc.Height = H;
    display->width = display->width_before_rotation = display->logical_width = W;
    display->height = display->height_before_rotation = display->logical_height = H;
    self->dup.reset(new film_t(display->device.get(), desc));
    display->display_refresh_rate = {(UINT) film_rate, 1};
    display->display_refresh_rate_rounded = film_rate;
    return 0;
  }
}
