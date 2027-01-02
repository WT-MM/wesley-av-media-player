// The unit reader against the oracle, for any bytes: the same units, also when
// reads fail or the caller stops. The first bytes of an input choose the codec,
// the packet size and the faults; the rest is the file.
//
// fuzz write=<folder> makes the first inputs.
#include "damage.hpp"
#include "media/mpegts_units.hpp"
#include "reference.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>

namespace {

using namespace tsr;
using namespace wam::media;

class File final : public SeekableByteReader {
 public:
  File(std::span<const std::byte> bytes, unsigned failIn, unsigned stopIn) : bytes_(bytes), failIn_(failIn), stopIn_(stopIn) {}
  std::uint64_t size() const noexcept override { return bytes_.size(); }
  bool readAt(std::uint64_t offset, std::span<std::byte> into) noexcept override {
    if (stopped || offset > bytes_.size() || into.size() > bytes_.size() - offset) std::abort();
    ++reads_;
    if (reads_ == stopIn_) stopped = true;
    if (reads_ == failIn_) return false;
    std::ranges::copy(bytes_.subspan(offset, into.size()), into.begin());
    return true;
  }
  bool stopped{false};

 private:
  std::span<const std::byte> bytes_;
  unsigned reads_{0};
  unsigned failIn_;
  unsigned stopIn_;
};

void require(bool good, const char* what) {
  if (good) return;
  std::fprintf(stderr, "differs: %s\n", what);
  std::abort();
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  if (size < 4 + 376) return 0;
  const MediaCodec codec = std::array{MediaCodec::H264, MediaCodec::Hevc, MediaCodec::Mpeg2Video, MediaCodec::Unknown}[data[0] & 3U];
  const unsigned stride = std::array{188U, 192U, 204U, 188U}[data[0] >> 2U & 3U];
  const auto bytes = std::span(reinterpret_cast<const std::byte*>(data), size).subspan(4);
  const ts::MpegTsFraming framing{stride == 192 ? 4U : 0U, stride, 0, stride == 192};
  const std::uint16_t pid = codec == MediaCodec::Unknown ? Film::kAudioPid : Film::kVideoPid;
  const Reference reference(bytes, framing);
  const auto want = codec == MediaCodec::H264 || codec == MediaCodec::Hevc ? reference.pictures(pid, codec)
                                                                           : reference.pesUnits(pid, codec == MediaCodec::Mpeg2Video);
  File file(bytes, data[1] & 15U, data[2] & 15U);
  const CancellationToken token{&file.stopped, [](const void* flag) noexcept { return *static_cast<const bool*>(flag); }};
  const auto reader = std::make_unique<ts::UnitReader>(file, framing, pid, codec);
  // A second life starts anew, whatever the first one left.
  for (int life = 0; life < 2; ++life) {
    reader->start(framing.firstSyncOffset, std::nullopt, reference.firstClock());
    std::size_t count = 0;
    while (true) {
      ts::Unit unit;
      const WalkStatus status = reader->next(unit, token);
      if (status == WalkEnd) break;
      if (status) {
        require(status == WalkCancelled ? file.stopped : status == WalkReadFailed, "a status without a reason");
        file.stopped = false;
        continue;
      }
      require(count < want.size(), "more units");
      const RefUnit& right = want[count++];
      if (std::getenv("SAY") != nullptr) {
        std::printf("%zu: holed %d for %d, after a loss %d for %d, key %d for %d, cold %d for %d\n", count - 1, unit.holed, right.holed,
                    unit.afterLoss, right.afterLoss, unit.keyFrame, right.key, unit.cold, right.cold);
        std::printf("%zu: pts %lld for %lld, dts %lld for %lld, %zu bytes for %zu, pes %llu for %llu\n", count - 1,
                    static_cast<long long>(unit.pts.value_or(-1)), static_cast<long long>(right.pts.value_or(-1)), static_cast<long long>(unit.dts),
                    static_cast<long long>(right.dts), ts::decoderBytes(unit.bytes, unit.nals), right.bytes.size(),
                    static_cast<unsigned long long>(unit.pesOffset), static_cast<unsigned long long>(right.pes));
      }
      require(unit.pts == right.pts, "presentation time");
      require(unit.dts == right.dts, "decode time");
      require(unit.keyFrame == right.key && unit.cold == right.cold, "key frame");
      require(unit.holed == right.holed && unit.afterLoss == right.afterLoss, "what is missing");
      require(unit.pesOffset == right.pes, "where it starts");
      Bytes block(ts::decoderBytes(unit.bytes, unit.nals));
      ts::copyForDecoder(unit.bytes, unit.nals, block);
      if (std::getenv("SAY") != nullptr && block != right.bytes) {
        for (const std::span<const std::byte> one : {unit.bytes, std::span<const std::byte>(block), std::span<const std::byte>(right.bytes)}) {
          for (const std::byte byte : one.first(std::min<std::size_t>(one.size(), 160))) std::printf("%02x", std::to_integer<unsigned>(byte));
          std::printf("\n");
        }
      }
      require(block == right.bytes, "bytes");
      if (life == 1 && count == 3) break;
    }
    if (std::getenv("SAY") != nullptr) {
      for (std::size_t i = count; i < want.size(); ++i) std::printf("missing %zu: %zu bytes, pes %llu, pts %lld\n", i, want[i].bytes.size(), static_cast<unsigned long long>(want[i].pes), static_cast<long long>(want[i].pts.value_or(-1)));
    }
    require(life == 1 || count == want.size(), "fewer units");
  }
  return 0;
}

// Called by libFuzzer before anything else, if it can see it.
extern "C" __attribute__((visibility("default"))) int LLVMFuzzerInitialize(int* argc, char*** argv) {
  if (*argc < 2 || std::string_view((*argv)[1]).substr(0, 6) != "write=") return 0;
  const std::string folder = (*argv)[1] + 6;
  int number = 0;
  for (unsigned kind = 0; kind < 12; ++kind) {
    for (const Damage& damage : damages()) {
      Recipe recipe;
      recipe.seed = kind + 1;
      recipe.seconds = 0.4;
      recipe.megabits = 0.03;
      recipe.gop = 4;
      recipe.slices = 1 + kind % 2;
      recipe.codec = std::array{MediaCodec::H264, MediaCodec::Hevc, MediaCodec::Mpeg2Video, MediaCodec::Mpeg2Video}[kind & 3U];
      recipe.stride = std::array{188U, 192U, 204U, 188U}[kind >> 2U & 3U];
      recipe.pesPerUnit = kind % 4 == 2 || kind % 3 == 0;
      recipe.splitHeaders = damage.splitHeaders;
      recipe.audioFramesPerPes = 1;
      Film film(recipe);
      if (damage.jump != 0) jump(film, damage.jump);
      Random random(static_cast<std::uint64_t>(number));
      damage.apply(film.file, recipe.stride, random);
      std::ofstream out(folder + "/" + std::to_string(number++), std::ios::binary);
      const char head[4]{static_cast<char>(kind), static_cast<char>(number % 5), static_cast<char>(number % 7), 0};
      out.write(head, 4);
      out.write(reinterpret_cast<const char*>(film.file.data()), static_cast<std::streamsize>(film.file.size()));
    }
  }
  std::printf("%d inputs\n", number);
  std::exit(0);
}
