#include "media/avcodec/decode_worker.hpp"
#include "platform/macos/software_avcodec_audio_backend.hpp"
#include "support/expect.hpp"
#include "support/process_wait.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <fstream>
#include <latch>
#include <string_view>
#include <vector>

using namespace wam::media::avcodec;
using namespace wam::macos;
using namespace std::chrono_literals;

namespace {
using Checkpoint = DecodeWorker::Checkpoint;

FrameResult countFrame(void* context, const AVFrame&, const PacketTiming&) noexcept {
  if (context) ++*static_cast<std::atomic<unsigned>*>(context);
  return FrameResult::Accepted;
}

Configuration dtsConfiguration() {
  Configuration config;
  config.codec = Codec::Dts;
  config.rate = 48000;
  config.channels = 2;
  return config;
}

void closeIdleWorker() {
  std::latch entered(1), stopNotified(1);
  DecodeWorker worker({countFrame, nullptr});
  worker.setCheckpointForTesting([&](Checkpoint point) {
    if (point == Checkpoint::Iteration && !entered.try_wait()) {
      entered.count_down();
      stopNotified.wait();
    }
    if (point == Checkpoint::StopNotified && !stopNotified.try_wait())
      stopNotified.count_down();
  });
  REQUIRE(worker.configure(dtsConfiguration()));
  entered.wait();
  worker.close();  // CTest bounds the join if the stop wake is lost.
}

std::vector<std::byte> firstPacket(const char* path) {
  std::ifstream input(path, std::ios::binary);
  std::uint32_t count{}, size{};
  input.read(reinterpret_cast<char*>(&count), sizeof(count));
  input.read(reinterpret_cast<char*>(&size), sizeof(size));
  REQUIRE(input && count && size && size <= DecodeWorker::kPacketBytes);
  std::vector<std::byte> bytes(size);
  REQUIRE(input.read(reinterpret_cast<char*>(bytes.data()), size));
  return bytes;
}

void drainFinalPacket(const std::vector<std::byte>& bytes) {
  std::latch empty(1), submitted(1);
  std::atomic<unsigned> frames{};
  DecodeWorker worker({countFrame, &frames});
  worker.setCheckpointForTesting([&](Checkpoint point) {
    if (point == Checkpoint::EmptyQueue && !empty.try_wait()) {
      empty.count_down();
      submitted.wait();
    }
  });
  REQUIRE(worker.configure(dtsConfiguration()));
  empty.wait();
  REQUIRE(worker.submit(bytes, {{0,48000}, {0,48000}, {512,48000}, 1, 1}) ==
          WorkerResult::Accepted);
  REQUIRE(worker.endOfStream(1) == WorkerResult::Accepted);
  submitted.count_down();
  REQUIRE(waitUntil([&] { return worker.drained() || worker.failure(); }, 5s));
  EXPECT(worker.drained());
  EXPECT(worker.queuedPackets() == 0);
  EXPECT(frames.load() == 1);
}

void decodeAfterQueuedAdmission(const std::vector<std::byte>& bytes) {
  std::array<std::unique_ptr<DecodeWorker>, wam::media::kNativeSoftwareProcessWorkers> active;
  for (auto& slot : active) {
    slot = std::make_unique<DecodeWorker>(FrameHandler{countFrame, nullptr});
    REQUIRE(slot->configure(dtsConfiguration()));
  }
  SoftwareAvcodecAudioBackend audio(Codec::Dts);
  NativeAudioBackendConfiguration config;
  config.input.sampleRate = config.outputSampleRate = 48000;
  config.input.channels = config.outputChannels = 2;
  config.input.framesPerPacket = 512;
  std::string error;
  REQUIRE(audio.configure(config, &error));
  REQUIRE(DecodeWorker::pendingWorkers() == 1);
  active.front().reset();

  NativeAudioPacketDescription packet{};
  packet.byteSize = static_cast<unsigned>(bytes.size());
  NativeAudioBackendInput input;
  input.bytes = bytes;
  input.packets = {&packet, 1};
  std::array<float, 1024> output{};
  REQUIRE(waitUntil([&] {
    const auto result = audio.convert(input, output);
    REQUIRE(!result.failed);
    return result.consumedPackets == 1;
  }, 5s));
  REQUIRE(waitUntil([&] {
    const auto result = audio.convert({}, output);
    REQUIRE(!result.failed);
    return result.producedFrames == 512;
  }, 5s));
}
} // namespace

int main(int argc, char** argv) {
  REQUIRE(argc == 3);
  const std::string_view operation(argv[1]);
  if (operation == "close") closeIdleWorker();
  else if (operation == "eos") drainFinalPacket(firstPacket(argv[2]));
  else if (operation == "queued_audio") decodeAfterQueuedAdmission(firstPacket(argv[2]));
  else return 2;
  return failures == 0 ? 0 : 1;
}
