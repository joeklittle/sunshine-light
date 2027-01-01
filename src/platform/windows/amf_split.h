/**
 * @file src/platform/windows/amf_split.h
 * @brief HEVC encoder for AMD cards with two video units, which encodes one half of every picture in each unit.
 */
#pragma once

// standard includes
#include <array>
#include <cstdint>
#include <memory>
#include <vector>

// platform includes
#include <d3d11.h>

struct AVCodecContext;
struct AVFrame;

namespace platf::dxgi {

  /**
   * @brief Part of the picture that one video unit encodes, in rows of 64 lines (the largest HEVC blocks).
   */
  struct amf_part_t {
    int first;  ///< First row of the part.
    int rows;  ///< Number of rows.
    int keep_first;  ///< First row whose data gets sent. The other rows are only references for motion across the seam.
    int keep_rows;  ///< Number of rows whose data gets sent.
    int slices;  ///< Number of slices the encoder is asked for.
  };

  /**
   * @brief Encodes 4K HEVC pictures with 10 bits in both video units of an AMD card at once.
   *
   * One unit of the tested card needs about 11 ms for a 4K picture with the preset "quality", which limits the stream to
   * less than 90 pictures per second. AMD's own switch for two units (HevcMultiHwInstanceEncode) has no effect on that
   * card. So this class runs one encoder per unit. Each one encodes its part of the picture and some rows beyond the
   * seam. The data of the additional rows is dropped, the slices of both parts are joined into one ordinary picture.
   *
   * What a viewer sees beyond the seam comes from the other encoder. For the encoders to know that too, the lines at
   * the seam are exchanged in their reference pictures after every picture. AMD's official way for this
   * (HevcPicTransferMode) gives black references with 10 bits, so it's done in the encoders' own memory. How this memory
   * is organized isn't documented. Therefore every new encoder encodes a few test pictures first and compares its
   * memory with them. If anything isn't as expected, it can't be used and Sunshine takes the usual encoder.
   */
  class amf_split_encoder_t {
  public:
    static constexpr int width = 3840;  ///< Width of the pictures.
    static constexpr int height = 2160;  ///< Height of the pictures.
    static constexpr int row = 64;  ///< Lines per row.

    /**
     * @brief Way to divide the picture.
     */
    struct layout_t {
      int fps;  ///< Highest frame rate it is meant for.
      int strip;  ///< Lines on both sides of the seam that are exchanged. Motion reaches less than 48 lines.
      std::array<amf_part_t, 2> parts;  ///< The upper and the lower part.

      /**
       * @brief Get the first line of a part.
       *
       * @param part Index of the part.
       * @return Line of the picture.
       */
      constexpr int top(int part) const {
        return parts[part].first * row;
      }

      /**
       * @brief Get the number of lines of a part, which is the height of its input texture.
       *
       * @param part Index of the part.
       * @return Number of lines.
       */
      constexpr int lines(int part) const {
        const int bottom = (parts[part].first + parts[part].rows) * row;
        return (bottom < height ? bottom : height) - top(part);
      }
    };

    /**
     * @brief The layouts, sorted by speed. The last one is also used for higher frame rates.
     *
     * A unit needs about 1 ms and 0.3 ms per row. Fewer rows beyond the seam need more slices, because AMD's encoder makes
     * all slices of a part equal and the seam has to be between two of them. Slices cost quality when the picture moves
     * very fast (more than about 64 points per picture): AMD's search for motion relies on what it found in the
     * neighbourhood and begins anew in every slice. So the fast layout is only used where its speed is needed.
     */
    static constexpr std::array<layout_t, 2> layouts {{
      {100, 128, {{{0, 20, 0, 18, 10}, {14, 20, 18, 16, 5}}}},  // sends 13 slices, reaches about 130 pictures per second
      {144, 64, {{{0, 18, 0, 17, 16}, {16, 18, 17, 17, 18}}}},  // sends 32 slices, reaches about 150
    }};

    /**
     * @brief Create and test the encoders.
     *
     * @param device Device that the input textures belong to.
     * @param ctx FFmpeg context with the wanted settings, doesn't have to be open.
     * @return The encoder, or null if the usual encoder has to be used.
     */
    static std::unique_ptr<amf_split_encoder_t> create(ID3D11Device *device, const AVCodecContext &ctx);

    ~amf_split_encoder_t();

    amf_split_encoder_t(const amf_split_encoder_t &) = delete;
    amf_split_encoder_t &operator=(const amf_split_encoder_t &) = delete;

    /**
     * @brief Get the layout that this encoder uses.
     *
     * @return The layout.
     */
    const layout_t &layout() const;

    /**
     * @brief Encode one picture and wait for the result.
     *
     * @param input P010 textures with the parts of the picture.
     * @param frame FFmpeg frame with the HDR metadata.
     * @param idr In: whether an IDR picture is wanted. Out: whether it is one.
     * @param data Gets the encoded picture.
     * @return True on success. Otherwise the encoder can't be used anymore.
     */
    bool encode(const std::array<ID3D11Texture2D *, 2> &input, const AVFrame &frame, bool &idr, std::vector<std::uint8_t> &data);

  private:
    struct impl_t;

    amf_split_encoder_t();

    std::unique_ptr<impl_t> impl;
  };

}  // namespace platf::dxgi
