// probe <film> <seeks> <seed> <paused> : does an adapter know which seek landed?
// A seek is set_property_async(time-pos) with its number. Claim: after the
// reply with number n, the first SEEK and then the first PLAYBACK_RESTART are
// those of n or of a newer one, and the position is then its target.
#include <mpv/client.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <chrono>
using Clock = std::chrono::steady_clock;
int main(int, char** v) {
  mpv_handle* m = mpv_create();
  for (auto [k, o] : {std::pair{"vo", "null"}, {"ao", "null"}, {"keep-open", "yes"}, {"config", "no"}, {"terminal", "no"}, {"input-default-bindings", "no"}}) mpv_set_option_string(m, k, o);
  if (v[4][0] == '1') mpv_set_option_string(m, "pause", "yes");
  mpv_initialize(m);
  mpv_observe_property(m, 1, "time-pos", MPV_FORMAT_DOUBLE);
  mpv_observe_property(m, 2, "eof-reached", MPV_FORMAT_FLAG);
  const char* load[] = {"loadfile", v[1], nullptr};
  mpv_command(m, load);
  std::mt19937 dice(std::atoi(v[3]));
  const int total = std::atoi(v[2]);
  std::map<int, double> target;
  int sent = 0, replied = 0, sought = 0, landed = 0;  // numbers
  bool loaded = false;
  double duration = 20, last_at = -1;
  int ok = 0, replaced = 0, off = 0, stray = 0, old_at = 0, at_while = 0, no_seek_event = 0, silent = 0, restarts = 0, seeks = 0;
  double worst = 0;
  auto next = Clock::now(), sent_at = next;
  const auto give_up = Clock::now() + std::chrono::seconds(100);
  while ((landed < total || sent < total) && Clock::now() < give_up) {
    const auto now = Clock::now();
    if (loaded && sent < total && now >= next) {
      // Mostly one at a time; at times three in a hurry.
      double to = std::uniform_real_distribution<>(0, duration)(dice);
      if (dice() % 10 == 0) to = duration;
      if (dice() % 15 == 0 && sent) to = target[sent];  // the same place again
      target[++sent] = to;
      mpv_set_property_async(m, sent, "time-pos", MPV_FORMAT_DOUBLE, &to);
      const int wait[] = {0, 1, 3, 10, 30, 80, 200};
      next = now + std::chrono::milliseconds(wait[dice() % 7]);
      sent_at = now;
    }
    if (sent > landed && now - sent_at > std::chrono::seconds(3)) { ++silent; std::printf("  seek %d to %.3f: no answer after 3 s (reply %d, SEEK %d, pos %.3f)\n", sent, target[sent], replied, sought, last_at); landed = sent; sent_at = now; }
    mpv_event* e = mpv_wait_event(m, 0.002);
    switch (e->event_id) {
      case MPV_EVENT_FILE_LOADED: loaded = true; mpv_get_property(m, "duration", MPV_FORMAT_DOUBLE, &duration); next = Clock::now() + std::chrono::milliseconds(300); break;
      case MPV_EVENT_SET_PROPERTY_REPLY: replied = std::max(replied, int(e->reply_userdata)); if (e->error) std::printf("  seek %d refused: %s\n", int(e->reply_userdata), mpv_error_string(e->error)); break;
      case MPV_EVENT_SEEK: ++seeks; sought = replied; break;
      case MPV_EVENT_PLAYBACK_RESTART: {
        ++restarts;
        double pos = -1; mpv_get_property(m, "time-pos", MPV_FORMAT_DOUBLE, &pos);
        if (!sent) break;
        if (sought <= landed) { ++stray; break; }
        // It answers `sought`, the newest that was replied to before the SEEK.
        const double want = std::min(target[sought], duration);
        const double miss = std::fabs(pos - want);
        // While a newer one is on its way the position may be that one's already.
        bool newer = false; for (int i = sought; i <= sent; ++i) newer |= std::fabs(pos - std::min(target[i], duration)) < 0.15;
        if (miss < 0.15) ++ok; else if (newer) ++ok; else { ++off; worst = std::max(worst, miss); if (off < 6) std::printf("  seek %d (of %d sent) to %.3f landed at %.3f\n", sought, sent, want, pos); }
        replaced += sought - landed - 1;
        landed = sought;
        break;
      }
      case MPV_EVENT_PROPERTY_CHANGE: {
        auto* p = static_cast<mpv_event_property*>(e->data);
        if (e->reply_userdata == 1 && p->format == MPV_FORMAT_DOUBLE) {
          last_at = *static_cast<double*>(p->data);
          if (sent > landed) { ++at_while; if (std::fabs(last_at - std::min(target[sent], duration)) > 0.3) ++old_at; }
        }
        break;
      }
      default: break;
    }
  }
  std::printf("%-6s %s: %d seeks, %d answered at the right place, %d replaced by a newer one, %d elsewhere (worst %.2f s), %d never answered; %d SEEK, %d RESTART, %d of them nobody's; %d positions while one waited, %d of those from before\n",
              strrchr(v[1], '/') ? strrchr(v[1], '/') + 1 : v[1], v[4][0] == '1' ? "paused " : "playing", sent, ok, replaced, off, worst, silent, seeks, restarts, stray, at_while, old_at);
  mpv_terminate_destroy(m);
}
