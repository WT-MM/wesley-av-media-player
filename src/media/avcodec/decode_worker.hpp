#pragma once
#include "media/native_media_source.hpp"
#include "media/software_decoder_reservation.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#if defined(WAM_NATIVE_TEST_SEAMS)
#include <functional>
#endif

struct AVFrame;
namespace wam::media::avcodec {
// Decoder IDs are explicitly mapped at admission, never cast from MediaCodec.
enum class Codec : std::uint8_t { H264, Mpeg4, Vp9, Dts, TrueHd, Mlp };
struct PacketTiming {
  MediaTime pts{}, dts{}, duration{};
  std::uint64_t generation{}, epoch{};
};
enum class WorkerResult : std::uint8_t { Accepted, Backpressure, Failed, StaleGeneration };
enum class FrameResult : std::uint8_t { Accepted, Backpressure, Failed };
struct FrameHandler {
  FrameResult (*receive)(void*, const AVFrame&, const PacketTiming&) noexcept{};
  void* context{};
};
struct WakeHandler { void (*wake)(void*) noexcept{}; void* context{}; };
struct Configuration {
  Codec codec{};
  std::span<const std::byte> extradata{};
  std::uint64_t generation{1}, epoch{1};
  std::uint32_t width{}, height{}, rate{}, channels{};
  unsigned bitDepth{10}, chroma{2};
  // A packet that the decoder calls invalid is skipped and counted instead of
  // ending the worker.
  bool skipsInvalid{};
};
class DecodeWorker final {
public:
  // Four queue slots and 32 provenance slots bound queued and decoder-held packets.
  static constexpr std::size_t kPacketBytes = kNativeSoftwarePacketBytes;
  static constexpr std::size_t kPacketSlots = kNativeSoftwarePacketSlots;
  static constexpr std::size_t kProvenanceSlots = 32;
  // Coded geometry remains bounded before private byte reservation.
  static constexpr std::uint64_t kMaximumSoftwarePixels = kNativeSoftwareMaximumPicturePixels;
  explicit DecodeWorker(FrameHandler handler, WakeHandler wake = {});
  ~DecodeWorker();
  DecodeWorker(const DecodeWorker&) = delete;
  DecodeWorker& operator=(const DecodeWorker&) = delete;
  // Cold admission: a full process worker/byte budget queues this decoder in
  // a fixed FIFO. True means admitted or queued; hasCapacity stays false until
  // its existing WakeHandler publishes readiness. close cancels either state.
  bool configure(const Configuration& configuration);
#if defined(WAM_NATIVE_TEST_SEAMS)
  enum class Checkpoint { Iteration, EmptyQueue, StopNotified };
  // Installed before configure. Lets tests order a single owner operation
  // against a worker iteration without depending on scheduler timing.
  void setCheckpointForTesting(std::function<void(Checkpoint)> checkpoint);
#endif
  WorkerResult submit(std::span<const std::byte> bytes, PacketTiming timing);
  WorkerResult endOfStream(std::uint64_t generation);
  void retryOutput() noexcept;
  void close() noexcept;
  [[nodiscard]] bool hasCapacity() const noexcept;
  [[nodiscard]] bool drained() const noexcept;
  [[nodiscard]] std::size_t queuedPackets() const noexcept;
  [[nodiscard]] std::uint64_t compressedBytes() const noexcept;
  [[nodiscard]] std::uint64_t peakCompressedBytes() const noexcept;
  [[nodiscard]] const char* failure() const noexcept;
  [[nodiscard]] std::uint32_t invalidPackets() const noexcept;
  [[nodiscard]] static std::uint64_t reservedProcessBytes() noexcept;
  [[nodiscard]] static unsigned reservedWorkers() noexcept;
  [[nodiscard]] static unsigned pendingWorkers() noexcept;
  [[nodiscard]] static unsigned peakReservedWorkers() noexcept;
  [[nodiscard]] std::span<std::byte> conversionStorage() noexcept;
private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
}
