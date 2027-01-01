// Checks the encoder for two video units with moving pictures (pics.bin, see pictures.py): every picture that a viewer decodes
// has to be exactly the one that both units use as their reference. Uses an own copy of the class to look inside.
//
//   bench exact <pictures> <dx,dy,dx,dy,...> <out>      check sums of every picture go to <out>.sums, the stream to <out>.hevc
//   bench last <pictures> <pictures per second> <out>   the same at full speed, only for the last two pictures; with "all"
//      for every picture: they stay on the card until the end, so that nothing waits for them during the run
//   bench pipe 0 0 <out>                                pictures from the standard input (3840x2160 P010)
//   bench leak <pictures> <way,way,...> <out>           how much memory a picture costs that never comes back
//      pictures: pic=<0-11>, cut=<n> (another one after every n pictures), colour=0 (no colours), dy=<n> (lines per
//               picture in "last"), band=flat|only (nothing in the rows that both units encode, or nothing elsewhere)
//      options: idr=<n> (key picture wanted at picture n), busy=<ms> (other work for the card in front of every exchange),
//               from=<n> (write the stream from this key picture on), each=<n> (only for every n-th picture), spoil=<n> (wrong lines beyond the seam after picture n, the test has to notice), nowait (leave out the wait for the exchange, to see whether the test notices), rate=<kbit/s>, fps=<n>
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <openssl/evp.h>
#include <wrl/client.h>

#include <fcntl.h>
#include <io.h>
#include <psapi.h>

#include "src/config.h"
#include "src/logging.h"

#define amf_split_encoder_t amf_split_encoder_exact_t
#define private public
#include "src/platform/windows/amf_split.h"
#undef private
#include "src/platform/windows/amf_split.cpp"

namespace platf::dxgi {
  static std::string option(const std::vector<std::string> &args, const std::string &name, const std::string &otherwise) {
    for (auto &a : args) {
      if (a == name) {
        return "1";
      }
      if (a.rfind(name + "=", 0) == 0) {
        return a.substr(name.size() + 1);
      }
    }
    return otherwise;
  }

  int exact(const std::vector<std::string> &args) {
    using steady = std::chrono::steady_clock;
    constexpr int W = encoder_t::width, H = encoder_t::height;
    const bool every = args[0] == "exact";
    const int count = std::stoi(args.at(1));
    const std::string name = args.at(3);
    const int fps = std::stoi(option(args, "fps", "90"));
    const int rate = std::stoi(option(args, "rate", "119000")) * 1000;
    const double busy = std::stod(option(args, "busy", "0"));
    const int each = std::stoi(option(args, "each", "1"));
    const bool nowait = option(args, "nowait", "0") == "1";
    int late = 0;
    std::set<int> idrs;
    for (auto &a : args) {
      if (a.rfind("idr=", 0) == 0) {
        idrs.insert(std::stoi(a.substr(4)));
      }
    }

    const bool all = option(args, "all", "0") == "1";
    const int cut = std::stoi(option(args, "cut", "0"));
    const int first_picture = std::stoi(option(args, "pic", "0"));
    const std::string band = option(args, "band", "");
    std::vector<std::vector<std::uint16_t>> pictures;
    FILE *f = fopen("pics.bin", "rb");
    for (int k = 0; k < (cut ? 12 : first_picture + 1); ++k) {
      std::vector<std::uint16_t> p(std::size_t(W) * H * 3 / 2);
      if (!f || fread(p.data(), 2, p.size(), f) != p.size()) {
        printf("pics.bin is missing\n");
        return 1;
      }
      if (option(args, "colour", "1") == "1") {
        // The file has no colours, so they are made of the brightness of other places
        for (int y = 0; y < H / 2; ++y) {
          for (int x = 0; x < W; ++x) {
            const int v = p[std::size_t(y * 2) * W + (x & 1 ? (x + 1300) % W : x)] >> 6;
            p[std::size_t(H + y) * W + x] = (x & 1 ? 1023 - v : v) << 6;
          }
        }
      }
      pictures.push_back(std::move(p));
    }
    fclose(f);
    int current = first_picture;

    ComPtr<IDXGIFactory1> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, &adapter)); ++i) {
      DXGI_ADAPTER_DESC1 d;
      adapter->GetDesc1(&d);
      if (d.VendorId == 0x1002) {
        break;
      }
    }
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_1;
    if (!adapter || FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, &level, 1, D3D11_SDK_VERSION, &device, nullptr, &ctx))) {
      printf("no device\n");
      return 1;
    }

    // The same settings that Sunshine makes for a stream
    auto av = avcodec_alloc_context3(avcodec_find_encoder_by_name("hevc_amf"));
    av->width = W;
    av->height = H;
    av->time_base = {1, fps};
    av->framerate = {fps, 1};
    av->gop_size = INT16_MAX;
    av->refs = 1;
    av->flags |= AV_CODEC_FLAG_CLOSED_GOP | AV_CODEC_FLAG_LOW_DELAY;
    if (option(args, "deblock", "0") == "1") {
      av->flags |= AV_CODEC_FLAG_LOOP_FILTER;
    }
    av->bit_rate = rate - 1;
    av->rc_max_rate = rate;
    av->rc_buffer_size = rate / fps;
    av->color_range = AVCOL_RANGE_JPEG;
    av->colorspace = AVCOL_SPC_BT2020_NCL;
    av->color_trc = AVCOL_TRC_SMPTE2084;
    av->color_primaries = AVCOL_PRI_BT2020;
    auto frame = av_frame_alloc();
    frame->color_trc = AVCOL_TRC_SMPTE2084;

    auto encoder = encoder_t::create(device.Get(), *av);
    if (!encoder) {
      printf("the encoder can't be used, see bench.log\n");
      return 1;
    }
    auto &impl = *encoder->impl;
    const auto &layout = impl.layout;

    // Raw P010 pictures from the standard input, the stream goes to <out>.hevc
    if (args[0] == "pipe") {
      _setmode(_fileno(stdin), _O_BINARY);
      FILE *to = fopen((name + ".hevc").c_str(), "wb");
      std::vector<std::uint16_t> p(std::size_t(W) * H * 3 / 2), q;
      std::vector<std::uint8_t> data;
      int n = 0;
      for (; fread(p.data(), 2, p.size(), stdin) == p.size(); ++n) {
        std::array<ComPtr<ID3D11Texture2D>, 2> input;
        for (int part = 0; part < 2; ++part) {
          const int lines = layout.lines(part), top = layout.top(part);
          q.assign(&p[std::size_t(top) * W], &p[std::size_t(top + lines) * W]);
          q.insert(q.end(), &p[std::size_t(H + top / 2) * W], &p[std::size_t(H + (top + lines) / 2) * W]);
          D3D11_TEXTURE2D_DESC desc {(UINT) W, (UINT) lines, 1, 1, DXGI_FORMAT_P010, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, D3D11_RESOURCE_MISC_SHARED};
          D3D11_SUBRESOURCE_DATA first {q.data(), (UINT) W * 2, 0};
          device->CreateTexture2D(&desc, &first, &input[part]);
        }
        ctx->Flush();
        bool idr = false;
        if (!encoder->encode({input[0].Get(), input[1].Get()}, *frame, idr, data)) {
          printf("picture %d failed, see bench.log\n", n);
          return 1;
        }
        fwrite(data.data(), 1, data.size(), to);
      }
      fclose(to);
      printf("%s: %d pictures, %d + %d rows\n", name.c_str(), n, layout.parts[0].rows, layout.parts[1].rows);
      return 0;
    }

    const auto make = [&](int part, long long dx, long long dy) {
      const auto &base = pictures[current];
      const int lines = layout.lines(part), top = layout.top(part);
      std::vector<std::uint16_t> q(std::size_t(W) * lines * 3 / 2);
      dx = ((dx % W) + W) % W & ~1;
      dy = ((dy % H) + H) % H & ~1;
      for (int y = 0; y < lines * 3 / 2; ++y) {
        const auto s = y < lines ? &base[std::size_t((y + top + dy) % H) * W] : &base[std::size_t(H + (y - lines + top / 2 + dy / 2) % (H / 2)) * W];
        const auto d = &q[std::size_t(y) * W];
        memcpy(d, s + dx, (W - dx) * 2);
        memcpy(d + W - dx, s, dx * 2);
        const int line = y < lines ? y + top : (y - lines) * 2 + top;
        const bool inside = line >= layout.top(1) && line < layout.lines(0);
        if (!band.empty() && inside == (band == "flat")) {
          std::fill_n(d, W, std::uint16_t(400 << 6));
        }
      }
      D3D11_TEXTURE2D_DESC desc {(UINT) W, (UINT) lines, 1, 1, DXGI_FORMAT_P010, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, D3D11_RESOURCE_MISC_SHARED};
      D3D11_SUBRESOURCE_DATA data {q.data(), (UINT) W * 2, 0};
      ComPtr<ID3D11Texture2D> texture;
      device->CreateTexture2D(&desc, &data, &texture);
      return texture;
    };

    // The picture as both encoders know it (the rows that each one sends), in the end in the format of FFmpeg's p010le
    using grabbed_t = std::array<ComPtr<ID3D11Buffer>, 2>;
    const auto from_line = [&](int part) {
      return layout.parts[part].keep_first * encoder_t::row;
    };
    const auto kept_lines = [&](int part) {
      return std::min(H, (layout.parts[part].keep_first + layout.parts[part].keep_rows) * encoder_t::row) - from_line(part);
    };
    const auto buffers = [&](D3D11_USAGE usage) {
      grabbed_t result;
      for (int part = 0; part < 2; ++part) {
        D3D11_BUFFER_DESC desc {(UINT) kept_lines(part) / 8 * memory_row * 3 / 2, usage, UINT(usage == D3D11_USAGE_STAGING ? 0 : D3D11_BIND_SHADER_RESOURCE), UINT(usage == D3D11_USAGE_STAGING ? D3D11_CPU_ACCESS_READ : 0), 0, 0};
        if (FAILED(device->CreateBuffer(&desc, nullptr, &result[part]))) {
          printf("no memory for a picture\n");
        }
      }
      return result;
    };
    const auto grab = [&](long long number, grabbed_t &to) {
      for (int part = 0; part < 2; ++part) {
        for (const bool colour : {false, true}) {
          const UINT position = memory_position(layout, part, number & 1, from_line(part), colour);
          const UINT length = kept_lines(part) / (colour ? 16 : 8) * memory_row;
          const D3D11_BOX box {position, 0, 0, position + length, 1, 1};
          ctx->CopySubresourceRegion(to[part].Get(), 0, colour ? kept_lines(part) / 8 * memory_row : 0, 0, 0, impl.units[part].memory.Get(), 0, &box);
        }
      }
    };
    auto staging = buffers(D3D11_USAGE_STAGING);
    std::vector<std::uint16_t> seen(std::size_t(W) * H * 3 / 2);
    const auto sum = [&]() {
      for (int part = 0; part < 2; ++part) {
        D3D11_MAPPED_SUBRESOURCE map {};
        if (FAILED(ctx->Map(staging[part].Get(), 0, D3D11_MAP_READ, 0, &map))) {
          printf("map failed\n");
          return std::string("-");
        }
        const int lines = kept_lines(part);
        for (int y = 0; y < lines * 3 / 2; ++y) {
          // Blocks of 8x8 values of brightness or 8x8 pairs of colour values
          const int block = y < lines ? 8 : 16;
          auto r = (const std::uint8_t *) map.pData + std::size_t(y / 8) * memory_row + y % 8 * block / 2 * 3;
          auto o = &seen[std::size_t(y < lines ? from_line(part) + y : H + from_line(part) / 2 + (y - lines)) * W];
          for (int x = 0; x < W; x += block, r += block * 12) {
            for (int i = 0; i < block / 2; ++i) {
              o[x + 2 * i] = (r[3 * i] | (r[3 * i + 1] & 15) << 8) << 6;
              o[x + 2 * i + 1] = (r[3 * i + 1] >> 4 | r[3 * i + 2] << 4) << 6;
            }
          }
        }
        ctx->Unmap(staging[part].Get(), 0);
      }
      if (option(args, "dump", "0") == "1") {
        FILE *d = fopen((name + ".seen").c_str(), "ab");
        fwrite(seen.data(), 2, seen.size(), d);
        fclose(d);
      }
      unsigned char md[16];
      unsigned int length = 0;
      EVP_Digest(seen.data(), seen.size() * 2, md, &length, EVP_md5(), nullptr);
      std::string text;
      for (auto b : md) {
        char two[3];
        snprintf(two, 3, "%02x", b);
        text += two;
      }
      return text;
    };

    // Other work for the card, stands for a game that is in front in the queue
    ComPtr<ID3D11ComputeShader> shader;
    ComPtr<ID3D11Buffer> constants, target;
    ComPtr<ID3D11UnorderedAccessView> view;
    ComPtr<ID3D11Query> query;
    D3D11_QUERY_DESC query_desc {D3D11_QUERY_EVENT, 0};
    device->CreateQuery(&query_desc, &query);
    const auto work = [&]() {
      ctx->CSSetShader(shader.Get(), nullptr, 0);
      ctx->CSSetConstantBuffers(0, 1, constants.GetAddressOf());
      ctx->CSSetUnorderedAccessViews(0, 1, view.GetAddressOf(), nullptr);
      ctx->Dispatch(1, 1, 1);
      ctx->Flush();
    };
    if (busy > 0) {
      const char *code = "cbuffer c : register(b0) { uint loops; uint3 pad; }; RWBuffer<float> o : register(u0);"
                         "[numthreads(1, 1, 1)] void main() { float x = o[0]; for (uint i = 0; i < loops; ++i) { x = frac(x * 1.37f + 0.11f); } o[0] = x; }";
      ComPtr<ID3DBlob> blob;
      D3DCompile(code, strlen(code), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &blob, nullptr);
      device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &shader);
      D3D11_BUFFER_DESC cd {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0}, td {16, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, 0, 0};
      D3D11_UNORDERED_ACCESS_VIEW_DESC vd {DXGI_FORMAT_R32_FLOAT, D3D11_UAV_DIMENSION_BUFFER};
      vd.Buffer.NumElements = 4;
      device->CreateBuffer(&cd, nullptr, &constants);
      device->CreateBuffer(&td, nullptr, &target);
      device->CreateUnorderedAccessView(target.Get(), &vd, &view);
      double loops = 100000;
      for (int round = 0; round < 6; ++round) {
        UINT data[4] {(UINT) loops, 0, 0, 0};
        ctx->UpdateSubresource(constants.Get(), 0, nullptr, data, 0, 0);
        work();
        ctx->End(query.Get());
        const auto start = steady::now();
        ctx->Flush();
        while (ctx->GetData(query.Get(), nullptr, 0, 0) == S_FALSE) {
        }
        const auto ms = std::chrono::duration<double, std::milli>(steady::now() - start).count();
        printf("other work: %.0f loops take %.2f ms\n", loops, ms);
        loops = std::clamp(loops * busy / ms, 1000.0, 4e8);
      }
    }

    FILE *stream = fopen((name + ".hevc").c_str(), "wb");
    FILE *sums = fopen((name + ".sums").c_str(), "wb");
    std::vector<int> moves;
    std::vector<std::array<ComPtr<ID3D11Texture2D>, 2>> ring;
    if (every) {
      std::stringstream list(args.at(2));
      for (std::string part; std::getline(list, part, ',');) {
        moves.push_back(std::stoi(part));
      }
    } else {
      const int dy = std::stoi(option(args, "dy", "14"));
      for (int k = 0; k < 16; ++k) {
        current = cut ? k / cut % 12 : first_picture;
        ring.push_back({make(0, 90 * k, dy * k), make(1, 90 * k, dy * k)});
      }
    }

    // Memory that never comes back, for different parts of the work
    if (args[0] == "leak") {
      const auto memory = []() {
        PROCESS_MEMORY_COUNTERS_EX c {};
        c.cb = sizeof(c);
        GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *) &c, sizeof(c));
        return (double) c.PrivateUsage;
      };
      std::array<std::array<amf::AMFSurfacePtr, 16>, 2> kept;
      for (int part = 0; part < 2; ++part) {
        for (int k = 0; k < 16; ++k) {
          impl.context->CreateSurfaceFromDX11Native(ring[k][part].Get(), &kept[part][k], nullptr);
        }
      }
      std::vector<std::uint8_t> data;
      std::stringstream list(args.at(2));
      for (std::string way; std::getline(list, way, ',');) {
        double before = 0;
        auto start = steady::now();
        for (int n = -300; n < count; ++n) {
          if (!n) {
            before = memory();
            start = steady::now();
          }
          const int k = std::abs(n) % 30 < 16 ? std::abs(n) % 30 : 30 - std::abs(n) % 30;
          const std::array<ID3D11Texture2D *, 2> input {ring[k][0].Get(), ring[k][1].Get()};
          bool idr = false, ok = true;
          if (way == "whole") {
            ok = encoder->encode(input, *frame, idr, data);
          } else if (way == "run") {  // only the encoders
            ok = impl.run(input, false);
            impl.picture += 1;
          } else if (way == "both" || way == "joined") {  // encoding and exchange, with or without joining, but no change of the rate
            ok = impl.run(input, false);
            impl.exchange();
            ok = ok && (way == "both" || impl.join(idr, data));
          } else if (way == "rate" || way == "rate3") {  // only the encoders, but with one or three new settings for every picture
            ok = impl.run(input, false);
            impl.picture += 1;
            for (auto &unit : impl.units) {
              unit.encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, (amf_int64) (60000000 + n % 2 * 3000000));
              if (way == "rate3") {
                unit.encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, (amf_int64) (60000000 + n % 2 * 3000000));
                unit.encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_VBV_BUFFER_SIZE, (amf_int64) (600000 + n % 2 * 30000));
              }
            }
          } else if (way == "exchange") {  // only the exchange, without encoding
            impl.exchange();
            impl.picture -= 1;
            impl.wait_for_exchange();
          } else if (way == "surface") {  // only wrapping the texture
            for (int part = 0; part < 2; ++part) {
              amf::AMFSurfacePtr surface;
              impl.context->CreateSurfaceFromDX11Native(input[part], &surface, nullptr);
            }
          } else {  // kept: always the same 16 surfaces, plain: without the access unit delimiter, one: only the first encoder
            const int units = way == "one" ? 1 : 2;
            for (int part = 0; part < units; ++part) {
              amf::AMFSurfacePtr surface;
              if (way == "kept") {
                surface = kept[part][k];
              } else {
                impl.context->CreateSurfaceFromDX11Native(input[part], &surface, nullptr);
              }
              if (way != "plain") {
                surface->SetPts(impl.picture);
                surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_INSERT_AUD, true);
              }
              ok = ok && impl.units[part].encoder->SubmitInput(surface) == AMF_OK;
            }
            for (int part = 0; part < units; ++part) {
              amf::AMFDataPtr output;
              while (ok && !output) {
                const auto result = impl.units[part].encoder->QueryOutput(&output);
                ok = output || result == AMF_OK || result == AMF_REPEAT;
              }
            }
            impl.picture += 1;
          }
          if (!ok) {
            printf("%s: picture %d failed\n", way.c_str(), n);
            return 1;
          }
        }
        const auto seconds = std::chrono::duration<double>(steady::now() - start).count();
        printf("leak %-9s %6.0f bytes per picture (%d pictures, %.2f ms each)\n", way.c_str(), (memory() - before) / count, count, seconds * 1000 / count);
      }
      const auto before = memory();
      encoder.reset();
      printf("leak: %.1f MB come back when the encoder is closed\n", (before - memory()) / 1e6);
      return 0;
    }

    // With "all" the pictures stay on the card until the end
    std::vector<grabbed_t> held;
    if (all && !every) {
      ComPtr<IDXGIAdapter3> adapter3;
      DXGI_QUERY_VIDEO_MEMORY_INFO info {};
      adapter.As(&adapter3);
      adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info);
      const double wanted_memory = count * 1.5 * 1.5 * W * H, free_memory = (double) info.Budget - (double) info.CurrentUsage;
      printf("memory on the card: %.1f GB free, %.1f GB for the pictures\n", free_memory / 1e9, wanted_memory / 1e9);
      if (wanted_memory > free_memory * 0.6) {
        printf("not enough memory on the card\n");
        return 1;
      }
      for (int n = 0; n < count; ++n) {
        held.push_back(buffers(D3D11_USAGE_DEFAULT));
      }
    }

    std::vector<double> times, sizes;
    std::array<int, 2> changes {};
    std::vector<std::uint8_t> data;
    fprintf(sums, "# %d\n", count - std::stoi(option(args, "from", "0")));
    long long x = 0, y = 0;
    std::size_t bytes = 0;
    std::array<double, 2> quantization {};
    const auto begin = steady::now();
    const double wanted = every ? 0 : std::stod(args.at(2));
    for (int n = 0; n < count; ++n) {
      std::array<ComPtr<ID3D11Texture2D>, 2> own;
      if (every) {
        current = cut ? n / cut % 12 : first_picture;
        own = {make(0, x, y), make(1, x, y)};
        ctx->Flush();
        x += moves[(2 * n) % moves.size()];
        y += moves[(2 * n + 1) % moves.size()];
      }
      const int place = n % 30;
      auto &input = every ? own : ring[place < 16 ? place : 30 - place];
      bool idr = idrs.count(n);
      if (busy > 0 && n % each == 0) {
        work();
      }
      late += n && !impl.exchanger.finished();
      const std::array<double, 2> factors {impl.units[0].used_factor, impl.units[1].used_factor};
      const auto start = steady::now();
      if (!encoder->encode({input[0].Get(), input[1].Get()}, *frame, idr, data)) {
        printf("picture %d failed, see bench.log\n", n);
        return 1;
      }
      times.push_back(std::chrono::duration<double, std::milli>(steady::now() - start).count());
      if (nowait) {
        impl.exchange_pending = false;
      }
      if (n == std::stoi(option(args, "spoil", "-1"))) {
        impl.wait_for_exchange();
        // Undo one exchange in the upper unit: 8 lines below the seam get replaced by others
        const int slot = (impl.picture - 1) & 1;
        const UINT from = memory_position(layout, 0, slot, 512, false);
        const D3D11_BOX box {from, 0, 0, from + memory_row, 1, 1};
        ctx->CopySubresourceRegion(impl.units[0].memory.Get(), 0, memory_position(layout, 0, slot, seam(layout), false), 0, 0, impl.units[0].memory.Get(), 0, &box);
      }
      if (idr != (!n || idrs.count(n))) {
        printf("picture %d: key picture %d\n", n, idr);
      }
      if (n >= std::stoi(option(args, "from", "0"))) {
        fwrite(data.data(), 1, data.size(), stream);
      }
      bytes += data.size();
      changes[0] += factors[0] != impl.units[0].used_factor;
      changes[1] += factors[1] != impl.units[1].used_factor;
      if (!idr) {
        sizes.push_back(data.size() * 8.0 * fps / rate * 100);
      }
      for (int k = 0; k < 2; ++k) {
        quantization[k] += impl.units[k].quantization / count;
      }
      if (!held.empty()) {
        grab(impl.picture - 1, held[n]);
      } else if (every || n >= count - 2) {
        grab(impl.picture - 1, staging);
        fprintf(sums, "%d %s\n", n - std::stoi(option(args, "from", "0")), sum().c_str());
      }
      if (wanted > 0) {
        while (std::chrono::duration<double>(steady::now() - begin).count() < (n + 1) / wanted) {
          std::this_thread::sleep_for(std::chrono::microseconds(300));
        }
      }
    }
    for (int n = 0; n < (int) held.size(); ++n) {
      for (int part = 0; part < 2; ++part) {
        ctx->CopyResource(staging[part].Get(), held[n][part].Get());
      }
      fprintf(sums, "%d %s\n", n, sum().c_str());
    }
    fclose(stream);
    fclose(sums);
    printf("%s: the rate was changed %d and %d times\n", name.c_str(), changes[0], changes[1]);
    double mean = 0;
    for (auto v : sizes) {
      mean += v / sizes.size();
    }
    std::sort(sizes.begin(), sizes.end());
    printf("%s: size in %% of what was asked for: %.1f on average, 95%% below %.0f, biggest %.0f; the units' data that gets sent: %.2f and %.2f\n", name.c_str(), mean, sizes[sizes.size() * 95 / 100], sizes.back(), impl.units[0].kept, impl.units[1].kept);
    std::sort(times.begin(), times.end());
    printf("%s: %d pictures, encoded in %.2f ms (middle), 99%% %.2f, longest %.2f; %.0f KB each, quantization %.1f and %.1f, share of the upper part %.2f; %d times the exchange was not finished when the next picture came\n", name.c_str(), count, times[times.size() / 2], times[times.size() * 99 / 100], times.back(), bytes / 1000.0 / count, quantization[0], quantization[1], impl.units[0].share, late);
    encoder.reset();
    av_frame_free(&frame);
    avcodec_free_context(&av);
    return 0;
  }
}  // namespace platf::dxgi
