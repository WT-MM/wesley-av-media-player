// end <film> <ao>: what libmpv says around the end of a film, second by second.
// `eof-reached` comes when all is decoded, `pause` (set by keep-open) when all
// is heard. Also prints every change of the duration. ao=null plays in real time.
#include <mpv/client.h>
#include <cstdio>
#include <utility>
#include <chrono>
int main(int, char** v) {
  mpv_handle* m = mpv_create();
  for (auto [k, o] : {std::pair{"vo", "null"}, {"ao", v[2]}, {"keep-open", "yes"}, {"config", "no"}, {"volume", "0"}}) mpv_set_option_string(m, k, o);
  mpv_initialize(m);
  mpv_observe_property(m, 1, "time-pos", MPV_FORMAT_DOUBLE); mpv_observe_property(m, 2, "eof-reached", MPV_FORMAT_FLAG); mpv_observe_property(m, 3, "pause", MPV_FORMAT_FLAG);
  mpv_observe_property(m, 4, "core-idle", MPV_FORMAT_FLAG); mpv_observe_property(m, 5, "duration", MPV_FORMAT_DOUBLE); mpv_observe_property(m, 6, "audio-pts", MPV_FORMAT_DOUBLE);
  const char* load[] = {"loadfile", v[1], nullptr}; mpv_command(m, load);
  const auto t0 = std::chrono::steady_clock::now(); double pos = 0, sound = 0, duration = 0; bool seen = false;
  std::printf("%s:", v[1]);
  while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(7)) {
    mpv_event* e = mpv_wait_event(m, 0.1);
    if (e->event_id == MPV_EVENT_FILE_LOADED) { double d = -1; int r = mpv_get_property(m, "duration", MPV_FORMAT_DOUBLE, &d); std::printf(" loaded(duration asked %.3f)", r < 0 ? -1 : d); }
    if (e->event_id != MPV_EVENT_PROPERTY_CHANGE) continue;
    auto* p = static_cast<mpv_event_property*>(e->data); const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (e->reply_userdata == 1 && p->format == MPV_FORMAT_DOUBLE) { pos = *(double*)p->data; if (seen) std::printf(" pos %.2f", pos); }
    if (e->reply_userdata == 6 && p->format == MPV_FORMAT_DOUBLE) sound = *(double*)p->data;
    if (e->reply_userdata == 5 && p->format == MPV_FORMAT_DOUBLE) { const double d = *(double*)p->data; if (duration && d != duration) std::printf(" DURATION %.3f->%.3f", duration, d); duration = d; }
    if (p->format == MPV_FORMAT_FLAG) { const int f = *(int*)p->data; const char* n[] = {"", "", "eof-reached", "pause", "core-idle"}; if (e->reply_userdata == 2 && f) seen = true; if (t > 1) std::printf("\n   %.2fs %s=%d (pos %.2f, sound %.2f of %.2f)", t, n[e->reply_userdata], f, pos, sound, duration); }
  }
  std::printf("\n"); mpv_terminate_destroy(m);
}
