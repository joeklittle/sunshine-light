// Test program around Sunshine's own capture and encoding code (same object files as sunshine.exe).
//
//   bench tick <seconds> <fps>                       tiny window that makes the desktop change, run it as an own process
//   bench equal                                      compares the encoder input of the old and the new way, bit for bit
//   bench stream <direct 0|1> <seconds> [file] ...   runs a real stream session without network
//        options: cursor (switch the pointer blending on and off), two (second session after a third of the time),
//                 reinit (display gets reinitialized once per second), sdr, nopointer (pointer never blended)
//   bench reconnect <direct 0|1> <times>             starts and stops sessions, watches handles and video memory
//   bench rates <seconds> <60,100,120> ...           pictures per second in and out, and the delay, in turns for
//        versions=012                                0 normal Sunshine, 1 one video unit without copy and statistics, 2 both units
//   bench load <seconds> <percent>                   keeps the card busy meanwhile, run it as an own process, see load() for
//                                                    the variables LOADDRAW, LOADPIECE, LOADSTEPS and LOADMEM
//   bench exact|last|leak|pipe ...                   see exact.cpp
//
// What the client asks for: fps=<n> rate=<kbit/s> slices=<n> refs=<n>. Encoder: units=1|2, split=<fps> (the layout for that
// rate). Pictures: film=1 (moving ones from pics.bin instead of the desktop), filmpic=<n>, filmdx=<points>, filmdy=<points>.
// Failures: failcreate=<n>, failat=<picture>, loseat=<picture>.
#include "src/platform/windows/amf_split.h"
#include "src/config.h"
#include "src/globals.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/platform/windows/display.h"
#include "src/video.h"

#include <pdh.h>
#include <pdhmsg.h>
#include <wrl/client.h>
#include <d3dcompiler.h>
#include <timeapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <map>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
}

using namespace std::literals;
using steady = std::chrono::steady_clock;

namespace video {
  std::unique_ptr<platf::encode_device_t> make_encode_device(platf::display_t &disp, const encoder_t &encoder, const config_t &config);
  std::unique_ptr<encode_session_t> make_encode_session(platf::display_t *disp, const encoder_t &encoder, const config_t &config, int width, int height, std::unique_ptr<platf::encode_device_t> encode_device);
  int encode(int64_t frame_nr, encode_session_t &session, safe::mail_raw_t::queue_t<packet_t> &packets, void *channel_data, std::optional<std::chrono::steady_clock::time_point> frame_timestamp);
}  // namespace video

// The film instead of the desktop, see film.cpp
extern std::atomic<int> film_rate, film_picture, film_dx, film_dy, film_only;
extern std::atomic<long long> film_given, film_missed;
static int film = 0;  // 1 = the rates test uses it, otherwise pictures per second

// ---------------------------------------------------------------------------------------------- helpers

struct shared_t {
  volatile LONG64 units;  // finished pieces of work
  volatile LONG stop;
  volatile LONG ready;
  volatile LONG fps;  // new pictures per second for the ticking window, 0 = as started
};

static shared_t *shared() {
  static shared_t *view = nullptr;
  if (!view) {
    auto map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(shared_t), L"Local\\SunshineLightBench");
    view = (shared_t *) MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(shared_t));
  }
  return view;
}

// FFmpeg asks AMD's encoder for statistics by name. no-statistics.py changed that name in the library. This writes the
// old or the new name into this program's own memory, so that one run can switch between Sunshine as installed and the
// lighter one. Returns the number of places.
static size_t set_statistics(bool on) {
  static std::vector<char *> places;
  // Put together at run time, so that the search does not find its own text
  const std::wstring head = std::wstring(L"Statis") + L"tics";
  const std::wstring names[2] = {head + L"Disabled", head + L"Feedback"};
  const auto bytes = (names[0].size() + 1) * sizeof(wchar_t);  // with the end mark
  if (places.empty()) {
    auto base = (char *) GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS *) (base + ((IMAGE_DOS_HEADER *) base)->e_lfanew);
    auto section = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
      if (!(section[i].Characteristics & IMAGE_SCN_CNT_INITIALIZED_DATA) || (section[i].Characteristics & IMAGE_SCN_MEM_DISCARDABLE)) {
        continue;
      }
      auto start = base + section[i].VirtualAddress;
      for (size_t k = 0; k + bytes <= section[i].Misc.VirtualSize; k += 2) {
        if (*(wchar_t *) (start + k) == L'S' && (!memcmp(start + k, names[0].c_str(), bytes) || !memcmp(start + k, names[1].c_str(), bytes))) {
          places.push_back(start + k);
        }
      }
    }
  }
  for (auto place : places) {
    DWORD old;
    VirtualProtect(place, bytes, PAGE_READWRITE, &old);
    memcpy(place, names[on].c_str(), bytes);
    VirtualProtect(place, bytes, old, &old);
  }
  return places.size();
}

// Time the graphics card's engines worked for this process so far, in milliseconds by engine type
static std::map<std::string, double> gpu_time() {
  static PDH_HQUERY query = nullptr;
  static PDH_HCOUNTER counter = nullptr;
  if (!query) {
    PdhOpenQueryW(nullptr, 0, &query);
    PdhAddEnglishCounterW(query, L"\\GPU Engine(*)\\Running Time", 0, &counter);
  }
  std::map<std::string, double> result;
  if (PdhCollectQueryData(query) != ERROR_SUCCESS) {
    printf("PdhCollectQueryData failed\n");
    return result;
  }
  DWORD size = 0;
  DWORD count = 0;
  if (PdhGetRawCounterArrayW(counter, &size, &count, nullptr) != (PDH_STATUS) PDH_MORE_DATA) {
    return result;
  }
  std::vector<char> buffer(size);
  auto items = (PDH_RAW_COUNTER_ITEM_W *) buffer.data();
  if (PdhGetRawCounterArrayW(counter, &size, &count, items) != ERROR_SUCCESS) {
    return result;
  }
  const auto mine = L"pid_" + std::to_wstring(GetCurrentProcessId()) + L"_";
  for (DWORD i = 0; i < count; ++i) {
    std::wstring name = items[i].szName;
    if (name.rfind(mine, 0) != 0) {
      continue;
    }
    auto type = name.substr(name.find(L"engtype_") + 8);
    auto eng = name.substr(name.find(L"_eng_") + 5);
    eng = eng.substr(0, eng.find(L'_'));
    std::string key;
    for (auto c : type + L"#" + eng) {
      key += (char) c;
    }
    result[key] += items[i].RawValue.FirstValue / 10000.0;
  }
  return result;
}

static double video_memory_mb() {
  Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
  Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
  Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter3;
  DXGI_QUERY_VIDEO_MEMORY_INFO info {};
  if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumAdapters1(0, &adapter)) && SUCCEEDED(adapter.As(&adapter3))) {
    adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info);
  }
  return info.CurrentUsage / 1048576.0;
}

static DWORD handles() {
  DWORD n = 0;
  GetProcessHandleCount(GetCurrentProcess(), &n);
  return n;
}

// What the client asks for, can be changed on the command line: fps=90 rate=119000 slices=8 units=2
static int other_fps = 0;  // reconnect: every second session asks for this rate
static int client_fps = 100, client_rate = 100000, client_slices = 1, client_refs = 1;  // some clients send refs=0

static video::config_t client_config(bool hdr = true, int width = 3840, int height = 2160) {
  video::config_t c {};
  c.width = width;
  c.height = height;
  c.framerate = client_fps;
  c.bitrate = client_rate;
  c.slicesPerFrame = client_slices;
  c.numRefFrames = client_refs;
  c.encoderCscMode = 1;  // full range
  c.videoFormat = 1;  // HEVC
  c.dynamicRange = hdr ? 1 : 0;
  return c;
}

// ---------------------------------------------------------------------------------------------- tick

static int tick(int seconds, int fps) {
  WNDCLASSW wc {};
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"BenchTick";
  RegisterClassW(&wc);
  auto x = GetSystemMetrics(SM_CXSCREEN) - 2;
  auto y = GetSystemMetrics(SM_CYSCREEN) - 2;
  auto wnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT, L"BenchTick", L"", WS_POPUP, x, y, 2, 2, nullptr, nullptr, wc.hInstance, nullptr);
  if (!wnd) {
    return 1;
  }
  // Not ShowWindow, whose first call may follow the hidden state this process gets started with
  SetWindowPos(wnd, HWND_TOPMOST, x, y, 2, 2, SWP_NOACTIVATE | SWP_SHOWWINDOW);
  HBRUSH brushes[2] = {CreateSolidBrush(RGB(40, 40, 40)), CreateSolidBrush(RGB(60, 60, 60))};
  auto timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  const auto start = steady::now();
  auto next = start;
  for (int i = 0; next < start + std::chrono::seconds(seconds); ++i) {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      DispatchMessageW(&msg);
    }
    auto dc = GetDC(wnd);
    RECT r {0, 0, 2, 2};
    FillRect(dc, &r, brushes[i & 1]);
    ReleaseDC(wnd, dc);
    GdiFlush();
    next += std::chrono::microseconds(1000000 / (shared()->fps > 0 ? shared()->fps : fps));
    LARGE_INTEGER due;
    due.QuadPart = -std::max<long long>(1, std::chrono::duration_cast<std::chrono::nanoseconds>(next - steady::now()).count() / 100);
    SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
    WaitForSingleObject(timer, 1000);
  }
  DestroyWindow(wnd);
  return 0;
}

// ---------------------------------------------------------------------------------------------- equal

// From hooks.cpp
extern std::atomic<int> fail_create, fail_encode, lose_device, encode_calls;
extern bool keep_parts, kept_direct;
extern std::array<std::vector<std::uint8_t>, 2> kept_parts;
extern std::array<std::size_t, 2> kept_tops, kept_lines;
extern int split_for;

static bool two_units_wanted = false;

struct grab_t {
  D3D11_TEXTURE2D_DESC desc {};
  std::vector<uint8_t> data;
  bool direct = false;
};

// Captures one desktop frame with Sunshine's code and returns what the encoder gets
static grab_t grab(const video::config_t &config, bool direct, bool cursor, bool cursor_only_update = false) {
  grab_t result;
  config::video.amd.amd_direct_convert = direct;
  config::video.amd.amd_two_units = direct && two_units_wanted;
  auto disp = platf::display(platf::mem_type_e::dxgi, "", config);
  if (!disp) {
    printf("no display\n");
    return result;
  }
  auto dev = video::make_encode_device(*disp, video::amdvce, config);
  auto *av = dynamic_cast<platf::avcodec_encode_device_t *>(dev.get());
  if (!av) {
    printf("no encode device\n");
    return result;
  }
  auto session = video::make_encode_session(disp.get(), video::amdvce, config, disp->width, disp->height, std::move(dev));
  if (!session) {
    printf("no session\n");
    return result;
  }

  std::vector<std::shared_ptr<platf::img_t>> pool(4);
  int frames = 0;
  // With cursor_only_update the pointer blending gets switched on after the first frame
  bool show_cursor = cursor && !cursor_only_update;
  const auto start = steady::now();
  int convert_result = 0;
  auto status = disp->capture(
    [&](std::shared_ptr<platf::img_t> &&img, bool frame_captured) {
      if (frame_captured && img) {
        convert_result |= session->convert(*img);
        frames += 1;
        if (cursor_only_update && !show_cursor) {
          show_cursor = true;
        } else {
          return false;
        }
      }
      return steady::now() - start < 3s;
    },
    [&](std::shared_ptr<platf::img_t> &img_out) {
      for (auto &img : pool) {
        if (!img) {
          img = disp->alloc_img();
        }
        if (img.use_count() == 1) {
          img_out = img;
          return true;
        }
      }
      return false;
    },
    &show_cursor
  );
  if (frames == 0 || convert_result) {
    printf("captured %d frames, convert %d, status %d\n", frames, convert_result, (int) status);
    return result;
  }

  if (av->has_encoder()) {
    // Put the picture together from what both video units get
    keep_parts = true;
    auto packets = mail::man->queue<video::packet_t>(mail::video_packets);
    const auto encoded = video::encode(1, *session, packets, nullptr, std::nullopt);
    while (packets->pop(0ms)) {
    }
    keep_parts = false;
    constexpr size_t row = 3840 * 2;
    const auto &tops = kept_tops, &lines = kept_lines;
    result.desc = {3840, 2160, 1, 1, DXGI_FORMAT_P010};
    result.direct = kept_direct;
    result.data.resize(row * 2160 * 3 / 2);
    size_t twice = 0;
    for (int part = 0; part < 2; ++part) {
      if (encoded || kept_parts[part].size() != row * lines[part] * 3 / 2) {
        printf("part %d has %zu bytes, encode %d\n", part, kept_parts[part].size(), encoded);
        result.data.clear();
        return result;
      }
      for (size_t y = 0; y < lines[part] * 3 / 2; ++y) {
        const auto to = y < lines[part] ? tops[part] + y : 2160 + tops[part] / 2 + (y - lines[part]);
        const auto line = &kept_parts[part][y * row];
        const bool both = part && (y < lines[part] ? to < lines[0] : to < 2160 + lines[0] / 2);
        if (both && memcmp(&result.data[to * row], line, row)) {
          twice += 1;
        }
        memcpy(&result.data[to * row], line, row);
      }
    }
    if (twice) {
      printf("%zu lines are not the same in both parts\n", twice);
      result.data[0] ^= 0x40;  // counts as a difference
    }
    return result;
  }

  auto texture = (ID3D11Texture2D *) av->frame->data[0];
  Microsoft::WRL::ComPtr<ID3D11Device> device;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
  texture->GetDevice(&device);
  device->GetImmediateContext(&ctx);
  texture->GetDesc(&result.desc);
  result.direct = result.desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
  auto desc = result.desc;
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = 0;
  desc.MiscFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  desc.ArraySize = 1;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
  if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging))) {
    printf("no staging texture\n");
    return result;
  }
  ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, texture, 0, nullptr);
  D3D11_MAPPED_SUBRESOURCE map {};
  if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) {
    printf("map failed\n");
    return result;
  }
  const size_t row = desc.Width * (desc.Format == DXGI_FORMAT_P010 ? 2 : 1);
  const size_t rows = desc.Height * 3 / 2;
  result.data.resize(row * rows);
  for (size_t y = 0; y < rows; ++y) {
    memcpy(&result.data[y * row], (uint8_t *) map.pData + y * map.RowPitch, row);
  }
  ctx->Unmap(staging.Get(), 0);
  return result;
}

struct compare_t {
  size_t values = 0;  // all values of the picture
  size_t still = 0;  // values in tiles that did not move, only these are compared
  size_t different = 0;  // of these: different in the middle picture
  int largest = 0;
  std::vector<std::pair<int, int>> tiles;  // tiles with differences
};

constexpr int tile = 64;

// a and b were made the old way, before and after n. A tile counts as moving if anything in it or in a
// neighbouring tile changed between a and b, so that a small animation can't be taken for an error.
template<class T, int shift>
static compare_t compare_values(const grab_t &a, const grab_t &n, const grab_t &b) {
  compare_t r;
  auto pa = (const T *) a.data.data();
  auto pn = (const T *) n.data.data();
  auto pb = (const T *) b.data.data();
  const int width = a.desc.Width;
  const int height = a.desc.Height;
  const int cols = (width + tile - 1) / tile;
  const int rows = (height + tile - 1) / tile;
  r.values = a.data.size() / sizeof(T);

  auto tile_of = [&](size_t i) {
    const int x = i % width;
    int y = i / width;
    if (y >= height) {
      y = (y - height) * 2;  // colour plane
    }
    return std::pair(x / tile, y / tile);
  };

  std::vector<char> moving(cols * rows);
  for (size_t i = 0; i < r.values; ++i) {
    if (pa[i] != pb[i]) {
      auto [tx, ty] = tile_of(i);
      for (int y = std::max(0, ty - 1); y <= std::min(rows - 1, ty + 1); ++y) {
        for (int x = std::max(0, tx - 1); x <= std::min(cols - 1, tx + 1); ++x) {
          moving[y * cols + x] = 1;
        }
      }
    }
  }

  std::vector<char> differs(cols * rows);
  for (size_t i = 0; i < r.values; ++i) {
    auto [tx, ty] = tile_of(i);
    if (moving[ty * cols + tx]) {
      continue;
    }
    r.still += 1;
    if (pa[i] != pn[i]) {
      r.different += 1;
      r.largest = std::max(r.largest, std::abs((pa[i] >> shift) - (pn[i] >> shift)));
      differs[ty * cols + tx] = 1;
    }
  }
  for (int y = 0; y < rows; ++y) {
    for (int x = 0; x < cols; ++x) {
      if (differs[y * cols + x]) {
        r.tiles.emplace_back(x * tile, y * tile);
      }
    }
  }
  return r;
}

static compare_t compare(const grab_t &a, const grab_t &n, const grab_t &b) {
  if (a.data.empty() || a.data.size() != n.data.size() || a.data.size() != b.data.size() || a.desc.Format != n.desc.Format) {
    compare_t r;
    r.different = SIZE_MAX;
    return r;
  }
  return a.desc.Format == DXGI_FORMAT_P010 ? compare_values<uint16_t, 6>(a, n, b) : compare_values<uint8_t, 0>(a, n, b);
}

static std::string describe(const compare_t &r, int attempts) {
  char text[200];
  if (r.different == SIZE_MAX) {
    return "no usable pictures";
  }
  snprintf(text, sizeof(text), "%zu different of %zu compared (%.1f%% of the picture), attempts %d", r.different, r.still, 100.0 * r.still / r.values, attempts);
  std::string s = text;
  if (r.different) {
    snprintf(text, sizeof(text), ", largest %d, %zu tiles:", r.largest, r.tiles.size());
    s += text;
    for (size_t i = 0; i < std::min<size_t>(r.tiles.size(), 6); ++i) {
      s += " " + std::to_string(r.tiles[i].first) + "," + std::to_string(r.tiles[i].second);
    }
  }
  return s;
}

// only: number of the one case to run (1 to 7), 0 for all
static int equal(int only) {
  struct {
    const char *name;
    bool hdr;
    int width, height;
    bool cursor, cursor_only_update;
  } cases[] = {
    {"4K HDR", true, 3840, 2160, false, false},
    {"4K SDR", false, 3840, 2160, false, false},
    {"1440p HDR", true, 2560, 1440, false, false},
    {"1080p SDR", false, 1920, 1080, false, false},
    {"1280x800 HDR, black bars", true, 1280, 800, false, false},
    {"4K HDR, pointer visible from the start", true, 3840, 2160, true, false},
    {"4K HDR, pointer appears later", true, 3840, 2160, true, true},
  };
  int bad = 0;
  std::string report;
  int number = 0;
  for (auto &c : cases) {
    number += 1;
    if (only && only != number) {
      continue;
    }
    auto config = client_config(c.hdr, c.width, c.height);
    report += c.name;
    report += "\n";
    // First the control: an old picture between two old ones. Then a new one between two old ones.
    for (bool direct : {false, true}) {
      compare_t best;
      bool used = false;
      size_t nonzero = 0;
      int attempts = 0;
      std::string each;
      auto a = grab(config, false, c.cursor, false);
      while (attempts < 6) {
        attempts += 1;
        auto n = grab(config, direct, c.cursor, direct && c.cursor_only_update);
        auto b = grab(config, false, c.cursor, false);
        auto r = compare(a, n, b);
        each += " " + std::to_string(r.different) + "/" + std::to_string(100 * r.still / r.values) + "%";
        if (attempts == 1 || std::pair(r.different, r.values - r.still) < std::pair(best.different, best.values - best.still)) {
          best = r;
          used = n.direct;
          nonzero = n.data.empty() ? 0 : 100 * std::count_if(n.data.begin(), n.data.end(), [](uint8_t v) {
                                             return v != 0;
                                           }) / n.data.size();
        }
        if (best.different == 0 && best.still * 10 > best.values * 8) {
          break;  // more than 80% of the picture stood still and is equal
        }
        a = std::move(b);
      }
      report += direct ? "  new between old: " : "  old between old: ";
      report += describe(best, attempts) + (direct ? (used ? ", direct texture" : ", copied (as intended with a pointer)") : "") + ", " + std::to_string(nonzero) + "% of the bytes not 0; every attempt (different/compared):" + each + "\n";
      if (direct && best.different) {
        bad += 1;
      }
    }
  }
  printf("\nREPORT\n%s%s\n", report.c_str(), bad ? "NOT EQUAL" : "all equal");
  return bad;
}

// ---------------------------------------------------------------------------------------------- stream

struct options_t {
  bool cursor = false, two = false, reinit = false, sdr = false, nopointer = false;
};

static int stream(bool direct, int seconds, const std::string &file, const options_t &o) {
  config::video.amd.amd_direct_convert = direct;
  display_cursor = !o.nopointer;

  auto config = client_config(!o.sdr);
  auto packets = mail::man->queue<video::packet_t>(mail::video_packets);
  auto mail1 = std::make_shared<safe::mail_raw_t>();
  auto mail2 = std::make_shared<safe::mail_raw_t>();
  int one = 1;
  int two = 2;

  std::ofstream out, out2;
  if (!file.empty()) {
    out.open(file, std::ios::binary);
    if (o.two) {
      out2.open(file + ".second.hevc", std::ios::binary);
    }
  }

  std::thread session1([&] {
    video::capture(mail1, config, &one);
  });
  std::thread session2;

  std::map<std::string, double> gpu0;
  steady::time_point t0 {}, t1 {};
  size_t n = 0, bytes = 0, n2 = 0, idr = 0;
  std::vector<double> latency, gaps;
  steady::time_point last {};
  int step = 0;

  const auto start = steady::now();
  const auto end = start + std::chrono::seconds(seconds) + 1500ms;
  while (steady::now() < end) {
    auto packet = packets->pop(100ms);
    const auto now = steady::now();
    const auto elapsed = now - start;

    // The first 1.5 seconds are for starting up
    if (t0 == steady::time_point {} && elapsed > 1500ms) {
      gpu0 = gpu_time();
      t0 = steady::now();
      last = {};
    }
    if (packet) {
      if (packet->channel_data == &two) {
        n2 += 1;
        if (out2.is_open()) {
          out2.write((const char *) packet->data(), packet->data_size());
        }
      } else {
        if (out.is_open()) {
          out.write((const char *) packet->data(), packet->data_size());
        }
        idr += packet->is_idr();
        if (t0 != steady::time_point {}) {
          n += 1;
          bytes += packet->data_size();
          if (packet->frame_timestamp) {
            latency.push_back(std::chrono::duration<double, std::milli>(now - *packet->frame_timestamp).count());
          }
          if (last != steady::time_point {}) {
            gaps.push_back(std::chrono::duration<double, std::milli>(now - last).count());
          }
          last = now;
        }
      }
    }

    const int s = (int) (elapsed / 250ms);
    if (s != step) {
      step = s;
      if (o.cursor && !o.nopointer) {
        display_cursor = (s % 4) < 2;
      }
      if (o.reinit && s % 4 == 0 && s > 6) {
        mail::man->event<int>(mail::switch_display)->raise(0);
      }
      if (o.two && !session2.joinable() && elapsed > std::chrono::seconds(seconds) / 3) {
        session2 = std::thread([&] {
          video::capture(mail2, config, &two);
        });
      }
      if (o.two && session2.joinable() && elapsed > std::chrono::seconds(seconds) * 2 / 3) {
        mail2->event<bool>(mail::shutdown)->raise(true);
      }
    }
  }
  auto gpu1 = gpu_time();
  t1 = steady::now();

  const auto stop = steady::now();
  mail1->event<bool>(mail::shutdown)->raise(true);
  mail2->event<bool>(mail::shutdown)->raise(true);
  session1.join();
  if (session2.joinable()) {
    session2.join();
  }
  const auto stopped = std::chrono::duration<double, std::milli>(steady::now() - stop).count();
  while (packets->pop(0ms)) {
  }

  const auto secs = std::chrono::duration<double>(t1 - t0).count();
  auto stat = [](std::vector<double> v) {
    if (v.empty()) {
      return "none"s;
    }
    std::sort(v.begin(), v.end());
    char text[128];
    snprintf(text, sizeof(text), "average %.2f, middle %.2f, 99%% %.2f, longest %.2f ms", std::accumulate(v.begin(), v.end(), 0.0) / v.size(), v[v.size() / 2], v[v.size() * 99 / 100], v.back());
    return std::string(text);
  };
  printf("%s: %zu pictures in %.1f s = %.1f fps, %.1f Mbit/s, %zu key pictures, second session %zu pictures, stopped in %.0f ms\n", direct ? "NEW" : "OLD", n, secs, n / secs, bytes * 8 / 1e6 / secs, idr, n2, stopped);
  printf("   desktop picture to encoded picture: %s\n", stat(latency).c_str());
  printf("   time between pictures:              %s\n", stat(gaps).c_str());
  double all = 0;
  for (auto &[key, ms] : gpu1) {
    const auto used = ms - gpu0[key];
    if (used > 0.05) {
      printf("   card, %-18s %8.1f ms in all, %.4f ms per picture, %.2f%%\n", key.c_str(), used, used / std::max<size_t>(1, n), used / 10 / secs);
      if (key.rfind("3D", 0) == 0) {
        all += used;
      }
    }
  }
  printf("   RESULT %s 3D %.4f ms per picture\n", direct ? "NEW" : "OLD", all / std::max<size_t>(1, n));
  return n > 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------------------------- reconnect

static int reconnect(bool direct, int times) {
  const int usual = client_fps;
  config::video.amd.amd_direct_convert = direct;
  display_cursor = false;
  auto packets = mail::man->queue<video::packet_t>(mail::video_packets);
  for (int i = 0; i < times; ++i) {
    client_fps = other_fps && i % 2 ? other_fps : usual;  // another way to divide the picture
    film_rate = film ? client_fps : 0;
    auto mail = std::make_shared<safe::mail_raw_t>();
    const auto start = steady::now();
    std::thread session([&] {
      video::capture(mail, client_config(), nullptr);
    });
    size_t n = 0;
    double first = 0;
    while (steady::now() - start < 1200ms) {
      if (packets->pop(50ms)) {
        if (!n) {
          first = std::chrono::duration<double, std::milli>(steady::now() - start).count();
        }
        n += 1;
      }
    }
    const auto during = video_memory_mb();
    mail->event<bool>(mail::shutdown)->raise(true);
    session.join();
    while (packets->pop(0ms)) {
    }
    printf("%s session %2d: first picture after %.0f ms, %zu pictures, %lu handles, video memory %.0f MB during it, %.0f MB after it\n", direct ? "NEW" : "OLD", i + 1, first, n, handles(), during, video_memory_mb());
  }
  return 0;
}

// ---------------------------------------------------------------------------------------------- load

// Stands for the game. Keeps the card busy, but with one single shader thread: full clock, little power.
// share: part of the time in percent, 100 = as much as the card can do
static int load(int seconds, int share) {
  // LOADMEM=1: work that mostly reads and writes the card's memory, 256 MB in turn, too much for the card's cache
  const bool memory = getenv("LOADMEM") != nullptr;
  // LOADPIECE=<ms>: size of one piece of work, a game sends larger ones than the usual half millisecond
  const double piece = getenv("LOADPIECE") ? atof(getenv("LOADPIECE")) : 0.5;
  const int ahead = std::max(1, (int) (8 / piece));
  // LOADSTEPS=<n>: so many separate steps in one piece, as a game has many draw calls in one
  const int steps = getenv("LOADSTEPS") ? atoi(getenv("LOADSTEPS")) : 1;
  const char *code = "cbuffer c : register(b0) { uint loops; uint3 pad; }; RWBuffer<float> o : register(u0);"
                     "[numthreads(1, 1, 1)] void main() { float x = o[0]; for (uint i = 0; i < loops; ++i) { x = frac(x * 1.37f + 0.11f); } o[0] = x; }";
  Microsoft::WRL::ComPtr<ID3D11Device> device;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
  Microsoft::WRL::ComPtr<ID3DBlob> blob;
  Microsoft::WRL::ComPtr<ID3D11ComputeShader> shader;
  Microsoft::WRL::ComPtr<ID3D11Buffer> constants, target;
  Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> view;
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx)) ||
      FAILED(D3DCompile(code, strlen(code), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &blob, nullptr)) ||
      FAILED(device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &shader))) {
    printf("load: no device or shader\n");
    return 1;
  }
  const char *mover = "cbuffer c : register(b0) { uint groups; uint at; uint2 pad; }; RWByteAddressBuffer a : register(u0); RWByteAddressBuffer b : register(u1);"
                      "[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) { uint x = ((id.y * 256 * 64 + id.x + at) & 0x7FFFFF) * 16; b.Store4(x, a.Load4(x) + 1); }";
  Microsoft::WRL::ComPtr<ID3D11Buffer> big[2];
  Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> raw[2];
  if (memory) {
    D3D11_BUFFER_DESC bd {128u << 20, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
    D3D11_UNORDERED_ACCESS_VIEW_DESC rd {DXGI_FORMAT_R32_TYPELESS, D3D11_UAV_DIMENSION_BUFFER};
    rd.Buffer.NumElements = 32u << 20;
    rd.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    for (int i = 0; i < 2; ++i) {
      if (FAILED(device->CreateBuffer(&bd, nullptr, &big[i])) || FAILED(device->CreateUnorderedAccessView(big[i].Get(), &rd, &raw[i]))) {
        printf("load: no memory\n");
        return 1;
      }
    }
    if (FAILED(D3DCompile(mover, strlen(mover), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, blob.ReleaseAndGetAddressOf(), nullptr)) ||
        FAILED(device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, shader.ReleaseAndGetAddressOf()))) {
      printf("load: no shader for the memory\n");
      return 1;
    }
  }
  D3D11_BUFFER_DESC cd {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  D3D11_BUFFER_DESC td {16, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, 0, 0};
  D3D11_UNORDERED_ACCESS_VIEW_DESC vd {DXGI_FORMAT_R32_FLOAT, D3D11_UAV_DIMENSION_BUFFER};
  vd.Buffer.NumElements = 4;
  device->CreateBuffer(&cd, nullptr, &constants);
  device->CreateBuffer(&td, nullptr, &target);
  if (FAILED(device->CreateUnorderedAccessView(target.Get(), &vd, &view))) {
    printf("load: no view\n");
    return 1;
  }
  ctx->CSSetShader(shader.Get(), nullptr, 0);
  ctx->CSSetConstantBuffers(0, 1, constants.GetAddressOf());
  ctx->CSSetUnorderedAccessViews(0, 1, view.GetAddressOf(), nullptr);

  constexpr int count = 32;
  Microsoft::WRL::ComPtr<ID3D11Query> done[count];
  D3D11_QUERY_DESC qd {D3D11_QUERY_EVENT, 0};
  for (auto &q : done) {
    device->CreateQuery(&qd, &q);
  }
  UINT groups = 1, place = 0;  // for the memory: rows of 256 groups per piece, and where the next piece starts
  // LOADDRAW=1: draw calls that cover a 1080p picture, instead of computing
  const bool draws = getenv("LOADDRAW") != nullptr;
  Microsoft::WRL::ComPtr<ID3D11VertexShader> vs;
  Microsoft::WRL::ComPtr<ID3D11PixelShader> ps;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> canvas;
  Microsoft::WRL::ComPtr<ID3D11RenderTargetView> canvas_view;
  if (draws) {
    const char *draw = "cbuffer c : register(b0) { uint loops; uint3 pad; };"
                       "float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 2 ? 3 : -1, id == 1 ? 3 : -1, 0, 1); }"
                       "Texture2D<float> t : register(t0);"
                       "float4 ps(float4 at : SV_Position) : SV_Target { uint n = (uint) at.x * 73856093u ^ (uint) at.y * 19349663u; float x = 0;"
                       "for (uint i = 0; i < loops; ++i) { n = n * 1664525u + 1013904223u; x += t.Load(int3(n >> 20, (n >> 8) & 4095, 0)); n += (uint) x; } return x; }";
    D3D11_TEXTURE2D_DESC cd2 {1920, 1080, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
    Microsoft::WRL::ComPtr<ID3DBlob> vb, pb;
    if (FAILED(D3DCompile(draw, strlen(draw), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vb, nullptr)) || FAILED(D3DCompile(draw, strlen(draw), nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &pb, nullptr)) ||
        FAILED(device->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &vs)) || FAILED(device->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &ps)) ||
        FAILED(device->CreateTexture2D(&cd2, nullptr, &canvas)) || FAILED(device->CreateRenderTargetView(canvas.Get(), nullptr, &canvas_view))) {
      printf("load: no shader for drawing\n");
      return 1;
    }
    const D3D11_VIEWPORT port {0, 0, 1920, 1080, 0, 1};
    ctx->RSSetViewports(1, &port);
    ctx->OMSetRenderTargets(1, canvas_view.GetAddressOf(), nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs.Get(), nullptr, 0);
    ctx->PSSetShader(ps.Get(), nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, constants.GetAddressOf());
    const D3D11_TEXTURE2D_DESC picture {4096, 4096, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, 0};
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> texture_view;
    if (FAILED(device->CreateTexture2D(&picture, nullptr, &texture)) || FAILED(device->CreateShaderResourceView(texture.Get(), nullptr, &texture_view))) {
      printf("load: no texture\n");
      return 1;
    }
    ctx->PSSetShaderResources(0, 1, texture_view.GetAddressOf());
  }
  auto submit = [&](int slot) {
    if (draws) {
      for (int i = 0; i < steps; ++i) {
        ctx->Draw(3, 0);
      }
    } else if (memory) {
      const UINT data[4] {groups, place, 0, 0};
      ctx->UpdateSubresource(constants.Get(), 0, nullptr, data, 0, 0);
      if (place == 0) {
        std::swap(raw[0], raw[1]);
        ID3D11UnorderedAccessView *views[2] {raw[0].Get(), raw[1].Get()};
        ctx->CSSetUnorderedAccessViews(0, 2, views, nullptr);
      }
      ctx->Dispatch(256, groups, 1);
      place = (place + groups * 256 * 64) & 0x7FFFFF;
    } else {
      for (int i = 0; i < steps; ++i) {
        ctx->Dispatch(1, 1, 1);
      }
    }
    ctx->End(done[slot].Get());
    ctx->Flush();
  };
  auto wait = [&](int slot) {
    while (ctx->GetData(done[slot].Get(), nullptr, 0, 0) == S_FALSE) {
      Sleep(1);
    }
  };
  auto set_loops = [&](UINT n) {
    UINT data[4] {std::max(1u, n / steps), 0, 0, 0};
    ctx->UpdateSubresource(constants.Get(), 0, nullptr, data, 0, 0);
  };

  // Find the size of one piece of work that takes about half a millisecond at full clock
  UINT loops = getenv("LOADDRAW") ? 4 * steps : 20000;
  double last_ms = 0;
  for (int round = 0; round < 14; ++round) {
    if (!memory) {
      set_loops(loops);
    }
    groups = memory ? std::clamp(loops / 2500, 1u, 512u) : 1;
    const auto start = steady::now();
    const int tries = std::max(20, (int) (100 / piece));
    for (int i = 0; i < tries; ++i) {
      submit(i % count);
      if (i >= ahead) {
        wait((i - ahead) % count);
      }
    }
    for (int i = 0; i < count; ++i) {
      if (i < tries) {
        wait((tries - 1 - i) % count);
      }
    }
    const auto ms = std::chrono::duration<double, std::milli>(steady::now() - start).count() / tries;
    last_ms = ms;
    if (round >= 5 && std::abs(ms / piece - 1) < 0.04) {
      break;
    }
    loops = (UINT) std::clamp(loops * piece / ms, draws ? 1.0 * steps : 1000.0, 5e7);
  }
  if (memory) {
    groups = std::clamp(loops / 2500, 1u, 512u);
    printf("load: %.0f GB/s read and the same written while a piece runs\n", groups * 256.0 * 64 * 16 / piece / 1e6);
    fflush(stdout);
  } else {
    set_loops(loops);
  }

  auto s = shared();
  s->units = 0;
  s->ready = 1;
  const auto start = steady::now();
  LONG64 sent = 0;
  while (!s->stop && steady::now() - start < std::chrono::seconds(seconds)) {
    // About 16 pieces (8 ms) are always waiting for the card, like the frames a game sends ahead
    if (share < 100) {
      const auto due = (LONG64) (std::chrono::duration<double, std::milli>(steady::now() - start).count() * share / 100 / piece);
      if (sent >= due) {
        Sleep(1);
        continue;
      }
    }
    if (sent >= ahead) {
      wait((sent - ahead) % count);
      s->units = (sent - ahead + 1) * piece / 0.5;
    }
    submit(sent % count);
    sent += 1;
  }
  s->ready = 0;
  printf("load: %u loops per piece (%.2f ms when measured), %lld pieces\n", loops, last_ms, sent);
  return 0;
}

// Clock, power and temperature from AMD's driver
struct card_t {
  struct sensor_t {
    int supported, value;
  };

  struct log_t {
    int size;
    sensor_t sensors[256];
  };

  HMODULE dll = LoadLibraryW(L"atiadlxx.dll");
  void *ctx = nullptr;
  int index = -1;

  static void *__stdcall alloc(int n) {
    return malloc(n);
  }

  bool read(int i, log_t &log) {
    static auto query = (int (*)(void *, int, log_t *)) GetProcAddress(dll, "ADL2_New_QueryPMLogData_Get");
    log = {};
    log.size = sizeof(log);
    return query && query(ctx, i, &log) == 0 && log.sensors[1].supported && log.sensors[23].supported;
  }

  card_t() {
    auto create = dll ? (int (*)(void *(__stdcall *) (int), int, void **)) GetProcAddress(dll, "ADL2_Main_Control_Create") : nullptr;
    if (create && create(alloc, 1, &ctx) == 0) {
      log_t log;
      for (int i = 0; i < 32 && index < 0; ++i) {
        if (read(i, log)) {
          index = i;
        }
      }
    }
  }
};

// ---------------------------------------------------------------------------------------------- compare

struct result_t {
  double fps = 0, delay = 0, delay_middle = 0, delay_99 = 0, gap_99 = 0, gap_middle = 0;
  double card_3d = 0, card_copy = 0, card_video = 0;  // milliseconds per picture
  double units = 0;  // finished pieces of the load per second
  double clock = 0, power = 0, hot = 0;
};

static bool pointer_shown = false;

static result_t session(bool direct, double seconds, card_t &card) {
  config::video.amd.amd_direct_convert = direct;
  display_cursor = pointer_shown;
  auto packets = mail::man->queue<video::packet_t>(mail::video_packets);
  auto mail = std::make_shared<safe::mail_raw_t>();
  std::thread thread([&] {
    video::capture(mail, client_config(), nullptr);
  });
  const auto warm = steady::now() + 1200ms;
  while (steady::now() < warm) {
    packets->pop(20ms);
  }

  result_t r;
  std::vector<double> delay, gaps;
  steady::time_point last {};
  int samples = 0;
  auto next_sample = steady::now();
  const auto gpu0 = gpu_time();
  // Reading Windows' counters holds up everything for up to half a second. The pictures that waited in the meantime
  // belong to the card time, but not to the rate, the gaps and the delay.
  double before = 0;
  for (const auto end = steady::now() + 500ms; steady::now() < end;) {
    if (packets->pop(5ms)) {
      before += 1;
    }
  }
  const auto units0 = shared()->units;
  const auto t0 = steady::now();
  while (steady::now() - t0 < std::chrono::duration<double>(seconds)) {
    auto packet = packets->pop(20ms);
    const auto now = steady::now();
    if (packet) {
      if (packet->frame_timestamp) {
        delay.push_back(std::chrono::duration<double, std::milli>(now - *packet->frame_timestamp).count());
      }
      if (last != steady::time_point {}) {
        gaps.push_back(std::chrono::duration<double, std::milli>(now - last).count());
      }
      last = now;
      r.fps += 1;
    }
    if (now >= next_sample && card.index >= 0) {
      card_t::log_t log;
      if (card.read(card.index, log)) {
        r.clock += log.sensors[1].value;
        r.power += log.sensors[23].value;
        r.hot = std::max(r.hot, (double) log.sensors[27].value);
        samples += 1;
        if (log.sensors[23].value > 200 || log.sensors[27].value > 88) {
          printf("too much power or heat, stopping the load\n");
          shared()->stop = 1;
        }
      }
      next_sample += 100ms;
    }
  }
  const auto t1 = steady::now();
  const auto units1 = shared()->units;
  auto gpu1 = gpu_time();
  mail->event<bool>(mail::shutdown)->raise(true);
  thread.join();
  while (packets->pop(0ms)) {
  }

  const auto secs = std::chrono::duration<double>(t1 - t0).count();
  const auto n = std::max(1.0, before + r.fps);
  for (auto &[key, ms] : gpu1) {
    auto old = gpu0.find(key);
    const auto used = (ms - (old == gpu0.end() ? 0 : old->second)) / n;
    (key.rfind("3D", 0) == 0 ? r.card_3d : key.rfind("Copy", 0) == 0 ? r.card_copy : r.card_video) += used;
  }
  r.fps = gaps.empty() ? 0 : 1000.0 * gaps.size() / std::accumulate(gaps.begin(), gaps.end(), 0.0);
  r.units = (units1 - units0) / secs;
  if (samples) {
    r.clock /= samples;
    r.power /= samples;
  }
  if (!delay.empty()) {
    std::sort(delay.begin(), delay.end());
    r.delay = std::accumulate(delay.begin(), delay.end(), 0.0) / delay.size();
    r.delay_middle = delay[delay.size() / 2];
    r.delay_99 = delay[delay.size() * 99 / 100];
  }
  if (!gaps.empty()) {
    std::sort(gaps.begin(), gaps.end());
    r.gap_99 = gaps[gaps.size() * 99 / 100];
    r.gap_middle = gaps[gaps.size() / 2];
  }
  return r;
}

static int compare_ways(int rounds, double seconds) {
  card_t card;
  shared()->stop = 0;
  std::vector<result_t> all[2];
  std::string table = "way  pictures/s  delay avg  middle  99%   gap 99%  3D ms    copy ms  video ms  load/s   MHz   W    C\n";
  char line[250];
  auto row = [&](const char *name, const result_t &r) {
    snprintf(line, sizeof(line), "%-4s %9.1f  %9.2f  %6.2f %5.1f  %6.1f   %.4f   %.4f   %7.2f  %7.1f  %5.0f  %3.0f  %3.0f\n", name, r.fps, r.delay, r.delay_middle, r.delay_99, r.gap_99, r.card_3d, r.card_copy, r.card_video, r.units, r.clock, r.power, r.hot);
    table += line;
  };
  session(false, 0.5, card);  // does not count, the first session of a program is slow at the start
  for (int i = 0; i < rounds; ++i) {
    // old new new old, so that slow changes hit both alike
    for (bool direct : {false, true, true, false}) {
      all[direct].push_back(session(direct, seconds, card));
      row(direct ? "new" : "old", all[direct].back());
    }
  }
  shared()->stop = 1;
  auto mean = [](const std::vector<result_t> &v) {
    result_t m;
    for (auto &r : v) {
      for (auto field : {&result_t::fps, &result_t::delay, &result_t::delay_middle, &result_t::delay_99, &result_t::gap_99, &result_t::card_3d, &result_t::card_copy, &result_t::card_video, &result_t::units, &result_t::clock, &result_t::power, &result_t::hot}) {
        m.*field += r.*field / v.size();
      }
    }
    return m;
  };
  table += "average\n";
  row("old", mean(all[0]));
  row("new", mean(all[1]));
  printf("\nREPORT\n%s", table.c_str());
  return 0;
}

// ---------------------------------------------------------------------------------------------- rates

// How many pictures per second get through: Sunshine as installed (copy + statistics) against the lighter one, in turns
static int rates(double seconds, const std::string &list, const std::string &versions) {
  card_t card;
  shared()->stop = 0;
  std::string table = "new/s  version     out/s   gap mid   99%   delay avg  middle   99%   3D ms   video ms  load/s  MHz   W\n";
  char line[250];
  if (!set_statistics(true)) {
    printf("name of the statistics not found\n");
    return 1;
  }
  session(false, 0.3, card);  // does not count, the first session of a program is slow at the start
  // 0 as installed, 1 the lighter one, 2 the lighter one with both video units
  static const char *names[] = {"installed", "lighter", "two units"};
  size_t first = 0;
  for (size_t at = 0; at < list.size();) {
    const int rate = std::stoi(list.substr(at));
    at = list.find(',', at) == std::string::npos ? list.size() : list.find(',', at) + 1;
    shared()->fps = rate;
    film_rate = film ? rate : 0;
    for (size_t i = 0; i < versions.size(); ++i) {
      const int version = versions[(first + i) % versions.size()] - '0';
      set_statistics(!version);
      config::video.amd.amd_two_units = version == 2;
      auto r = session(version > 0, seconds, card);
      snprintf(line, sizeof(line), "%5d  %-9s %7.1f  %8.2f %6.1f  %9.2f  %6.2f %6.1f  %.4f  %7.2f  %6.0f  %4.0f  %3.0f\n", rate, names[version], r.fps, r.gap_middle, r.gap_99, r.delay, r.delay_middle, r.delay_99, r.card_3d, r.card_video, r.units, r.clock, r.power);
      table += line;
    }
    first += 1;
  }
  set_statistics(false);
  shared()->fps = 0;
  shared()->stop = 1;
  printf("\nREPORT\n%s", table.c_str());
  return 0;
}

// ---------------------------------------------------------------------------------------------- parts

// Counts every call of every function of an object with a table of virtual functions
struct counter_t {
  volatile LONG64 count[200] {};
  void *original[200] {};
};

static void count_calls(void *object, int functions, counter_t &c) {
  auto table = *(void ***) object;
  auto code = (unsigned char *) VirtualAlloc(nullptr, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
  // The counters have to be near the code, so they are kept in the same block
  auto counts = (LONG64 *) (code + 32768);
  auto originals = (void **) (code + 40960);
  for (int i = 0; i < functions; ++i) {
    auto at = code + i * 16;
    originals[i] = table[i];
    at[0] = 0xF0, at[1] = 0x48, at[2] = 0xFF, at[3] = 0x05;  // lock inc qword [rip + x]
    *(int *) (at + 4) = (int) ((unsigned char *) &counts[i] - (at + 8));
    at[8] = 0xFF, at[9] = 0x25;  // jmp [rip + x]
    *(int *) (at + 10) = (int) ((unsigned char *) &originals[i] - (at + 14));
  }
  DWORD old;
  VirtualProtect(table, functions * sizeof(void *), PAGE_READWRITE, &old);
  for (int i = 0; i < functions; ++i) {
    table[i] = code + i * 16;
  }
  VirtualProtect(table, functions * sizeof(void *), old, &old);
  *(LONG64 **) &c.original[0] = counts;
}

static LONG64 *counts_of(counter_t &c) {
  return *(LONG64 **) &c.original[0];
}

static const char *context_function(int i) {
  static const char *names[] = {"QueryInterface", "AddRef", "Release", "GetDevice", "GetPrivateData", "SetPrivateData", "SetPrivateDataInterface", "VSSetConstantBuffers", "PSSetShaderResources", "PSSetShader", "PSSetSamplers", "VSSetShader", "DrawIndexed", "Draw", "Map", "Unmap", "PSSetConstantBuffers", "IASetInputLayout", "IASetVertexBuffers", "IASetIndexBuffer", "DrawIndexedInstanced", "DrawInstanced", "GSSetConstantBuffers", "GSSetShader", "IASetPrimitiveTopology", "VSSetShaderResources", "VSSetSamplers", "Begin", "End", "GetData", "SetPredication", "GSSetShaderResources", "GSSetSamplers", "OMSetRenderTargets", "OMSetRenderTargetsAndUAVs", "OMSetBlendState", "OMSetDepthStencilState", "SOSetTargets", "DrawAuto", "DrawIndexedInstancedIndirect", "DrawInstancedIndirect", "Dispatch", "DispatchIndirect", "RSSetState", "RSSetViewports", "RSSetScissorRects", "CopySubresourceRegion", "CopyResource", "UpdateSubresource", "CopyStructureCount", "ClearRenderTargetView"};
  return i < (int) (sizeof(names) / sizeof(*names)) ? names[i] : i == 111 ? "Flush" : nullptr;
}


// What each step costs the card: one captured picture, then the same step again and again at 64 per second
static int parts(double seconds) {
  card_t card;
  shared()->stop = 0;
  std::string table = "way  step                        times  3D ms    copy ms  video ms  MHz   W\n";
  char line[250];
  for (bool direct : {false, true, true, false}) {
    config::video.amd.amd_direct_convert = direct;
    display_cursor = false;
    const auto config = client_config();
    auto disp = platf::display(platf::mem_type_e::dxgi, "", config);
    auto dev = video::make_encode_device(*disp, video::amdvce, config);
    auto *av = dynamic_cast<platf::avcodec_encode_device_t *>(dev.get());
    auto session = video::make_encode_session(disp.get(), video::amdvce, config, disp->width, disp->height, std::move(dev));
    if (!session) {
      printf("no session\n");
      return 1;
    }
    std::vector<std::shared_ptr<platf::img_t>> pool(4);
    std::shared_ptr<platf::img_t> kept;
    bool cursor = false;
    const auto start = steady::now();
    auto pull = [&](std::shared_ptr<platf::img_t> &img_out) {
      for (auto &img : pool) {
        if (!img) {
          img = disp->alloc_img();
        }
        if (img.use_count() == 1) {
          img_out = img;
          return true;
        }
      }
      return false;
    };
    disp->capture(
      [&](std::shared_ptr<platf::img_t> &&img, bool frame_captured) {
        if (frame_captured && img) {
          session->convert(*img);
          kept = img;
          return false;
        }
        return steady::now() - start < 3s;
      },
      pull,
      &cursor
    );
    if (!kept) {
      printf("no picture\n");
      return 1;
    }

    auto packets = mail::man->queue<video::packet_t>(mail::video_packets);
    int64_t frame = 1;
    auto measure = [&](const char *name, auto step) {
      // Half a second to settle
      auto next = steady::now();
      auto run = [&](double secs) {
        int n = 0;
        const auto begin = steady::now();
        while (steady::now() - begin < std::chrono::duration<double>(secs)) {
          step();
          n += 1;
          next += 15625us;
          std::this_thread::sleep_until(next);
        }
        return n;
      };
      run(0.5);
      auto gpu0 = gpu_time();
      const int n = run(seconds);
      auto gpu1 = gpu_time();
      double used[3] {};
      for (auto &[key, ms] : gpu1) {
        used[key.rfind("3D", 0) == 0 ? 0 : key.rfind("Copy", 0) == 0 ? 1 : 2] += (ms - gpu0[key]) / n;
      }
      card_t::log_t log {};
      if (card.index >= 0) {
        card.read(card.index, log);
      }
      snprintf(line, sizeof(line), "%-4s %-26s %5d  %.4f   %.4f   %7.2f  %4d  %3d\n", direct ? "new" : "old", name, n, used[0], used[1], used[2], log.sensors[1].value, log.sensors[23].value);
      table += line;
    };
    measure("nothing", [] {
    });
    measure("convert() again", [&] {
      session->convert(*kept);
    });
    measure("encode the same again", [&] {
      video::encode(frame++, *session, packets, nullptr, std::nullopt);
      while (packets->pop(0ms)) {
      }
    });
    static counter_t calls;
    static bool counting = false;
    if (!counting) {
      Microsoft::WRL::ComPtr<ID3D11Device> d;
      Microsoft::WRL::ComPtr<ID3D11DeviceContext> c;
      ((ID3D11Texture2D *) av->frame->data[0])->GetDevice(&d);
      d->GetImmediateContext(&c);
      count_calls(c.Get(), 134, calls);
      counting = true;
    }
    for (int i = 0; i < 134; ++i) {
      counts_of(calls)[i] = 0;
    }
    for (int i = 0; i < 20; ++i) {
      video::encode(frame++, *session, packets, nullptr, std::nullopt);
      while (packets->pop(0ms)) {
      }
    }
    for (int i = 0; i < 134; ++i) {
      if (auto c = counts_of(calls)[i]) {
        auto name = context_function(i);
        snprintf(line, sizeof(line), "       %-26s %6.2f per encoded picture\n", name ? name : ("function " + std::to_string(i)).c_str(), c / 20.0);
        table += line;
      }
    }
    D3D11_TEXTURE2D_DESC used {};
    ((ID3D11Texture2D *) av->frame->data[0])->GetDesc(&used);
    snprintf(line, sizeof(line), "       texture: %ux%u, array %u, bind 0x%x, misc 0x%x\n", used.Width, used.Height, used.ArraySize, used.BindFlags, used.MiscFlags);
    table += line;
    int pictures = 0;
    measure("capture only", [&] {
      const auto begin = steady::now();
      std::shared_ptr<platf::img_t> last;
      disp->capture(
        [&](std::shared_ptr<platf::img_t> &&img, bool frame_captured) {
          pictures += frame_captured;
          return !frame_captured && steady::now() - begin < 14ms;
        },
        pull,
        &cursor
      );
    });
    snprintf(line, sizeof(line), "     (%d pictures captured)\n", pictures);
    table += line;
  }
  shared()->stop = 1;
  printf("\nREPORT\n%s", table.c_str());
  return 0;
}

// ---------------------------------------------------------------------------------------------- options

// Which of the encoder's options makes it use the part of the card that draws games?
// Encodes the same captured picture again and again, each time with one option left out.
static int options(double seconds) {
  shared()->stop = 0;
  config::video.amd.amd_direct_convert = false;
  std::string table;
  char line[250];
  const auto all = video::amdvce.hevc.common_options;
  std::vector<std::string> names {"nothing", "nothing, limited range", "nothing, SDR", "everything"};
  for (auto &o : all) {
    names.push_back(o.name);
  }
  for (auto &name : names) {
    auto &now = video::amdvce.hevc.common_options;
    now.clear();
    for (auto &o : all) {
      if (o.name != name && name != "everything") {
        now.push_back(o);
      }
    }
    auto config = client_config(name != "nothing, SDR");
    if (name == "nothing, limited range") {
      config.encoderCscMode = 0;
    }
    auto disp = platf::display(platf::mem_type_e::dxgi, "", config);
    auto dev = video::make_encode_device(*disp, video::amdvce, config);
    auto session = video::make_encode_session(disp.get(), video::amdvce, config, disp->width, disp->height, std::move(dev));
    if (!session) {
      table += "without " + name + ": no session\n";
      continue;
    }
    std::vector<std::shared_ptr<platf::img_t>> pool(4);
    bool cursor = false;
    int frames = 0;
    const auto start = steady::now();
    disp->capture(
      [&](std::shared_ptr<platf::img_t> &&img, bool frame_captured) {
        if (frame_captured && img) {
          session->convert(*img);
          frames += 1;
          return false;
        }
        return steady::now() - start < 3s;
      },
      [&](std::shared_ptr<platf::img_t> &img_out) {
        for (auto &img : pool) {
          if (!img) {
            img = disp->alloc_img();
          }
          if (img.use_count() == 1) {
            img_out = img;
            return true;
          }
        }
        return false;
      },
      &cursor
    );
    auto packets = mail::man->queue<video::packet_t>(mail::video_packets);
    int64_t frame = 1;
    size_t bytes = 0;
    auto next = steady::now();
    auto run = [&](double secs) {
      int n = 0;
      const auto begin = steady::now();
      while (steady::now() - begin < std::chrono::duration<double>(secs)) {
        video::encode(frame++, *session, packets, nullptr, std::nullopt);
        while (auto packet = packets->pop(0ms)) {
          bytes += packet->data_size();
        }
        n += 1;
        next += 15625us;
        std::this_thread::sleep_until(next);
      }
      return n;
    };
    run(0.3);
    auto gpu0 = gpu_time();
    const int n = run(seconds);
    auto gpu1 = gpu_time();
    double used[2] {};
    for (auto &[key, ms] : gpu1) {
      used[key.rfind("3D", 0) != 0] += (ms - gpu0[key]) / n;
    }
    snprintf(line, sizeof(line), "without %-26s 3D %.4f ms   video %6.2f ms   (%d pictures, %d captured)\n", name.c_str(), used[0], used[1], n, frames);
    table += line;
  }
  video::amdvce.hevc.common_options.clear();
  for (auto &o : all) {
    video::amdvce.hevc.common_options.push_back(o);
  }
  shared()->stop = 1;
  printf("\nREPORT\n%s", table.c_str());
  return 0;
}

// ---------------------------------------------------------------------------------------------- main

namespace platf::dxgi {
  int exact(const std::vector<std::string> &args);
}

int main(int argc, char *argv[]) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  std::vector<std::string> args(argv + 1, argv + argc);
  std::string versions = "012";
  bool two_units = false;
  if (!args.empty() && args[0] != "exact" && args[0] != "last" && args[0] != "leak" && args[0] != "pipe") {
    std::erase_if(args, [&](const std::string &a) {
      const auto value = a.substr(a.find('=') + 1);
      if (a.rfind("fps=", 0) == 0) {
        client_fps = std::stoi(value);
      } else if (a.rfind("rate=", 0) == 0) {
        client_rate = std::stoi(value);
      } else if (a.rfind("slices=", 0) == 0) {
        client_slices = std::stoi(value);
      } else if (a.rfind("refs=", 0) == 0) {
        client_refs = std::stoi(value);
      } else if (a.rfind("other=", 0) == 0) {
        other_fps = std::stoi(value);
      } else if (a.rfind("split=", 0) == 0) {
        split_for = std::stoi(value);
      } else if (a.rfind("units=", 0) == 0) {
        two_units = two_units_wanted = value == "2";
      } else if (a.rfind("pointer=", 0) == 0) {
        pointer_shown = value == "1";
      } else if (a.rfind("failcreate=", 0) == 0) {
        fail_create = std::stoi(value);
      } else if (a.rfind("failat=", 0) == 0) {
        fail_encode = std::stoi(value);
      } else if (a.rfind("loseat=", 0) == 0) {
        lose_device = std::stoi(value);
      } else if (a.rfind("film=", 0) == 0) {
        film = std::stoi(value);
      } else if (a.rfind("filmpic=", 0) == 0) {
        film_picture = std::stoi(value);
      } else if (a.rfind("filmdx=", 0) == 0) {
        film_dx = std::stoi(value);
      } else if (a.rfind("filmdy=", 0) == 0) {
        film_dy = std::stoi(value);
      } else if (a.rfind("versions=", 0) == 0) {
        versions = value;
      } else {
        return false;
      }
      return true;
    });
  }
  if (args.empty()) {
    printf("see the top of bench.cpp\n");
    return 1;
  }
  if (args[0] == "tick") {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    return tick(std::stoi(args.at(1)), std::stoi(args.at(2)));
  }

  if (args[0] == "load") {
    timeBeginPeriod(1);
    return load(std::stoi(args.at(1)), std::stoi(args.at(2)));
  }

  mail::man = std::make_shared<safe::mail_raw_t>();
  auto log_guard = logging::init(2, "bench.log");
  task_pool.start(1);
  auto platf_guard = platf::init();
  if (!platf_guard) {
    printf("platf::init failed\n");
    return 1;
  }
  // What all measurements were made with: AMD's encoder, the preset "quality", and at most 3,000,000 bits per picture
  config::video.encoder = "amdvce";
  config::video.amd.amd_quality_hevc = 0;  // "quality"
  config::video.amd.amd_max_au_size = 3000000;
  config::video.amd.amd_two_units = two_units;
  if (video::probe_encoders()) {
    printf("no encoder\n");
    return 1;
  }

  // Like Sunshine at the start of a stream (platf::streaming_will_start): finest timer, high priority
  auto set_timer = (LONG (WINAPI *)(ULONG, BOOLEAN, PULONG)) GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetTimerResolution");
  ULONG timer = 0;
  if (!set_timer || set_timer(5000, TRUE, &timer) < 0) {
    timeBeginPeriod(1);
  }
  SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);

  film_rate = film > 1 ? film : 0;
  int result = 1;
  if (args[0] == "exact" || args[0] == "last" || args[0] == "leak" || args[0] == "pipe") {
    result = platf::dxgi::exact(args);
  } else if (args[0] == "compare") {
    result = compare_ways(std::stoi(args.at(1)), std::stod(args.at(2)));
  } else if (args[0] == "rates") {
    result = rates(std::stod(args.at(1)), args.at(2), versions);
  } else if (args[0] == "options") {
    result = options(std::stod(args.at(1)));
  } else if (args[0] == "parts") {
    result = parts(std::stod(args.at(1)));
  } else if (args[0] == "equal") {
    result = equal(args.size() > 1 ? std::stoi(args[1]) : 0);
  } else if (args[0] == "stream") {
    options_t o;
    std::string file;
    for (size_t i = 3; i < args.size(); ++i) {
      if (args[i] == "cursor") {
        o.cursor = true;
      } else if (args[i] == "two") {
        o.two = true;
      } else if (args[i] == "reinit") {
        o.reinit = true;
      } else if (args[i] == "sdr") {
        o.sdr = true;
      } else if (args[i] == "nopointer") {
        o.nopointer = true;
      } else {
        file = args[i];
      }
    }
    result = stream(args.at(1) == "1", std::stoi(args.at(2)), file, o);
  } else if (args[0] == "reconnect") {
    result = reconnect(args.at(1) == "1", std::stoi(args.at(2)));
  }

  platf_guard.reset();
  task_pool.stop();
  task_pool.join();
  return result;
}
