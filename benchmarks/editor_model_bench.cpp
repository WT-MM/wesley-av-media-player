// Headless production parser, edit/undo and writer. Count heap calls in the
// operations as well as time so a busy CI host can enforce a stable budget.
#include "editor/timeline.hpp"
#include "editor/export_plan.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <new>

namespace {
std::size_t allocations;
}

void* operator new(std::size_t bytes) {
  if (void* p = std::malloc(bytes ? bytes : 1)) {
    ++allocations;
    return p;
  }
  throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

namespace {
using namespace wam::editor;

Timeline fixture(int clips, int lanes) {
  Timeline t;
  t.next_id = 2;
  t.media.push_back(Media{1, "/synthetic/video.mp4", 6*kTicksPerSecond, true, false, 320, 180});
  for (int lane = 0; lane < lanes; ++lane) {
    auto& track = t.tracks.emplace_back();
    track.id = t.next_id++;
    for (int i = 0; i < clips / lanes + (lane < clips % lanes); ++i)
      track.clips.push_back(Clip{t.next_id++, 1, 0, 4*kTicksPerSecond, i*5*kTicksPerSecond});
  }
  return t;
}

template<class F>
std::size_t measure(const char* op, F run) {
  const auto initial = allocations;
  const auto start = std::chrono::steady_clock::now();
  if (!run()) {
    std::fprintf(stderr, "operation refused: %s\n", op);
    std::exit(1);
  }
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  const auto count = allocations - initial;
  std::printf(" %s=%.3fms/%zu", op, ms, count);
  if ((std::string_view(op) == "trim" || std::string_view(op) == "undo" ||
       std::string_view(op) == "head trim" || std::string_view(op) == "ripple head" ||
       std::string_view(op) == "ripple" || std::string_view(op) == "insert" ||
       std::string_view(op) == "lift" || std::string_view(op) == "ripple delete") && count > 64) {
    std::fprintf(stderr, "local edit allocated %zu times (budget 64)\n", count);
    std::exit(1);
  }
  return count;
}
}

int main() {
  Clip keyed;
  keyed.keys[std::size_t(KeyParam::Gain)] = {{0, -600, true}, {kTicksPerSecond, 0, false}};
  if (measure("keyed playback", [&] {
        return keyedAt(keyed, KeyParam::Gain, kTicksPerSecond / 2) == -300;
      }) != 0) {
    std::fputs("key interpolation allocated during playback\n", stderr);
    return 1;
  }
  std::puts("");
  for (int clips : {10, 1000, 20000}) {
    for (int lanes : {4, 16, 64}) {
      const auto input = serialize(fixture(clips, lanes));
      Project p;
      std::printf("%d clips %d tracks", clips, lanes);
      measure("parse", [&] {
        auto t = parse(input);
        if (t) p.reset(std::move(*t));
        return bool(t);
      });
      const auto id = p.timeline().tracks[0].clips.front().id;
      measure("trim", [&] { return p.trimEnd(id, 3*kTicksPerSecond) && p.editedTrack() == 0; });
      measure("undo", [&] { return p.undo() && p.editedTrack() == 0; });
      measure("head trim", [&] { return p.trimStart(id, kTicksPerSecond); });
      if (!p.undo()) return 1;
      measure("ripple head", [&] { return p.rippleTrimStart(id, kTicksPerSecond); });
      if (!p.undo()) return 1;
      measure("ripple", [&] { return p.rippleTrimEnd(id, -kTicksPerSecond); });
      measure("insert", [&] { return p.appendClip(0, 1, 0, kTicksPerSecond).has_value(); });
      const auto lane = [&]() -> const Track& { return p.timeline().tracks.front(); };
      const auto original = lane().clips.front();
      const auto following = lane().clips[1];
      for (const bool ripple : {false, true}) {
        measure(ripple ? "ripple delete" : "lift", [&] {
          return p.removeClips({id}, ripple) && !p.findClip(id);
        });
        if (lane().clips.front().id != following.id ||
            lane().clips.front().start != following.start - (ripple ? original.duration() : 0)) return 1;
        if (!p.undo() || !p.clip(id) || *p.clip(id) != original || lane().clips[1] != following) return 1;
      }
      measure("serialize", [&] { return !serialize(p.timeline()).empty(); });
      std::puts("");
    }
  }
}
