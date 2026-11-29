// WSC — WAM Screen Codec (research reference implementation).
// Lossless, tile-based codec for 8-bit RGB/RGBA screen content. See DESIGN.md.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace wsc {

constexpr uint16_t kVersion = 1;
constexpr uint32_t kMaxDim = 16384;
constexpr uint32_t kMaxPixels = 1u << 26;  // 67 Mpx (8K = 33 Mpx)

struct StreamInfo {
  uint32_t width = 0, height = 0;
  uint32_t channels = 3;  // 3 = RGB, 4 = RGBA (interleaved, 8-bit)
  uint32_t fps_num = 30, fps_den = 1;
  uint32_t keyint = 120;    // max frames between keyframes (informational for decoders)
  uint32_t tile_log2 = 4;   // 4 = 16x16 tiles (default), 5 = 32x32, 6 = 64x64
};

struct EncoderConfig {
  uint32_t slices = 16;       // part of the bitstream: fixed slice count => output independent of threads
  uint32_t threads = 1;       // worker threads (does not change output)
  uint32_t palette_max = 254;  // max colours for palette tiles (2..254)
  bool motion_search = true;  // hash-based block matching (scroll / drag)
};

struct FrameStats {
  uint32_t tiles[6] = {};  // per mode: skip, move, solid, palette, intra, inter
  uint32_t bytes = 0;
  // Entropy-coded size attributed by context group (bytes): side info (modes+vectors), solid,
  // palette (sizes+colours+indices), intra residuals, inter residuals. Excludes tables/headers.
  double coded[5] = {};
  uint32_t table_bytes = 0;
  double seconds[5] = {};  // change detection, motion search, tile modelling, tables, rANS+assembly
  bool key = false;
};

// Streaming encoder. Output = header() + frames... + finish() (index + trailer).
class Encoder {
 public:
  Encoder(const StreamInfo& info, const EncoderConfig& cfg);
  ~Encoder();
  Encoder(const Encoder&) = delete;
  Encoder& operator=(const Encoder&) = delete;
  std::vector<uint8_t> header() const;
  // pixels: width*height*channels bytes, tightly packed. Appends one frame record to out.
  FrameStats encode(const uint8_t* pixels, std::vector<uint8_t>& out, bool force_key = false);
  std::vector<uint8_t> finish();  // seek index + trailer; call once at the end

 private:
  struct Impl;
  Impl* p_;
};

// Streaming decoder. All input is treated as untrusted: every length/index is validated and
// errors are reported by returning false (never UB, never reading out of bounds).
class Decoder {
 public:
  Decoder();
  ~Decoder();
  Decoder(const Decoder&) = delete;
  Decoder& operator=(const Decoder&) = delete;
  static constexpr size_t kHeaderSize = 32;
  static constexpr size_t kFrameHeaderSize = 20;
  bool open(const uint8_t* data, size_t size);  // parse file header (kHeaderSize bytes)
  const StreamInfo& info() const;
  // Inspect a frame record header: returns payload size, or false if not a frame record.
  bool frame_header(const uint8_t* data, size_t size, uint32_t& payload_size, bool& key) const;
  // Decode one complete frame record (header + payload). out = width*height*channels bytes.
  bool decode(const uint8_t* rec, size_t size, uint8_t* out, uint32_t threads = 1);
  void reset();  // forget reference frame (e.g. after seeking; next frame must be a keyframe)
  const std::string& error() const;

 private:
  struct Impl;
  Impl* p_;
};

// Whole-buffer helpers (tests, small files).
std::vector<uint8_t> encode_all(const StreamInfo& info, const EncoderConfig& cfg,
                                const std::vector<std::vector<uint8_t>>& frames);
bool decode_all(const uint8_t* data, size_t size, std::vector<std::vector<uint8_t>>& frames,
                std::string& err, uint32_t threads = 1);
// Reads the trailer index: byte offsets of every frame record and keyframe flags.
bool read_index(const uint8_t* data, size_t size, std::vector<uint64_t>& offsets,
                std::vector<uint8_t>& key, std::string& err);

}  // namespace wsc
