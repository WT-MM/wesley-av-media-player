#include <mpv/client.h>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <chrono>
// slow <film> [-option value]...: five seeks, paused, one at a time, and what
// libmpv says to each: the reply, SEEK, PLAYBACK_RESTART, and where it is then.
int main(int n, char** v) {
  mpv_handle* m = mpv_create();
  for (auto [k, o] : {std::pair{"vo", "null"}, {"ao", "null"}, {"keep-open", "yes"}, {"config", "no"}, {"pause", "yes"}}) mpv_set_option_string(m, k, o);
  for (int i = 2; i + 1 < n && v[i][0] == '-'; i += 2) mpv_set_option_string(m, v[i] + 1, v[i + 1]);
  mpv_initialize(m);
  mpv_observe_property(m, 1, "time-pos", MPV_FORMAT_DOUBLE);
  const char* load[] = {"loadfile", v[1], nullptr}; mpv_command(m, load);
  const double to[] = {17.376, 10.97, 5.3, 20, 1}; int k = -1; auto t0 = std::chrono::steady_clock::now(); double quiet = 0;
  const auto ms = [&] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(); };
  bool loaded = false; double last = 0;
  for (;;) {
    mpv_event* e = mpv_wait_event(m, 0.05);
    if (e->event_id == MPV_EVENT_FILE_LOADED) loaded = true;
    if (e->event_id == MPV_EVENT_NONE) { if (loaded && ms() - last > 900) { if (++k == 5) break; double x = to[k]; t0 = std::chrono::steady_clock::now(); last = 0; std::printf("seek to %.3f:", x); mpv_set_property_async(m, k + 1, "time-pos", MPV_FORMAT_DOUBLE, &x); } continue; }
    if (k < 0) { last = ms(); continue; }
    const char* what = e->event_id == MPV_EVENT_SEEK ? "SEEK" : e->event_id == MPV_EVENT_PLAYBACK_RESTART ? "RESTART" : e->event_id == MPV_EVENT_SET_PROPERTY_REPLY ? "reply" : e->event_id == MPV_EVENT_PROPERTY_CHANGE ? "pos" : nullptr;
    if (!what) continue;
    double p = -1; mpv_get_property(m, "time-pos", MPV_FORMAT_DOUBLE, &p); last = ms();
    std::printf(" %s@%.0fms(%.3f)", what, last, p);
    if (e->event_id == MPV_EVENT_PLAYBACK_RESTART) std::printf("\n   ");
  }
  std::printf("\n"); mpv_terminate_destroy(m);
}
