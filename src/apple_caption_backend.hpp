#pragma once
#include "caption_backend.hpp"
#include "caption_patience.hpp"
#include "wamkit/include/WAMKit/WAMCaption.h"
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace wam {
// One WAMCaption operation at a time. Each begins a new generation; events
// from any other generation are dropped, and await() ends the operation, so
// its events and result never outlive it.
class AppleCaptionBackend final : public CaptionBackend {
public:
  AppleCaptionBackend() : session_(wam_caption_create_v1(event, state_)) {}
  // A session that does not finish in time is waited for by a thread of its
  // own, for as long as it takes.
  ~AppleCaptionBackend() override {
    finish();
    if (!stuck_) {
      release(session_, state_);
      return;
    }
    ++left_behind_;
    std::thread([session = session_, state = state_] {
      std::unique_lock lock(state->mutex);
      state->changed.wait(lock, [&] { return state->operation->result.has_value(); });
      lock.unlock();
      release(session, state);
      --left_behind_;
    }).detach();
  }
  // Sessions still waited for. What one of them gives back when it lets go, the
  // reservation of its language, a new one may be using: none is begun before.
  static int leftBehind() noexcept { return left_behind_; }
  CaptionCapabilities capabilities(const std::string& locale) override {
    const auto generation = begin({});
    wam_caption_query_v1(session_, generation, locale.c_str());
    auto done = await(generation);
    // A failed query reports Apple unavailable, never an earlier answer.
    if (!done.result.succeeded || !done.capabilities) return {};
    return *done.capabilities;
  }
  std::future<CaptionBackendResult> prepare(bool consent,
                                            CaptionBackendEvents events) override {
    const auto generation = begin(std::move(events));
    wam_caption_prepare_v1(session_, generation, consent);
    return std::async(std::launch::async,
                      [this, generation] { return await(generation).result; });
  }
  std::future<CaptionBackendResult> start(const std::filesystem::path& wav,
      const std::filesystem::path& staging, CaptionBackendEvents events) override {
    const auto generation = begin(std::move(events));
    wam_caption_start_v1(session_, generation, wav.string().c_str());
    return std::async(std::launch::async, [this, generation, staging] {
      auto done = await(generation);
      if (!done.result.succeeded) return done.result;
      std::vector<media::subtitles::Cue> cues;
      for (const auto& s : done.segments) if (s.final) cues.push_back(cueFrom(s));
      if (!writeSubRip(staging, cues)) return CaptionBackendResult{false,kCaptionsCutOff};
      return done.result;
    });
  }
  void cancel() noexcept override { wam_caption_cancel_v1(session_); }
  void giveUp() override { stuck_ = true; begin({}); }
  // Asked once in a session's life: with its answer the session is released,
  // and a second answer would find nothing left to tell.
  void finish() override {
    if (!std::exchange(asked_to_finish_, true))
      wam_caption_finish_v1(session_, begin({}));
    Patience patience(kCancelPatience);
    std::unique_lock lock(state_->mutex);
    while (!stuck_ && !state_->operation->result) {
      state_->changed.wait_for(lock, std::chrono::milliseconds(20));
      stuck_ = patience.over() && !state_->operation->result;
    }
  }
private:
  struct Operation {
    uint64_t generation = 0;
    CaptionBackendEvents events;
    std::vector<CaptionSegment> segments;
    std::optional<CaptionCapabilities> capabilities;
    // Set by the operation's terminal event.
    std::optional<CaptionBackendResult> result;
  };
  struct Completed {
    CaptionBackendResult result;
    std::optional<CaptionCapabilities> capabilities;
    std::vector<CaptionSegment> segments;
  };
  // All that a session's events touch.
  struct State {
    std::mutex mutex;
    std::condition_variable changed;
    uint64_t generation = 0;
    std::optional<Operation> operation;
  };
  static void release(wam_caption_session_v1 session, State* state) {
    wam_caption_release_v1(session);
    delete state;
  }
  uint64_t begin(CaptionBackendEvents events) {
    std::lock_guard lock(state_->mutex);
    state_->operation = Operation{++state_->generation, std::move(events), {}, {}, {}};
    state_->changed.notify_all();
    return state_->generation;
  }
  // Ends the operation and hands back what it produced. An operation
  // superseded by a later begin() reports failure.
  Completed await(uint64_t generation) {
    std::unique_lock lock(state_->mutex);
    auto& operation = state_->operation;
    state_->changed.wait(lock, [&] {
      return !operation || operation->generation != generation || operation->result;
    });
    if (!operation || operation->generation != generation) return {};
    Completed done{std::move(*operation->result),
                   std::move(operation->capabilities),
                   std::move(operation->segments)};
    operation.reset();
    return done;
  }
  static void event(void* context, uint64_t generation, int32_t kind,
      double start, double end, double progress, int32_t flags, const char* text) noexcept {
    auto& state = *static_cast<State*>(context);
    try {
      std::lock_guard lock(state.mutex);
      if (!state.operation || generation != state.operation->generation) return;
      Operation& operation = *state.operation;
      if (operation.result) return;
      if (kind == WAM_CAPTION_SEGMENT) {
        CaptionSegment segment{start,end,text ? text : "",flags == 1};
        reviseCaptionSegments(operation.segments,segment);
        if (operation.events.segment) operation.events.segment(std::move(segment));
      } else if (kind == WAM_CAPTION_PROGRESS) {
        if (operation.events.progress) operation.events.progress(float(progress),text ? text : "");
      } else {
        if (kind == WAM_CAPTION_CAPABILITIES)
          operation.capabilities = CaptionCapabilities{bool(flags&1),bool(flags&2),bool(flags&4),-1,text ? text : ""};
        operation.result = CaptionBackendResult{kind != WAM_CAPTION_ERROR && kind != WAM_CAPTION_CANCELLED, text ? text : ""};
        state.changed.notify_all();
      }
    } catch (...) {
      // No exception may unwind through Swift. Allocation failure is terminal.
      std::lock_guard lock(state.mutex);
      if (state.operation && generation == state.operation->generation)
        state.operation->result = CaptionBackendResult{};
      state.changed.notify_all();
    }
  }
  State* const state_ = new State;
  wam_caption_session_v1 session_;
  std::atomic<bool> stuck_{false};
  bool asked_to_finish_ = false;
  static inline std::atomic<int> left_behind_{0};
};
}
