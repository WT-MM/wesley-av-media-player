// memory <core.dylib> [cores=200] [length=3000] [seed=1]: what one core keeps.
//
// Many cores do the same in step, and the process' footprint is divided by their
// number, because not every language takes its memory from malloc. First one core
// does it all and is freed, so that what a library sets up once does not count.
#include <mach/mach.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "arm.hpp"
#include "walk.hpp"
#include "world.hpp"

using namespace app_core;

namespace {

std::uint64_t footprint() {
  task_vm_info_data_t info{};
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count);
  return info.phys_footprint;
}

// A file that plays, with a few tracks: what a window holds most of the time.
Tape rest(const Arm& arm) {
  Core core(arm, false);
  Tape tape;
  const auto send = [&](const Event& event) { core.send(event); tape.push_back({event, core.said()}); };
  const std::string film = "/v/film.mkv";
  send(event::Open{source(film), {}, 0, {}});
  const std::uint64_t session = core.told()->session;
  send(event::Opened{session, 1, 0, {Engine::Native, 7200, 7199.9, 1920, 1080, 1920, 1080, 0, false, 1, {}, false, false, false, false}});
  std::vector<AudioTrack> audio;
  std::vector<TextTrack> text;
  for (std::uint64_t i = 0; i != 5; ++i) {
    audio.push_back({i + 1, i == 0, 1000, "en"});
    text.push_back({{Origin::File, 100 + i, ""}, i == 3, false, false, false, 1000, "en"});
  }
  send(event::Tracks{film, true, audio, text, {0, 600, 1200}});
  for (int i = 0; i != 100; ++i) send(event::At{session, i * 0.2, 0.04});
  return tape;
}

struct Peak { double last, most; };
// Each number is bytes for one core, over what there was before the first was made.
Peak play(const Arm& arm, const Tape& tape, std::size_t cores) {
  std::vector<Bytes> messages;
  for (const Beat& beat : tape) messages.push_back(pack(beat.event));
  Bytes into(1 << 20);
  std::vector<std::uint64_t> all(cores);
  const std::uint64_t before = footprint();
  std::uint64_t most = before;
  for (auto& each : all) each = arm.make();
  for (const Bytes& message : messages) {
    for (const std::uint64_t each : all)
      if (arm.send(each, message.data(), message.size(), into.data(), into.size()) <= 0) std::printf("refused\n"), std::exit(1);
    most = std::max(most, footprint());
  }
  const std::uint64_t last = footprint();
  for (const std::uint64_t each : all) arm.free(each);
  const auto share = [&](std::uint64_t now) { return (static_cast<double>(now) - static_cast<double>(before)) / static_cast<double>(cores); };
  return {share(last), share(most)};
}

}  // namespace

int main(int count, char** words) {
  if (count < 2) return std::fprintf(stderr, "memory <core.dylib> [cores=] [length=] [seed=]\n"), 2;
  std::size_t cores = 200, length = 3000, seed = 1;
  for (int i = 2; i != count; ++i) {
    if (std::strncmp(words[i], "cores=", 6) == 0) cores = std::strtoull(words[i] + 6, nullptr, 10);
    if (std::strncmp(words[i], "length=", 7) == 0) length = std::strtoull(words[i] + 7, nullptr, 10);
    if (std::strncmp(words[i], "seed=", 5) == 0) seed = std::strtoull(words[i] + 5, nullptr, 10);
  }
  const Arm arm(words[1]);
  Tape walk;
  if (const auto wrong = run(arm, walkFor(seed, length), &walk); !wrong.empty()) return std::printf("%s\n", wrong.c_str()), 1;
  const Tape still = rest(arm);
  play(arm, walk, 1);
  play(arm, still, 1);
  const Peak at_rest = play(arm, still, cores), walked = play(arm, walk, cores);
  std::printf("%.1f KB at rest, %.1f KB at most over a walk of %zu events, %.1f KB at its end\n", at_rest.last / 1024, walked.most / 1024, walk.size(), walked.last / 1024);
}
