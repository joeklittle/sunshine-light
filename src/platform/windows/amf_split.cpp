/**
 * @file src/platform/windows/amf_split.cpp
 * @brief HEVC encoder for AMD cards with two video units, which encodes one half of every picture in each unit.
 */
// standard includes
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string_view>
#include <thread>

// platform includes
#include <AMF/components/ColorSpace.h>
#include <AMF/components/VideoEncoderHEVC.h>
#include <AMF/core/Factory.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <wrl/client.h>

extern "C" {
#include <libavcodec/avcodec.h>

  // From libavutil/hwcontext_amf.h, which only works in C
  AMF_VIDEO_CONVERTER_COLOR_PROFILE_ENUM av_amf_get_color_profile(AVColorRange color_range, AVColorSpace color_space);
  int av_amf_extract_hdr_metadata(const AVFrame *frame, AMFHDRMetadata *metadata);
}

// local includes
#include "amf_split.h"
#include "src/config.h"
#include "src/logging.h"

namespace platf::dxgi {
  using namespace std::literals;
  using Microsoft::WRL::ComPtr;

  namespace {
    using bytes_t = std::vector<std::uint8_t>;
    using encoder_t = amf_split_encoder_t;
    using layout_t = encoder_t::layout_t;

    constexpr int rows = (encoder_t::height + encoder_t::row - 1) / encoder_t::row;  ///< Rows of the whole picture.
    constexpr int blocks = encoder_t::width / encoder_t::row;  ///< Blocks per row.
    constexpr int address_bits = 11;  ///< Size of the slice addresses.

    // The encoder's own memory: blocks of 8x8 values of brightness or 8x8 pairs of colour values, 12 bits per value, one
    // row of blocks after the other. It has room for 16 bits per value, so there is a gap between brightness and colour.
    constexpr UINT memory_row = encoder_t::width / 8 * 96;  ///< Bytes of 8 lines, either brightness or colour.

    /**
     * @brief Get the first line that the lower part sends.
     *
     * @param layout The layout.
     * @return Line of the picture.
     */
    constexpr int seam(const layout_t &layout) {
      return layout.parts[1].keep_first * encoder_t::row;
    }

    /**
     * @brief Get the size of the brightness of one reference picture in the encoder's memory.
     *
     * @param layout The layout.
     * @param part Index of the part.
     * @return Size in bytes.
     */
    constexpr UINT brightness_size(const layout_t &layout, int part) {
      return encoder_t::width * 2 * layout.lines(part);
    }

    /**
     * @brief Get the size of one reference picture in the encoder's memory.
     *
     * @param layout The layout.
     * @param part Index of the part.
     * @return Size in bytes.
     */
    constexpr UINT memory_size(const layout_t &layout, int part) {
      return brightness_size(layout, part) * 3 / 2;
    }

    /**
     * @brief Get the position of a line in the encoder's memory.
     *
     * @param layout The layout.
     * @param part Index of the part.
     * @param slot Reference picture, 0 or 1.
     * @param line Line of the whole picture, a multiple of 16.
     * @param colour Whether the colour of that line is wanted instead of the brightness.
     * @return Position in bytes.
     */
    constexpr UINT memory_position(const layout_t &layout, int part, int slot, int line, bool colour) {
      const int inside = line - layout.top(part);
      return slot * memory_size(layout, part) + (colour ? brightness_size(layout, part) + inside / 16 * memory_row : inside / 8 * memory_row);
    }

    /**
     * @brief Get the size of the slices. AMD's encoder makes all of them equal, only the last one can be smaller.
     *
     * @param part The part.
     * @return Number of blocks.
     */
    constexpr int slice_blocks(const amf_part_t &part) {
      return (part.rows * blocks + part.slices - 1) / part.slices;
    }

    /**
     * @brief Get the number of slices of the joined picture.
     *
     * @param layout The layout.
     * @return Number of slices.
     */
    constexpr int sent_slices(const layout_t &layout) {
      int sum = 0;
      for (const auto &part : layout.parts) {
        sum += (part.keep_rows * blocks + slice_blocks(part) - 1) / slice_blocks(part);
      }
      return sum;
    }

    /**
     * @brief Check that the slices of both parts meet at the seam, that there are enough lines beyond it to exchange and
     * that all slice addresses need the same number of bits.
     *
     * @param layout The layout.
     * @return Whether it can be used.
     */
    constexpr bool usable(const layout_t &layout) {
      const auto &upper = layout.parts[0];
      const auto &lower = layout.parts[1];
      return upper.first == 0 && upper.keep_first == 0 && lower.first + lower.rows == rows &&
             upper.keep_rows == lower.keep_first && lower.keep_first + lower.keep_rows == rows &&
             upper.keep_rows * blocks % slice_blocks(upper) == 0 &&
             (lower.keep_first - lower.first) * blocks % slice_blocks(lower) == 0 &&
             upper.rows * blocks > 1 << (address_bits - 1) && lower.rows * blocks > 1 << (address_bits - 1) &&
             layout.strip >= encoder_t::row && layout.strip % encoder_t::row == 0 &&
             layout.top(1) + layout.strip <= seam(layout) && seam(layout) + layout.strip <= layout.lines(0) &&
             layout.lines(0) != layout.lines(1);  // the units' memory is told apart by its size
    }

    static_assert(std::ranges::all_of(encoder_t::layouts, usable));
    static_assert(std::ranges::is_sorted(encoder_t::layouts, {}, &layout_t::fps));
    static_assert(rows * blocks <= 1 << address_bits);

    /**
     * @brief Reads HEVC headers bit by bit. Reading beyond the end returns zeros and is noticed.
     */
    struct reader_t {
      const std::uint8_t *data;  ///< Data of the header.
      int size;  ///< Size in bits.
      int at = 0;  ///< Position in bits.

      bool ok() const {
        return at <= size;
      }

      unsigned bit() {
        const unsigned value = at < size ? data[at >> 3] >> (7 - (at & 7)) & 1 : 0;
        at += 1;
        return value;
      }

      unsigned bits(int count) {
        unsigned value = 0;
        while (count--) {
          value = value << 1 | bit();
        }
        return value;
      }

      unsigned ue() {
        int zeros = 0;
        while (zeros < 32 && at < size && !bit()) {
          zeros += 1;
        }
        return zeros < 32 ? (1u << zeros) - 1 + bits(zeros) : 0;
      }

      int se() {
        const auto value = ue();
        return value & 1 ? (int) ((value + 1) / 2) : -(int) (value / 2);
      }
    };

    /**
     * @brief One unit of an HEVC stream, without start code.
     */
    struct nal_t {
      const std::uint8_t *data;  ///< First byte.
      std::size_t size;  ///< Size in bytes.

      int type() const {
        return data[0] >> 1 & 63;
      }
    };

    std::vector<nal_t> find_nals(const bytes_t &stream) {
      std::vector<nal_t> nals;
      const auto data = stream.data();
      const auto size = stream.size();
      const auto finish = [&](std::size_t end) {
        if (!nals.empty()) {
          auto &nal = nals.back();
          while (end && !data[end - 1]) {
            end -= 1;
          }
          nal.size = data + end > nal.data ? data + end - nal.data : 0;
        }
      };

      for (std::size_t i = 0; i + 3 < size;) {
        if (data[i + 2] > 1) {
          i += 3;
        } else if (data[i + 2] == 0) {
          i += 1;
        } else {
          if (!data[i] && !data[i + 1]) {
            finish(i);
            nals.push_back({data + i + 3, 0});
          }
          i += 3;
        }
      }
      finish(size);
      std::erase_if(nals, [](const nal_t &nal) {
        return nal.size < 3;
      });
      return nals;
    }

    void append(bytes_t &stream, const std::uint8_t *data, std::size_t size) {
      static constexpr std::uint8_t start_code[] {0, 0, 0, 1};
      stream.insert(stream.end(), std::begin(start_code), std::end(start_code));
      stream.insert(stream.end(), data, data + size);
    }

    bytes_t without_emulation_prevention(const nal_t &nal) {
      bytes_t result;
      int zeros = 0;
      for (std::size_t i = 0; i < nal.size; ++i) {
        if (zeros >= 2 && nal.data[i] == 3) {
          zeros = 0;
          continue;
        }
        zeros = nal.data[i] ? 0 : zeros + 1;
        result.push_back(nal.data[i]);
      }
      return result;
    }

    bytes_t with_emulation_prevention(const bytes_t &data) {
      bytes_t result;
      int zeros = 0;
      for (auto value : data) {
        if (zeros >= 2 && value <= 3) {
          result.push_back(3);
          zeros = 0;
        }
        zeros = value ? 0 : zeros + 1;
        result.push_back(value);
      }
      return result;
    }

    /**
     * @brief Check the parameters of the stream and change the height from the part's to the picture's.
     *
     * @param nal Sequence parameter set of a part.
     * @param lines Height of the part.
     * @return The changed parameter set, empty if the parts can't be joined with these parameters.
     */
    bytes_t join_sps(const nal_t &nal, int lines) {
      const auto sps = without_emulation_prevention(nal);
      const int size = (int) sps.size() * 8;
      reader_t in {sps.data(), size};

      in.bits(16 + 4);  // header, video parameter set
      if (in.bits(3)) {  // sub-layers
        return {};
      }
      in.bits(1 + 88 + 8);  // profile and level
      if (in.ue() != 0 || in.ue() != 1 || in.ue() != encoder_t::width) {  // id, chroma format, width
        return {};
      }
      const int before_height = in.at;
      if ((int) in.ue() != lines || in.bit()) {  // height, conformance window
        return {};
      }
      const int after_height = in.at;
      if (in.ue() != 2 || in.ue() != 2 || in.ue() != 0) {  // bits of brightness and colour, bits of the picture number
        return {};
      }
      in.bit();
      const auto pictures = in.ue();
      const auto reordered = in.ue();
      in.ue();
      if (pictures != 1 || reordered != 0) {
        return {};
      }
      if (in.ue() != 0 || in.ue() != 3) {  // smallest block 8x8, largest 64x64
        return {};
      }
      in.ue(), in.ue(), in.ue(), in.ue();
      if (in.bit()) {  // scaling lists
        return {};
      }
      in.bit();
      const bool sao = in.bit();
      if (!sao || in.bit()) {  // sample adaptive offset, PCM blocks
        return {};
      }
      if (in.ue() != 1 || in.ue() != 1 || in.ue() != 0 || in.ue() != 0 || !in.bit()) {  // only the picture before is a reference
        return {};
      }
      if (in.bit() || in.bit()) {  // long-term references, motion taken over from the picture before
        return {};
      }
      if (!in.ok()) {
        return {};
      }

      int end = size - 1;  // the stop bit
      while (end > in.at && !(sps[end >> 3] >> (7 - (end & 7)) & 1)) {
        end -= 1;
      }

      bytes_t result;
      int count = 0;
      const auto put = [&](unsigned bit) {
        if (!(count & 7)) {
          result.push_back(0);
        }
        result.back() |= bit << (7 - (count & 7));
        count += 1;
      };
      const auto copy = [&](int from, int to) {
        reader_t bits {sps.data(), size, from};
        while (bits.at < to) {
          put(bits.bit());
        }
      };

      copy(0, before_height);
      constexpr unsigned coded_height = encoder_t::height + 1;
      constexpr int length = std::bit_width(coded_height);
      for (int i = 0; i < length - 1; ++i) {
        put(0);
      }
      for (int i = length - 1; i >= 0; --i) {
        put(coded_height >> i & 1);
      }
      put(0);
      copy(after_height, end + 1);
      return with_emulation_prevention(result);
    }

    /**
     * @brief Check that the slices don't depend on each other and that their headers look as expected.
     *
     * @param nal Picture parameter set.
     * @return Whether the parts can be joined with these parameters.
     */
    bool check_pps(const nal_t &nal) {
      const auto pps = without_emulation_prevention(nal);
      reader_t in {pps.data(), (int) pps.size() * 8, 16};
      if (in.ue() != 0 || in.ue() != 0) {  // ids
        return false;
      }
      if (!in.bit()) {  // read_slice() expects every slice to tell whether it depends on the one before
        return false;
      }
      if (in.bits(4)) {  // additional things in the slice headers
        return false;
      }
      in.bit();
      if (!in.bit() || in.ue() != 0) {  // CABAC initialization can be chosen, one reference
        return false;
      }
      in.ue();
      if (in.se() != 0) {  // initial quantization
        return false;
      }
      in.bits(2);
      if (in.bit()) {
        in.ue();
      }
      in.se(), in.se();
      if (in.bits(3)) {  // colour quantization in the slice headers, weighted prediction
        return false;
      }
      in.bit();
      if (in.bits(3)) {  // tiles, wavefronts, filters across slices
        return false;
      }
      if (in.bit() && in.bit()) {  // deblocking can be changed in the slice headers
        return false;
      }
      return in.ok();
    }

    /**
     * @brief The beginning of a slice header.
     */
    struct slice_t {
      bool valid = false;  ///< Whether everything was as expected.
      bool first = false;  ///< Whether it is the first slice of the picture.
      bool idr = false;  ///< Whether it belongs to an IDR picture.
      int address_at = 0;  ///< Position of the address in bits, if it isn't the first slice.
      int address = 0;  ///< Number of the first block.
      int type = 0;  ///< Slice type.
      int picture = 0;  ///< Last bits of the picture number.
      int quantization = 0;  ///< Quantization parameter.
    };

    slice_t read_slice(const nal_t &nal) {
      const nal_t head {nal.data, std::min<std::size_t>(nal.size, 24)};  // more than enough for the values below
      const auto data = without_emulation_prevention(head);
      reader_t in {data.data(), (int) data.size() * 8, 16};

      slice_t slice;
      const int type = nal.type();
      slice.idr = type == 19 || type == 20;
      if (!slice.idr && type > 1) {
        return slice;
      }
      slice.first = in.bit();
      if (slice.idr) {
        in.bit();
      }
      if (in.ue() != 0) {  // picture parameter set
        return slice;
      }
      if (!slice.first) {
        if (in.bit()) {  // dependent slice
          return slice;
        }
        slice.address_at = in.at;
        slice.address = in.bits(address_bits);
      }
      slice.type = in.ue();
      if (!slice.idr) {
        slice.picture = in.bits(4);
        if (!in.bit()) {  // reference pictures as in the sequence parameter set
          return slice;
        }
      }
      in.bits(2);  // sample adaptive offset
      if (slice.type == 1) {
        if (in.bit()) {
          in.ue();
        }
        in.bit();
        in.ue();
      } else if (slice.type != 2) {
        return slice;
      }
      slice.quantization = 26 + in.se();

      // The address gets changed in the stream itself, so there must not be any emulation prevention up to there
      const std::size_t changeable = (slice.address_at + address_bits + 7) / 8;
      slice.valid = in.ok() && changeable <= data.size() && std::equal(data.begin(), data.begin() + changeable, head.data) &&
                    slice.quantization >= -12 && slice.quantization <= 51;
      return slice;
    }

    /**
     * @brief Notices the buffers that are created on a device.
     *
     * AMD's encoders keep their reference pictures in ordinary buffers of the device they get, but don't tell which.
     * As long as this object exists, the device uses a copy of its function table with another CreateBuffer. Only this
     * one device object is concerned, no code gets changed. The buffers with the size of the reference pictures are made
     * shareable, so that Direct3D 12 can open them.
     */
    class buffer_watch_t {
    public:
      /**
       * @brief Start to watch.
       *
       * @param device The device.
       * @param wanted_sizes Sizes of the buffers that are looked for, in bytes.
       */
      buffer_watch_t(ID3D11Device *device, const std::array<UINT, 2> &wanted_sizes):
          lock {usage},
          device {device},
          original {*(void ***) device} {
        MEMORY_BASIC_INFORMATION info {};
        VirtualQuery(original, &info, sizeof(info));
        const auto end = (std::uint8_t *) info.BaseAddress + info.RegionSize;
        const auto available = std::min<std::size_t>((end - (std::uint8_t *) (original - before)) / sizeof(void *), table.size());

        std::lock_guard found_lock {found_mutex};
        found.clear();
        sizes = wanted_sizes;
        table.fill(nullptr);
        std::memcpy(table.data(), original - before, available * sizeof(void *));
        create = (create_t) original[create_buffer_index];
        table[before + create_buffer_index] = (void *) &create_buffer;
        InterlockedExchangePointer((void **) device, table.data() + before);
      }

      ~buffer_watch_t() {
        InterlockedExchangePointer((void **) device, original);
        std::lock_guard found_lock {found_mutex};
        found.clear();
      }

      buffer_watch_t(const buffer_watch_t &) = delete;
      buffer_watch_t &operator=(const buffer_watch_t &) = delete;

      /**
       * @brief Find a buffer by its size.
       *
       * @param size Size in bytes.
       * @return The buffer, or null if there isn't exactly one.
       */
      ComPtr<ID3D11Buffer> find(UINT size) const {
        std::lock_guard found_lock {found_mutex};
        ComPtr<ID3D11Buffer> result;
        for (auto &buffer : found) {
          D3D11_BUFFER_DESC desc;
          buffer->GetDesc(&desc);
          if (desc.ByteWidth == size) {
            if (result) {
              return nullptr;
            }
            result = buffer;
          }
        }
        return result;
      }

    private:
      using create_t = HRESULT(STDMETHODCALLTYPE *)(ID3D11Device *, const D3D11_BUFFER_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Buffer **);

      static HRESULT STDMETHODCALLTYPE create_buffer(ID3D11Device *device, const D3D11_BUFFER_DESC *desc, const D3D11_SUBRESOURCE_DATA *data, ID3D11Buffer **buffer) {
        if (desc && buffer && (desc->ByteWidth == sizes[0] || desc->ByteWidth == sizes[1])) {
          auto shared_desc = *desc;
          shared_desc.MiscFlags |= D3D11_RESOURCE_MISC_SHARED;
          if (SUCCEEDED(create(device, &shared_desc, data, buffer))) {
            std::lock_guard found_lock {found_mutex};
            found.emplace_back(*buffer);
            return S_OK;
          }
        }
        return create(device, desc, data, buffer);
      }

      static constexpr int before = 2;  // entries in front of the table that belong to it
      static constexpr int create_buffer_index = 3;

      // These outlive the object, because a call could still be on its way
      static inline std::mutex usage;
      static inline std::mutex found_mutex;
      static inline std::vector<ComPtr<ID3D11Buffer>> found;
      static inline std::array<UINT, 2> sizes;
      static inline std::array<void *, 600> table;
      static inline create_t create;

      std::lock_guard<std::mutex> lock;
      ID3D11Device *device;
      void **original;
    };

    bool failed(AMF_RESULT result, std::string_view what) {
      if (result != AMF_OK) {
        BOOST_LOG(warning) << "Two video units: "sv << what << " failed ["sv << (int) result << ']';
        return true;
      }
      return false;
    }

    bool failed(HRESULT status, std::string_view what) {
      if (FAILED(status)) {
        BOOST_LOG(warning) << "Two video units: "sv << what << " failed [0x"sv << std::hex << (unsigned) status << std::dec << ']';
        return true;
      }
      return false;
    }

    /**
     * @brief Replaces the lines beyond the seam in both reference pictures by what the other unit made of them.
     *
     * Direct3D 11 would copy them in the queue for drawing. Even with the highest priority they have to wait there until
     * the card has finished the current piece of a game's work, which often takes several milliseconds. Direct3D 12 gives
     * access to the card's units for copies, which don't depend on that.
     */
    class exchanger_t {
    public:
      /**
       * @brief Prepare the copies.
       *
       * @param d3d11_device Device of the encoders.
       * @param memory The reference pictures of both parts.
       * @param layout The layout.
       * @return True on success.
       */
      bool init(ID3D11Device *d3d11_device, const std::array<ID3D11Buffer *, 2> &memory, const layout_t &layout) {
        ComPtr<IDXGIDevice> dxgi_device;
        ComPtr<IDXGIAdapter> adapter;
        if (failed(d3d11_device->QueryInterface(IID_PPV_ARGS(&dxgi_device)), "getting IDXGIDevice"sv) ||
            failed(dxgi_device->GetAdapter(&adapter), "getting the card"sv) ||
            failed(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "creating a Direct3D 12 device"sv)) {
          return false;
        }

        for (int part = 0; part < 2; ++part) {
          ComPtr<IDXGIResource> resource;
          HANDLE handle = nullptr;  // Belongs to the buffer, it must not be closed
          if (failed(memory[part]->QueryInterface(IID_PPV_ARGS(&resource)), "getting IDXGIResource"sv) ||
              failed(resource->GetSharedHandle(&handle), "sharing the reference pictures"sv) ||
              failed(device->OpenSharedHandle(handle, IID_PPV_ARGS(&buffers[part])), "opening the reference pictures"sv)) {
            return false;
          }
        }

        constexpr auto type = D3D12_COMMAND_LIST_TYPE_COPY;
        const D3D12_COMMAND_QUEUE_DESC queue_desc {type, D3D12_COMMAND_QUEUE_PRIORITY_HIGH, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
        if (failed(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)), "creating a queue for copies"sv) ||
            failed(device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator)), "creating a command allocator"sv) ||
            failed(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "creating a fence"sv)) {
          return false;
        }
        for (int slot = 0; slot < 2; ++slot) {
          auto &list = lists[slot];
          if (failed(device->CreateCommandList(0, type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "creating a command list"sv)) {
            return false;
          }
          const auto copy = [&](int to, int from, int line) {
            for (const bool colour : {false, true}) {
              list->CopyBufferRegion(buffers[to].Get(), memory_position(layout, to, slot, line, colour), buffers[from].Get(), memory_position(layout, from, slot, line, colour), layout.strip / (colour ? 16 : 8) * memory_row);
            }
          };
          copy(0, 1, seam(layout));
          std::array<D3D12_RESOURCE_BARRIER, 2> swap {};
          for (int part = 0; part < 2; ++part) {
            swap[part].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            swap[part].Transition = {buffers[part].Get(), 0, part ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COPY_DEST, part ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE};
          }
          list->ResourceBarrier(swap.size(), swap.data());
          copy(1, 0, seam(layout) - layout.strip);
          if (failed(list->Close(), "recording the copies"sv)) {
            return false;
          }
        }
        return true;
      }

      /**
       * @brief Start the copies. The previous ones have to be finished.
       *
       * @param slot Reference picture, 0 or 1.
       * @return False if the card doesn't take them.
       */
      bool start(int slot) {
        ID3D12CommandList *const list = lists[slot].Get();
        queue->ExecuteCommandLists(1, &list);
        return !failed(queue->Signal(fence.Get(), ++started), "exchanging the reference pictures"sv);
      }

      /**
       * @brief Tell whether the copies are finished.
       */
      bool finished() const {
        return fence->GetCompletedValue() >= started;
      }

      /**
       * @brief Tell whether the device got lost. All copies count as finished then, although they aren't.
       */
      bool lost() const {
        return fence->GetCompletedValue() == UINT64_MAX;
      }

      /**
       * @brief Keep everything that the copies need until the program ends, because the card still hasn't finished them.
       */
      void abandon() {
        for (auto &buffer : buffers) {
          buffer.Detach();
        }
        for (auto &list : lists) {
          list.Detach();
        }
        allocator.Detach();
        queue.Detach();
        fence.Detach();
        device.Detach();
      }

    private:
      ComPtr<ID3D12Device> device;
      std::array<ComPtr<ID3D12Resource>, 2> buffers;
      ComPtr<ID3D12CommandQueue> queue;
      ComPtr<ID3D12CommandAllocator> allocator;
      std::array<ComPtr<ID3D12GraphicsCommandList>, 2> lists;  ///< The copies for each reference picture.
      ComPtr<ID3D12Fence> fence;
      UINT64 started = 0;
    };

    amf::AMFFactory *amf_factory() {
      static const auto factory = []() -> amf::AMFFactory * {
        const auto library = LoadLibraryExW(AMF_DLL_NAME, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto init = library ? (AMFInit_Fn) GetProcAddress(library, AMF_INIT_FUNCTION_NAME) : nullptr;
        amf::AMFFactory *result = nullptr;
        return init && init(AMF_FULL_VERSION, &result) == AMF_OK ? result : nullptr;
      }();
      return factory;
    }
  }  // namespace

  struct amf_split_encoder_t::impl_t {
    /**
     * @brief Encoder of one part.
     */
    struct unit_t {
      amf::AMFComponentPtr encoder;
      ComPtr<ID3D11Buffer> memory;  ///< The two reference pictures.
      bytes_t data;  ///< Result for the current picture.
      double share = 0;  ///< Part of the bits of the picture that this unit should get.
      double kept = 0;  ///< Part of this unit's data that gets sent, the rest belongs to rows of the other unit.
      double used_factor = 0;  ///< Factor between the settings for the whole picture and those that the encoder was told.
      long long changed = 0;  ///< Picture at which the encoder was told.
      double effort = 0;  ///< How many bits its part of the picture needs for a certain quality, compared with the other unit.
      std::size_t bytes = 0;  ///< Data of the current picture.
      std::size_t sent_bytes = 0;  ///< Data of the current picture that gets sent.
      double quantization = 0;  ///< Average of the slices that get sent.
    };

    ~impl_t() {
      // The card has to be finished with the memory before it goes away
      if (!wait_for_exchange()) {
        exchanger.abandon();
      }
      for (auto &unit : units) {
        if (unit.encoder) {
          unit.encoder->Terminate();
          unit.encoder = nullptr;
        }
      }
      if (context) {
        context->Terminate();
        context = nullptr;
      }
    }

    /**
     * @brief Get the factor between a setting for the whole picture and for a unit.
     *
     * A unit also encodes rows that aren't sent, so it gets more than its share.
     */
    double rate_factor(int part) const {
      return gain * units[part].share / units[part].kept;
    }

    bool create_encoder(int part) {
      auto &unit = units[part];
      const auto &amd = config::video.amd;
      if (failed(amf_factory()->CreateComponent(context, AMFVideoEncoder_HEVC, &unit.encoder), "creating an encoder"sv)) {
        return false;
      }

      amf::AMFCapsPtr caps;
      amf_int64 instances = 0;
      if (unit.encoder->GetCaps(&caps) != AMF_OK || caps->GetProperty(AMF_VIDEO_ENCODER_HEVC_CAP_NUM_OF_HW_INSTANCES, &instances) != AMF_OK || instances < 2) {
        BOOST_LOG(info) << "Two video units are needed to encode one picture in both, this card has "sv << instances;
        return false;
      }

      const auto &p = layout.parts[part];
      unit.share = (double) p.keep_rows / rows;
      unit.kept = (double) p.keep_rows / p.rows;
      const auto factor = unit.used_factor = rate_factor(part);

      // The same settings that FFmpeg makes for Sunshine, except for size, slices and rate
      const auto set = [&](const wchar_t *name, const auto &value) {
        return !failed(unit.encoder->SetProperty(name, value), "a setting of the encoder"sv);
      };
      const auto set_int = [&](const wchar_t *name, long long value) {
        return set(name, (amf_int64) value);
      };
      const auto set_optional = [&](const wchar_t *name, const std::optional<int> &value) {
        return !value || *value < 0 || set_int(name, *value);
      };
      const auto set_optional_flag = [&](const wchar_t *name, const std::optional<int> &value) {
        return !value || *value < 0 || set(name, *value != 0);
      };

      return set_optional(AMF_VIDEO_ENCODER_HEVC_USAGE, amd.amd_usage_hevc) &&
             set(AMF_VIDEO_ENCODER_HEVC_FRAMESIZE, AMFConstructSize(width, layout.lines(part))) &&
             set(AMF_VIDEO_ENCODER_HEVC_FRAMERATE, AMFConstructRate(framerate.num, framerate.den)) &&
             set_int(AMF_VIDEO_ENCODER_HEVC_PROFILE, AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN_10) &&
             (!level || set_int(AMF_VIDEO_ENCODER_HEVC_PROFILE_LEVEL, level)) &&
             set_optional(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET, amd.amd_quality_hevc) &&
             set_int(AMF_VIDEO_ENCODER_HEVC_MAX_NUM_REFRAMES, 1) &&
             set_int(AMF_VIDEO_ENCODER_HEVC_COLOR_BIT_DEPTH, AMF_COLOR_BIT_DEPTH_10) &&
             set_int(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PROFILE, av_amf_get_color_profile(color_range, color_matrix)) &&
             set(AMF_VIDEO_ENCODER_HEVC_OUTPUT_FULL_RANGE_COLOR, color_range == AVCOL_RANGE_JPEG) &&
             set_int(AMF_VIDEO_ENCODER_HEVC_OUTPUT_TRANSFER_CHARACTERISTIC, color_transfer) &&
             set_int(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PRIMARIES, color_primaries) &&
             set_int(AMF_VIDEO_ENCODER_HEVC_NUM_GOPS_PER_IDR, 1) &&
             set_int(AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, gop_size) &&
             set_int(AMF_VIDEO_ENCODER_HEVC_SLICES_PER_FRAME, p.slices) &&
             set(AMF_VIDEO_ENCODER_HEVC_DE_BLOCKING_FILTER_DISABLE, !deblocking) &&
             set_int(AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE, AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE_IDR_ALIGNED) &&
             set(AMF_VIDEO_ENCODER_HEVC_PREENCODE_ENABLE, false) &&
             set_optional(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD, amd.amd_rc_hevc) &&
             set_int(AMF_VIDEO_ENCODER_HEVC_VBV_BUFFER_SIZE, std::llround(buffer_size * factor)) &&
             set_optional_flag(AMF_VIDEO_ENCODER_HEVC_ENABLE_VBAQ, amd.amd_vbaq) &&
             set_optional_flag(AMF_VIDEO_ENCODER_HEVC_ENFORCE_HRD, amd.amd_enforce_hrd) &&
             set(AMF_VIDEO_ENCODER_HEVC_FILLER_DATA_ENABLE, false) &&
             set_int(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, std::llround(bit_rate * factor)) &&
             set_int(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, std::llround(max_rate * factor)) &&
             set(AMF_VIDEO_ENCODER_HEVC_LOWLATENCY_MODE, true) &&
             set_int(AMF_VIDEO_ENCODER_HEVC_QUERY_TIMEOUT, 1) &&
             set_int(AMF_VIDEO_ENCODER_HEVC_INSTANCE_INDEX, part) &&
             !failed(unit.encoder->Init(amf::AMF_SURFACE_P010, width, layout.lines(part)), "starting an encoder"sv) &&
             (!amd.amd_max_au_size || *amd.amd_max_au_size < 0 || set_int(AMF_VIDEO_ENCODER_HEVC_MAX_AU_SIZE, (long long) *amd.amd_max_au_size * p.rows / rows)) &&
             set(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_SKIP_FRAME_ENABLE, false);
    }

    bool init(ID3D11Device *d3d_device, const AVCodecContext &ctx) {
      device = d3d_device;
      device->GetImmediateContext(&device_ctx);
      framerate = ctx.framerate;
      layout = *std::ranges::find_if(layouts.begin(), layouts.end() - 1, [&](const layout_t &l) {
        return framerate.num <= (long long) l.fps * framerate.den;
      });
      // 5.1 or 5.2 if possible, otherwise AMD's default, as in Sunshine's options for FFmpeg
      const auto samples = double(width) * height * framerate.num / framerate.den;
      level = ctx.level > 0 ? ctx.level : samples <= 534773760 ? 153 : samples <= 1069547520 ? 156 : 0;
      bit_rate = ctx.bit_rate;
      max_rate = ctx.rc_max_rate ? ctx.rc_max_rate : ctx.bit_rate;
      buffer_size = ctx.rc_buffer_size;
      gop_size = ctx.gop_size;
      deblocking = ctx.flags & AV_CODEC_FLAG_LOOP_FILTER;
      color_range = ctx.color_range;
      color_matrix = ctx.colorspace;
      color_transfer = ctx.color_trc;
      color_primaries = ctx.color_primaries;

      // The encoders use the device from threads of their own
      ComPtr<ID3D11Multithread> multithread;
      if (failed(device_ctx.As(&multithread), "getting ID3D11Multithread"sv)) {
        return false;
      }
      multithread->SetMultithreadProtected(TRUE);

      if (!amf_factory() || failed(amf_factory()->CreateContext(&context), "creating a context"sv) || failed(context->InitDX11(device.Get(), amf::AMF_DX11_1), "using our device"sv)) {
        return false;
      }

      buffer_watch_t watch {device.Get(), {2 * memory_size(layout, 0), 2 * memory_size(layout, 1)}};
      return create_encoder(0) && create_encoder(1) && test(watch);
    }

    /**
     * @brief Encode a few test pictures and check that the reference pictures are where they are expected.
     */
    bool test(const buffer_watch_t &watch) {
      constexpr int size = 32;  // of the squares
      const int from = seam(layout) - layout.strip;
      const int count = 2 * layout.strip;

      // Different in every picture, but easy to encode
      const auto brightness = [](int picture, int x, int y) {
        const unsigned mix = (x / size * 73u ^ y / size * 151u ^ picture * 199u) * 2654435761u;
        return 128 + (int) (mix >> 24) * 3;
      };
      const auto colour = [&](int picture, int x, int y, int channel) {
        return 256 + brightness(picture + 7 + channel, x, y) / 2;
      };

      std::array<ComPtr<ID3D11Texture2D>, 2> input;
      std::array<ComPtr<ID3D11Buffer>, 2> copy;
      std::vector<std::uint16_t> pixels(std::size_t(width) * std::max(layout.lines(0), layout.lines(1)) * 3 / 2);
      bytes_t stream;
      for (int number = 0; number < 3; ++number) {
        for (int part = 0; part < 2; ++part) {
          static_assert(row % size == 0);
          const int top = layout.top(part);
          const int lines = layout.lines(part);
          for (int y = 0; y < lines * 3 / 2; ++y) {
            const auto line = &pixels[std::size_t(y) * width];
            const bool chroma = y >= lines;
            const int inside = chroma ? (y - lines) * 2 : y;
            if (inside % size) {
              std::copy_n(line - width, width, line);
              continue;
            }
            for (int x = 0; x < width; ++x) {
              line[x] = (chroma ? colour(number, x & ~1, inside + top, x & 1) : brightness(number, x, inside + top)) << 6;
            }
          }
          D3D11_TEXTURE2D_DESC desc {(UINT) width, (UINT) lines, 1, 1, DXGI_FORMAT_P010, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, D3D11_RESOURCE_MISC_SHARED};
          D3D11_SUBRESOURCE_DATA data {pixels.data(), (UINT) width * 2, 0};
          if (failed(device->CreateTexture2D(&desc, &data, &input[part]), "creating a test picture"sv)) {
            return false;
          }
        }

        bool idr = false;
        if (!run({input[0].Get(), input[1].Get()}, false)) {
          return false;
        }
        if (!number) {
          for (int part = 0; part < 2; ++part) {
            units[part].memory = watch.find(2 * memory_size(layout, part));
            if (!units[part].memory) {
              BOOST_LOG(warning) << "Two video units: the reference pictures of the encoder weren't found"sv;
              return false;
            }
          }
          if (!exchanger.init(device.Get(), {units[0].memory.Get(), units[1].memory.Get()}, layout)) {
            return false;
          }
        }
        if (!exchange() || !wait_for_exchange()) {
          return false;
        }
        if (!join(idr, stream) || idr != !number) {
          BOOST_LOG(warning) << "Two video units: the encoder's data can't be joined"sv;
          return false;
        }

        // Both units must now know the same picture around the seam, and it must look like the test picture
        const int slot = number & 1;
        std::array<bytes_t, 2> seen;
        for (int part = 0; part < 2; ++part) {
          if (!copy[part]) {
            D3D11_BUFFER_DESC desc {(UINT) count / 8 * memory_row * 3 / 2, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
            if (failed(device->CreateBuffer(&desc, nullptr, &copy[part]), "creating a buffer"sv)) {
              return false;
            }
          }
          for (const bool chroma : {false, true}) {
            const UINT position = memory_position(layout, part, slot, from, chroma);
            const UINT length = count / (chroma ? 16 : 8) * memory_row;
            const D3D11_BOX box {position, 0, 0, position + length, 1, 1};
            device_ctx->CopySubresourceRegion(copy[part].Get(), 0, chroma ? count / 8 * memory_row : 0, 0, 0, units[part].memory.Get(), 0, &box);
          }
          D3D11_MAPPED_SUBRESOURCE map {};
          if (failed(device_ctx->Map(copy[part].Get(), 0, D3D11_MAP_READ, 0, &map), "reading the reference pictures"sv)) {
            return false;
          }
          seen[part].assign((std::uint8_t *) map.pData, (std::uint8_t *) map.pData + count / 8 * memory_row * 3 / 2);
          device_ctx->Unmap(copy[part].Get(), 0);
        }

        const auto value = [&](int x, int y, int block) {
          const auto two = &seen[0][std::size_t(y / 8) * memory_row + x / block * block * 12 + (y % 8 * block + x % block) / 2 * 3];
          return x & 1 ? two[1] >> 4 | two[2] << 4 : two[0] | (two[1] & 15) << 8;
        };
        double error = 0;
        for (int y = 0; y < count; ++y) {
          for (int x = 0; x < width; ++x) {
            error += std::abs(value(x, y, 8) - brightness(number, x, y + from));
          }
        }
        for (int y = 0; y < count / 2; ++y) {
          for (int x = 0; x < width; ++x) {
            error += std::abs(value(x, count + y, 16) - colour(number, x & ~1, y * 2 + from, x & 1));
          }
        }
        error /= double(width) * count * 3 / 2;
        BOOST_LOG(debug) << "Two video units: test picture "sv << number << " differs by "sv << error << " of 1023 on average"sv;
        if (seen[0] != seen[1] || error > 12) {
          BOOST_LOG(warning) << "Two video units: the encoder's reference pictures aren't organized as expected ["sv << error << ']';
          return false;
        }
      }
      return true;
    }

    AMF_RESULT submit(int part, ID3D11Texture2D *texture, bool idr) {
      amf::AMFSurfacePtr surface;
      auto result = context->CreateSurfaceFromDX11Native(texture, &surface, nullptr);
      if (result != AMF_OK) {
        return result;
      }
      surface->SetPts(picture);
      surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_INSERT_AUD, true);
      if (idr) {
        surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_INSERT_HEADER, true);
        surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE, (amf_int64) AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_IDR);
      }
      return units[part].encoder->SubmitInput(surface);
    }

    /**
     * @brief Let both units encode their part and wait for them.
     */
    bool run(const std::array<ID3D11Texture2D *, 2> &input, bool idr) {
      const auto deadline = std::chrono::steady_clock::now() + 3s;

      // The encoders don't know about the exchange, so nothing else makes them wait for it
      if (!wait_for_exchange()) {
        return false;
      }

      for (int part = 0; part < 2; ++part) {
        if (failed(submit(part, input[part], idr), "handing over a picture"sv)) {
          return false;
        }
      }

      // Each call waits up to a millisecond
      std::array<bool, 2> done {};
      while (!done[0] || !done[1]) {
        for (int part = 0; part < 2; ++part) {
          if (done[part]) {
            continue;
          }
          amf::AMFDataPtr output;
          const auto result = units[part].encoder->QueryOutput(&output);
          if (output) {
            const amf::AMFBufferPtr buffer {output};
            if (!buffer) {
              return false;
            }
            const auto data = (const std::uint8_t *) buffer->GetNative();
            units[part].data.assign(data, data + buffer->GetSize());
            done[part] = true;
          } else if (result != AMF_OK && result != AMF_REPEAT) {
            return !failed(result, "encoding a picture"sv);
          }
        }
        if (std::chrono::steady_clock::now() > deadline) {
          BOOST_LOG(error) << "Two video units: a picture wasn't finished in time"sv;
          return false;
        }
      }
      return true;
    }

    /**
     * @brief Start to replace the lines beyond the seam in the reference pictures. Both units must have finished the picture.
     */
    bool exchange() {
      exchange_pending = exchanger.start(picture & 1);
      picture += 1;
      return exchange_pending;
    }

    /**
     * @brief Wait until the last exchange is complete, which takes a fraction of a millisecond.
     */
    bool wait_for_exchange() {
      const auto deadline = std::chrono::steady_clock::now() + 3s;
      while (exchange_pending && !exchanger.finished()) {
        if (std::chrono::steady_clock::now() > deadline) {
          BOOST_LOG(error) << "Two video units: the card didn't exchange the reference pictures in time"sv;
          return false;
        }
        std::this_thread::yield();
      }
      if (exchange_pending && exchanger.lost()) {
        BOOST_LOG(error) << "Two video units: the card was reset while it exchanged the reference pictures"sv;
        exchange_pending = false;
        return false;
      }
      exchange_pending = false;
      return true;
    }

    /**
     * @brief Make one picture of the parts.
     */
    bool join(bool &idr, bytes_t &stream) {
      stream.clear();
      int next_block = 0;
      int picture_number = -1;
      std::array<bytes_t, 2> sps, pps;

      for (int part = 0; part < 2; ++part) {
        const auto &p = layout.parts[part];
        auto &unit = units[part];
        unit.bytes = 0;
        unit.sent_bytes = 0;
        unit.quantization = 0;
        int sent = 0;

        for (const auto &nal : find_nals(unit.data)) {
          const auto type = nal.type();
          if (type >= 32) {
            if (type == 33) {
              sps[part] = join_sps(nal, layout.lines(part));
              if (sps[part].empty()) {
                BOOST_LOG(warning) << "Two video units: unexpected sequence parameters"sv;
                return false;
              }
            } else if (type == 34) {
              pps[part].assign(nal.data, nal.data + nal.size);
              if (!check_pps(nal)) {
                BOOST_LOG(warning) << "Two video units: unexpected picture parameters"sv;
                return false;
              }
            }
            // Parameters, access unit delimiter and HDR metadata from the upper part, no filler data
            if (!part && type <= 35) {
              type == 33 ? append(stream, sps[part].data(), sps[part].size()) : append(stream, nal.data, nal.size);
            } else if (!part && type == 39) {
              append(stream, nal.data, nal.size);
            }
            continue;
          }

          const auto slice = read_slice(nal);
          if (!slice.valid || slice.address % slice_blocks(p)) {
            BOOST_LOG(warning) << "Two video units: unexpected slice"sv;
            return false;
          }
          if (picture_number < 0) {
            picture_number = slice.picture;
            idr = slice.idr;
          }
          if (slice.picture != picture_number || slice.idr != idr) {
            BOOST_LOG(warning) << "Two video units: the encoders don't work on the same picture"sv;
            return false;
          }

          unit.bytes += nal.size;
          const int block = p.first * blocks + slice.address;
          if (block < p.keep_first * blocks || block >= (p.keep_first + p.keep_rows) * blocks) {
            continue;
          }
          if (block != next_block || slice.first != (block == 0)) {
            BOOST_LOG(warning) << "Two video units: a slice is missing"sv;
            return false;
          }
          next_block = std::min(block + slice_blocks(p), rows * blocks);

          append(stream, nal.data, nal.size);
          if (!slice.first) {
            // From the position in the part to the position in the picture
            const auto data = &stream[stream.size() - nal.size];
            for (int i = 0; i < address_bits; ++i) {
              const int at = slice.address_at + i;
              const std::uint8_t mask = 1 << (7 - (at & 7));
              data[at >> 3] = block >> (address_bits - 1 - i) & 1 ? data[at >> 3] | mask : data[at >> 3] & ~mask;
            }
            if (!read_slice({data, nal.size}).valid) {
              BOOST_LOG(warning) << "Two video units: a slice address can't be changed"sv;
              return false;
            }
          }
          unit.sent_bytes += nal.size;
          unit.quantization += slice.quantization;
          sent += 1;
        }
        unit.quantization /= std::max(sent, 1);
      }

      if (next_block != rows * blocks) {
        BOOST_LOG(warning) << "Two video units: slices are missing"sv;
        return false;
      }
      if (sps[0] != sps[1] || pps[0] != pps[1] || (idr && (sps[0].empty() || pps[0].empty()))) {
        BOOST_LOG(warning) << "Two video units: the parameters of the encoders differ"sv;
        return false;
      }
      return true;
    }

    /**
     * @brief Give more bits to the unit with the more difficult part of the picture, so that both get the same quality,
     * and make up for the rows that aren't sent, so that the stream gets the size it should have.
     */
    void balance() {
      // A picture that needs hardly any bits doesn't say much about the next ones
      if ((units[0].bytes + units[1].bytes) * 8 < 0.1 * max_rate * framerate.den / framerate.num) {
        return;
      }

      for (auto &unit : units) {
        // Six steps of quantization double the size
        const auto effort = unit.sent_bytes * std::exp2(unit.quantization / 6);
        unit.effort = unit.effort ? unit.effort * 0.6 + effort * 0.4 : effort;

        // An increase counts at once, otherwise the stream could get much bigger than it should be
        const auto kept = (double) unit.sent_bytes / unit.bytes;
        unit.kept = std::clamp(std::max(kept, unit.kept * 0.6 + kept * 0.4), 0.6, 1.0);
      }
      const auto sum = units[0].effort + units[1].effort;
      if (sum <= 0) {
        return;
      }
      units[0].share = std::clamp(units[0].effort / sum, 0.2, 0.8);
      units[1].share = 1 - units[0].share;

      for (int part = 0; part < 2; ++part) {
        auto &unit = units[part];
        // AMD's library loses some memory with every change, so there are only a few. A big reduction has to be quick.
        const auto factor = rate_factor(part);
        const auto change = factor / unit.used_factor - 1;
        if (std::abs(change) < 0.05 || (change > -0.1 && picture < unit.changed + 6)) {
          continue;
        }
        unit.encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, (amf_int64) std::llround(bit_rate * factor));
        unit.encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, (amf_int64) std::llround(max_rate * factor));
        unit.encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_VBV_BUFFER_SIZE, (amf_int64) std::llround(buffer_size * factor));
        unit.used_factor = factor;
        unit.changed = picture;
      }
    }

    void set_hdr_metadata(const AVFrame &frame) {
      amf::AMFBufferPtr buffer;
      if (frame.color_trc != AVCOL_TRC_SMPTE2084 || context->AllocBuffer(amf::AMF_MEMORY_HOST, sizeof(AMFHDRMetadata), &buffer) != AMF_OK) {
        return;
      }
      auto metadata = (AMFHDRMetadata *) buffer->GetNative();
      *metadata = {};
      if (av_amf_extract_hdr_metadata(&frame, metadata) == 0) {
        for (auto &unit : units) {
          unit.encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_INPUT_HDR_METADATA, buffer);
        }
      }
    }

    bool encode(const std::array<ID3D11Texture2D *, 2> &input, const AVFrame &frame, bool &idr, bytes_t &stream) {
      if (!started) {
        // The viewer doesn't know the test pictures
        set_hdr_metadata(frame);
        idr = true;
        started = true;
      }
      const bool wanted = idr;
      if (!run(input, idr) || !exchange() || !join(idr, stream)) {
        return false;
      }
      if (wanted && !idr) {
        BOOST_LOG(error) << "Two video units: no IDR picture when requested"sv;
        return false;
      }
      balance();
      return true;
    }

    layout_t layout {};

    // Settings for the whole picture
    AVRational framerate {};
    long long level = 0;
    double bit_rate = 0;
    double max_rate = 0;
    double buffer_size = 0;
    static constexpr double gain = 1.05;  ///< Measured, the stream then has the size it has with one encoder.
    long long gop_size = 0;
    bool deblocking = false;
    AVColorRange color_range = AVCOL_RANGE_UNSPECIFIED;
    AVColorSpace color_matrix = AVCOL_SPC_UNSPECIFIED;
    int color_transfer = 0;
    int color_primaries = 0;

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> device_ctx;
    exchanger_t exchanger;
    bool exchange_pending = false;  ///< Whether nobody has waited for the last exchange yet.
    amf::AMFContextPtr context;
    std::array<unit_t, 2> units;
    long long picture = 0;  ///< Pictures since the encoders were created. They write even ones to slot 0, odd ones to slot 1.
    bool started = false;  ///< Whether a picture other than the test pictures has been encoded.
  };

  amf_split_encoder_t::amf_split_encoder_t():
      impl {std::make_unique<impl_t>()} {
  }

  amf_split_encoder_t::~amf_split_encoder_t() = default;

  const amf_split_encoder_t::layout_t &amf_split_encoder_t::layout() const {
    return impl->layout;
  }

  std::unique_ptr<amf_split_encoder_t> amf_split_encoder_t::create(ID3D11Device *device, const AVCodecContext &ctx) {
    const auto start = std::chrono::steady_clock::now();
    std::unique_ptr<amf_split_encoder_t> encoder {new amf_split_encoder_t};
    if (!encoder->impl->init(device, ctx)) {
      return nullptr;
    }
    BOOST_LOG(info) << "Encoding with both video units of the card, "sv << sent_slices(encoder->layout()) << " slices per picture, tested in "sv << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count() << " ms"sv;
    return encoder;
  }

  bool amf_split_encoder_t::encode(const std::array<ID3D11Texture2D *, 2> &input, const AVFrame &frame, bool &idr, std::vector<std::uint8_t> &data) {
    return impl->encode(input, frame, idr, data);
  }

}  // namespace platf::dxgi
