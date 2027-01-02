#include "allocation_probe.hpp"
#include "runtime.hpp"
#include "media/avcodec/api.hpp"
#include "decode_worker.hpp"
#include "media/avcodec_time.hpp"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>
#include <libavutil/mem.h>
}
#include <array>
#include <atomic>
#include <cstring>
#include <limits>
#include <thread>
#include <mutex>

namespace wam::media::avcodec {
namespace {
constexpr std::array ids{AV_CODEC_ID_H264, AV_CODEC_ID_MPEG4, AV_CODEC_ID_VP9,
                        AV_CODEC_ID_DTS, AV_CODEC_ID_TRUEHD, AV_CODEC_ID_MLP};
std::atomic<unsigned> activeWorkers{0}, queuedWorkers{0}, peakWorkers{0};
std::atomic<std::uint64_t> reservedBytes{0};
constexpr unsigned kMaximumWorkers = kNativeSoftwareProcessWorkers;
static_assert(AV_INPUT_BUFFER_PADDING_SIZE == kNativeSoftwarePacketPaddingBytes);
struct Provenance { PacketTiming timing; AVBufferRef* reference{}; };
void releaseProvenance(void*, std::uint8_t*) {}
bool timestampTicks(MediaTime time, std::int32_t scale, std::int64_t& result) {
  if (!time.valid()) { result = AV_NOPTS_VALUE; return true; }
  // AV_NOPTS_VALUE is INT64_MIN, so that tick is not a timestamp.
  const auto ticks = mediaTimeToTicks(time, scale, 1, TickRounding::Exact);
  if (!ticks || *ticks == AV_NOPTS_VALUE) return false;
  result = *ticks;
  return true;
}
}
struct DecodeWorker::Impl {
  struct Slot {
    std::unique_ptr<std::byte[]> bytes;
    std::size_t size{};
    PacketTiming timing;
  };
#if defined(WAM_NATIVE_TEST_SEAMS)
  std::function<void(Checkpoint)> checkpoint;
#endif
  FrameHandler handler;
  WakeHandler wake;
  Configuration configuration;
  std::atomic<std::uint32_t> invalid{0};
  std::unique_ptr<std::byte[]> extra, conversion;
  std::array<Slot, kPacketSlots> slots;
  std::array<Provenance, kProvenanceSlots> provenance;
  std::atomic<std::uint64_t> read{0}, write{0}, signal{0}, bytes{0}, peakBytes{0};
  std::atomic<bool> stopping{false}, ready{false}, eos{false}, done{false};
  bool configurationRequested{};
  std::atomic<const char*> error{nullptr};
  std::thread worker;
  AVCodecContext* context{};
  AVPacket* packet{};
  AVFrame* frame{};
  RuntimeLease runtime;
  bool counted{}, queued{}, reservationRetired{true};
  // At most sixteen playback lanes and sixteen preview lanes wait for the
  // sixteen-worker ceiling. Queue entries own no decoder thread or
  // packet/conversion workspace; only bounded codec configuration is retained.
  static constexpr unsigned kMaximumPending = 2 * kMaximumWorkers;
  inline static std::mutex admissionMutex;
  inline static std::array<Impl*, kMaximumPending> pending{};
  inline static unsigned pendingCount{};
  static void startPendingLocked() noexcept {
    while (pendingCount && activeWorkers.load() < kMaximumWorkers) {
      auto& s = *pending[0];
      const auto charge = s.reservation.totalBytes();
      if (reservedBytes.load() > kSoftwareProcessReservationMaximumBytes - charge)
        break;
      for (unsigned i = 1; i < pendingCount; ++i) pending[i - 1] = pending[i];
      pending[--pendingCount] = nullptr;
      queuedWorkers.store(pendingCount);
      s.queued = false;
      s.reserved = charge;
      reservedBytes.fetch_add(charge);
      s.counted = true;
      const auto active = activeWorkers.fetch_add(1) + 1;
      if (peakWorkers.load() < active) peakWorkers.store(active);
      try {
        s.conversion = std::make_unique<std::byte[]>(s.reservation.conversionBytes);
        for (auto& slot : s.slots)
          slot.bytes = std::make_unique<std::byte[]>(kPacketBytes + AV_INPUT_BUFFER_PADDING_SIZE);
        s.worker = std::thread([&s] { s.run(); });
      } catch (...) {
        s.fail("AvcodecWorkerAllocationFailed");
        s.ready.store(true, std::memory_order_release);
        s.ready.notify_one();
      }
    }
  }
  SoftwareDecoderReservation reservation;
  std::uint64_t reserved{};
  void* allocationDomain{};
  void notify() noexcept { signal.fetch_add(1, std::memory_order_release); signal.notify_one(); }
  void ownerWake() noexcept { if (wake.wake) wake.wake(wake.context); }
  bool skip(int error) noexcept {
    if (error != AVERROR_INVALIDDATA || !configuration.skipsInvalid) return false;
    invalid.fetch_add(1, std::memory_order_release);
    // TrueHD would go on from what the broken packet left, which is noise, up to
    // the next packet that it can start at. Sound holds no frames back.
    if (context->codec_type == AVMEDIA_TYPE_AUDIO) api().avcodec_flush_buffers(context);
    return true;
  }
  void fail(const char* reason) noexcept {
    if (allocationDomain && api().av_wam_reservation_exhausted(allocationDomain))
      reason = "AvcodecDecoderPrivateBudgetExceeded";
    error.store(reason, std::memory_order_release); ownerWake();
  }
  bool open() {
    const auto index = static_cast<std::size_t>(configuration.codec);
    const AVCodec* codec = index < ids.size() ? wam::media::avcodec::api().avcodec_find_decoder(ids[index]) : nullptr;
    if (!codec) { fail("AvcodecDecoderUnavailable"); return false; }
    context = wam::media::avcodec::api().avcodec_alloc_context3(codec);
    packet = wam::media::avcodec::api().av_packet_alloc();
    frame = wam::media::avcodec::api().av_frame_alloc();
    if (!context || !packet || !frame) { fail("AvcodecAllocationFailed"); return false; }
    context->thread_count = kNativeSoftwareDecoderThreads;
    context->thread_type = 0;
    context->err_recognition = AV_EF_BITSTREAM | AV_EF_BUFFER | AV_EF_EXPLODE;
    context->flags |= AV_CODEC_FLAG_COPY_OPAQUE;
    // WAM owns all publication trimming; libavcodec exposes skip metadata.
    context->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;
    context->max_pixels = kMaximumSoftwarePixels;
    context->max_samples = 65536;
    context->width = static_cast<int>(configuration.width);
    context->height = static_cast<int>(configuration.height);
    context->sample_rate = static_cast<int>(configuration.rate);
    wam::media::avcodec::api().av_channel_layout_default(&context->ch_layout, static_cast<int>(configuration.channels));
    if (!configuration.extradata.empty()) {
      context->extradata = static_cast<std::uint8_t*>(wam::media::avcodec::api().av_mallocz(configuration.extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
      if (!context->extradata) { fail("AvcodecExtradataAllocationFailed"); return false; }
      context->extradata_size = static_cast<int>(configuration.extradata.size());
      std::memcpy(context->extradata, configuration.extradata.data(), configuration.extradata.size());
    }
    for (auto& record : provenance) {
      record.reference = wam::media::avcodec::api().av_buffer_create(reinterpret_cast<std::uint8_t*>(&record),
          sizeof(Provenance), releaseProvenance, nullptr, 0);
      if (!record.reference) { fail("AvcodecProvenanceAllocationFailed"); return false; }
    }
    if (wam::media::avcodec::api().avcodec_open2(context, codec, nullptr) < 0) { fail("AvcodecOpenFailed"); return false; }
    return true;
  }
  void run() noexcept {
#if defined(WAM_AVCODEC_ALLOCATION_PROBE)
    AllocationProbe allocationProbe;
#endif
    allocationDomain = api().av_wam_reservation_begin(reservation.privateBytes);
    if (!allocationDomain) fail("AvcodecDecoderPrivateReservationFailed");
    const bool opened = allocationDomain && open();
    ready.store(true, std::memory_order_release);
    ready.notify_one();
    ownerWake(); // queued admission is a progress edge, not a polling obligation
    bool retainedFrame = false, retainedPacket = false, sentEos = false;
    std::int32_t scale = 0;
    while (opened) {
      // Snapshot the wake before testing any condition that can end a wait.
      const auto observed = signal.load(std::memory_order_acquire);
      if (stopping.load(std::memory_order_acquire) || error.load()) break;
#if defined(WAM_NATIVE_TEST_SEAMS)
      if (checkpoint) checkpoint(Checkpoint::Iteration);
#endif
      if (retainedFrame) {
        const auto* provenanceRecord = frame->opaque_ref
          ? reinterpret_cast<const Provenance*>(frame->opaque_ref->data) : nullptr;
        if (!provenanceRecord) { fail("AvcodecFrameProvenanceMissing"); break; }
        PacketTiming timing = provenanceRecord->timing;
        if (frame->pts != AV_NOPTS_VALUE) {
          auto exact = avcodecExactTime(frame->pts, 1, scale);
          if (!exact) { fail("AvcodecTimestampUnrepresentable"); break; }
          timing.pts = *exact;
        }
        if (frame->duration > 0) {
          auto exact = avcodecExactTime(frame->duration, 1, scale);
          if (!exact) { fail("AvcodecDurationUnrepresentable"); break; }
          timing.duration = *exact;
        }
        const auto result = [&] {
#if defined(WAM_AVCODEC_ALLOCATION_PROBE)
          AdapterProbe adapterProbe;
#endif
          return handler.receive(handler.context, *frame, timing);
        }();
        if (result == FrameResult::Failed) { fail("AvcodecFrameRefused"); break; }
        if (result == FrameResult::Backpressure) { signal.wait(observed); continue; }
        wam::media::avcodec::api().av_frame_unref(frame);
        retainedFrame = false;
        ownerWake();
      }
      const int received = wam::media::avcodec::api().avcodec_receive_frame(context, frame);
      // A picture that the decoder patched up is as good as refused: what it made
      // up would be seen up to the next key frame.
      if (received == 0 && frame->decode_error_flags != 0 && skip(AVERROR_INVALIDDATA)) {
        api().av_frame_unref(frame);
        continue;
      }
      if (received == 0) {
#if defined(WAM_AVCODEC_ALLOCATION_PROBE)
        allocationProbeFrame();
#endif
        retainedFrame = true; continue;
      }
      if (received == AVERROR_EOF) { done.store(true, std::memory_order_release); ownerWake(); break; }
      if (received != AVERROR(EAGAIN)) {
        if (!skip(received)) { fail("AvcodecReceiveFailed"); break; }
        continue;
      }
      // EOS is published after the last write. An acquired EOS must be
      // paired with a queue-tail snapshot taken after that publication.
      const bool inputEnded = eos.load(std::memory_order_acquire);
      const auto head = read.load(std::memory_order_relaxed);
      if (head < write.load(std::memory_order_acquire)) {
        auto& slot = slots[head % kPacketSlots];
        if (!retainedPacket) {
          if (!scale) {
            if (!slot.timing.pts.valid()) { fail("AvcodecPacketTimestampMissing"); break; }
            const auto divisor = std::gcd(slot.timing.pts.timescale, slot.timing.duration.timescale);
            if (divisor <= 0) { fail("AvcodecPacketDurationMissing"); break; }
            const auto common = std::int64_t(slot.timing.pts.timescale / divisor) * slot.timing.duration.timescale;
            if (common <= 0 || common > INT32_MAX) { fail("AvcodecTimeBaseUnrepresentable"); break; }
            scale = static_cast<std::int32_t>(common);
            context->pkt_timebase = AVRational{1, scale};
          }
          Provenance* record = nullptr;
          for (auto& candidate : provenance) {
            if (wam::media::avcodec::api().av_buffer_get_ref_count(candidate.reference) == 1) { record = &candidate; break; }
          }
          if (!record) { fail("AvcodecProvenanceBudgetExceeded"); break; }
          record->timing = slot.timing;
          // Refcount metadata and decoder-owned packet copies stay on this worker.
          packet->opaque_ref = wam::media::avcodec::api().av_buffer_ref(record->reference);
          if (!packet->opaque_ref) { fail("AvcodecPacketReferenceFailed"); break; }
          packet->data = reinterpret_cast<std::uint8_t*>(slot.bytes.get());
          packet->size = static_cast<int>(slot.size);
          if (!timestampTicks(slot.timing.pts, scale, packet->pts) ||
              !timestampTicks(slot.timing.dts, scale, packet->dts) ||
              !timestampTicks(slot.timing.duration, scale, packet->duration)) {
            fail("AvcodecTimestampUnrepresentable"); break;
          }
          packet->time_base = context->pkt_timebase;
          retainedPacket = true;
        }
        const int sent = wam::media::avcodec::api().avcodec_send_packet(context, packet);
        // receive EAGAIN followed by send EAGAIN violates the codec API contract.
        if (sent < 0 && !skip(sent)) { fail(sent == AVERROR(EAGAIN) ? "AvcodecSendReceiveDeadlock" : "AvcodecPacketRefused"); break; }
        wam::media::avcodec::api().av_packet_unref(packet);
        retainedPacket = false;
        bytes.fetch_sub(slot.size, std::memory_order_relaxed);
        read.store(head + 1, std::memory_order_release);
        ownerWake();
        continue;
      }
#if defined(WAM_NATIVE_TEST_SEAMS)
      if (checkpoint) checkpoint(Checkpoint::EmptyQueue);
#endif
      if (inputEnded && !sentEos) {
        if (wam::media::avcodec::api().avcodec_send_packet(context, nullptr) < 0) { fail("AvcodecDrainRefused"); break; }
        sentEos = true;
        continue;
      }
      if (sentEos) { fail("AvcodecDrainNeedsInput"); break; }
      signal.wait(observed);
    }
    wam::media::avcodec::api().av_frame_free(&frame);
    wam::media::avcodec::api().av_packet_free(&packet);
    wam::media::avcodec::api().avcodec_free_context(&context);
    for (auto& record : provenance) wam::media::avcodec::api().av_buffer_unref(&record.reference);
    if (allocationDomain) {
      const auto remaining = api().av_wam_reservation_end(allocationDomain);
      allocationDomain = nullptr;
      reservationRetired = remaining == 0;
      if (!reservationRetired) fail("AvcodecDecoderPrivateRetirementIncomplete");
    }
  }
};
DecodeWorker::DecodeWorker(FrameHandler handler, WakeHandler wake) : impl_(std::make_unique<Impl>()) {
  impl_->handler = handler; impl_->wake = wake;
}
#if defined(WAM_NATIVE_TEST_SEAMS)
void DecodeWorker::setCheckpointForTesting(std::function<void(Checkpoint)> checkpoint) {
  impl_->checkpoint = std::move(checkpoint);
}
#endif
DecodeWorker::~DecodeWorker() { close(); }
bool DecodeWorker::configure(const Configuration& configuration) {
  auto& s = *impl_;
  if (s.configurationRequested || !s.handler.receive || !configuration.generation ||
      configuration.extradata.size() > MediaSourceLimits::kHardMaximumCodecConfigurationBytes) return false;
  constexpr std::array mediaCodecs{MediaCodec::H264,MediaCodec::Mpeg4Visual,MediaCodec::Vp9,
                                   MediaCodec::Dts,MediaCodec::TrueHd,MediaCodec::Mlp};
  const auto index=static_cast<unsigned>(configuration.codec);
  if(index>=mediaCodecs.size()) { s.fail("AvcodecDecoderUnavailable"); return false; }
  const auto plan=softwareDecoderReservation(mediaCodecs[index], configuration.width, configuration.height,
      configuration.codec==Codec::Mpeg4?8:configuration.bitDepth,
      configuration.codec==Codec::Mpeg4?1:configuration.chroma, configuration.extradata.size());
  if(!plan) { s.fail("AvcodecSoftwareReferenceBudgetExceeded"); return false; }
  s.configurationRequested=true;
  s.reservation=*plan;
  if (const char* failure = s.runtime.acquire()) { s.fail(failure); return false; }
  s.configuration = configuration;
  try {
    s.extra = std::make_unique<std::byte[]>(configuration.extradata.size());
    if (!configuration.extradata.empty())
      std::memcpy(s.extra.get(), configuration.extradata.data(), configuration.extradata.size());
    s.configuration.extradata = {s.extra.get(), configuration.extradata.size()};
  } catch (...) { s.fail("AvcodecWorkerAllocationFailed"); return false; }
  bool started = false;
  {
    std::scoped_lock lock(Impl::admissionMutex);
    if (Impl::pendingCount == Impl::kMaximumPending) {
      s.fail("AvcodecWorkerBudgetExceeded"); return false;
    }
    s.queued = true;
    Impl::pending[Impl::pendingCount++] = &s;
    queuedWorkers.store(Impl::pendingCount);
    Impl::startPendingLocked();
    started = !s.queued;
  }
  // Preserve synchronous configure failure for immediately available slots.
  // Queued configurations publish readiness/failure through the existing wake.
  if (started) s.ready.wait(false);
  return !s.error.load(std::memory_order_acquire);
}
WorkerResult DecodeWorker::submit(std::span<const std::byte> bytes, PacketTiming timing) {
  auto& s = *impl_;
  if (timing.generation != s.configuration.generation || timing.epoch != s.configuration.epoch) return WorkerResult::StaleGeneration;
  if (!s.configurationRequested || bytes.empty() || bytes.size() > kPacketBytes || s.error.load() || s.eos.load() || s.stopping.load()) return WorkerResult::Failed;
  if (!s.ready.load(std::memory_order_acquire)) return WorkerResult::Backpressure;
  const auto tail = s.write.load(std::memory_order_relaxed);
  if (tail - s.read.load(std::memory_order_acquire) >= kPacketSlots) return WorkerResult::Backpressure;
  auto& slot = s.slots[tail % kPacketSlots];
  std::memcpy(slot.bytes.get(), bytes.data(), bytes.size());
  std::memset(slot.bytes.get() + bytes.size(), 0, AV_INPUT_BUFFER_PADDING_SIZE);
  slot.size = bytes.size(); slot.timing = timing;
  const auto current=s.bytes.fetch_add(bytes.size(),std::memory_order_relaxed)+bytes.size();
  if(current>s.peakBytes.load(std::memory_order_relaxed))s.peakBytes.store(current,std::memory_order_relaxed);
  s.write.store(tail + 1, std::memory_order_release);
  s.notify();
  return WorkerResult::Accepted;
}
WorkerResult DecodeWorker::endOfStream(std::uint64_t generation) {
  auto& s = *impl_;
  if (generation != s.configuration.generation) return WorkerResult::StaleGeneration;
  if (!s.configurationRequested || s.error.load() || s.stopping.load()) return WorkerResult::Failed;
  s.eos.store(true, std::memory_order_release); s.notify(); return WorkerResult::Accepted;
}
void DecodeWorker::retryOutput() noexcept { impl_->notify(); }
void DecodeWorker::close() noexcept {
  auto& s = *impl_;
  {
    std::scoped_lock lock(Impl::admissionMutex);
    s.stopping.store(true, std::memory_order_release);
    if (s.queued) {
      unsigned index = 0;
      while (index < Impl::pendingCount && Impl::pending[index] != &s) ++index;
      for (unsigned i = index + 1; i < Impl::pendingCount; ++i)
        Impl::pending[i - 1] = Impl::pending[i];
      Impl::pending[--Impl::pendingCount] = nullptr;
      queuedWorkers.store(Impl::pendingCount);
      s.queued = false;
    }
  }
  s.notify();
#if defined(WAM_NATIVE_TEST_SEAMS)
  if (s.checkpoint) s.checkpoint(Checkpoint::StopNotified);
#endif
  if (s.worker.joinable()) s.worker.join();
  s.runtime.release();
  for(auto& slot:s.slots) { slot.bytes.reset(); slot.size=0; }
  s.conversion.reset(); s.extra.reset(); s.configuration.extradata={}; s.bytes.store(0);
  {
    std::scoped_lock lock(Impl::admissionMutex);
    if (s.reservationRetired) {
      if (s.counted) { activeWorkers.fetch_sub(1); s.counted = false; }
      if (s.reserved) { reservedBytes.fetch_sub(s.reserved); s.reserved=0; }
    }
    Impl::startPendingLocked();
  }
}
bool DecodeWorker::hasCapacity() const noexcept {
  const auto& s = *impl_;
  return s.ready.load() && !s.stopping.load() && !s.eos.load() && !s.error.load() &&
      s.write.load() - s.read.load() < kPacketSlots;
}
bool DecodeWorker::drained() const noexcept { return impl_->done.load(std::memory_order_acquire); }
std::size_t DecodeWorker::queuedPackets() const noexcept {
  return static_cast<std::size_t>(impl_->write.load(std::memory_order_acquire)-impl_->read.load(std::memory_order_acquire));
}
std::uint64_t DecodeWorker::compressedBytes() const noexcept { return impl_->bytes.load(std::memory_order_relaxed); }
std::uint64_t DecodeWorker::peakCompressedBytes() const noexcept { return impl_->peakBytes.load(std::memory_order_relaxed); }
std::span<std::byte> DecodeWorker::conversionStorage() noexcept {
  return {impl_->conversion.get(),impl_->conversion?impl_->reservation.conversionBytes:0};
}
std::uint64_t DecodeWorker::reservedProcessBytes() noexcept { return reservedBytes.load(); }
unsigned DecodeWorker::reservedWorkers() noexcept { return activeWorkers.load(); }
unsigned DecodeWorker::pendingWorkers() noexcept { return queuedWorkers.load(); }
unsigned DecodeWorker::peakReservedWorkers() noexcept { return peakWorkers.load(); }
const char* DecodeWorker::failure() const noexcept { return impl_->error.load(std::memory_order_acquire); }
std::uint32_t DecodeWorker::invalidPackets() const noexcept { return impl_->invalid.load(std::memory_order_acquire); }
}
