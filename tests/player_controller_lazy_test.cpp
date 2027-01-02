#include "fakes/mpv_runtime/injected_mpv_runtime.hpp"
#include "qt/app_settings.hpp"
#include "qt/player_controller.hpp"
#include "qt/player_core_p.hpp"
#include "qt/subtitle_sources.hpp"

#include "support/expect.hpp"
#include "support/process_wait.hpp"

#include <QCoreApplication>
#include <QTemporaryDir>
#include <QEventLoop>
#include <QTimer>
#include <QThread>
#include <QUrl>
#include <QtEndian>

#include <mpv/client.h>

#include <chrono>
#include <clocale>
#include <cmath>
#include <utility>
#include <vector>
#include <variant>
#include <type_traits>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <string_view>
#include <thread>

#include "support/player_controller_access.hpp"


namespace {

bool nearlyEqual(double left, double right, double epsilon = 0.0005) {
  return std::abs(left - right) <= epsilon;
}

template <typename Predicate>
bool processEventsUntil(
    Predicate predicate,
    std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) {
  return waitUntil([&] {
    QCoreApplication::processEvents(QEventLoop::AllEvents);
    return predicate();
  }, timeout);
}

double readDouble(mpv_handle *handle, const char *name) {
  double value = 0.0;
  const int result = mpv_get_property(handle, name, MPV_FORMAT_DOUBLE, &value);
  expect(result >= 0, name);
  return value;
}

bool readFlag(mpv_handle *handle, const char *name) {
  int value = 0;
  const int result = mpv_get_property(handle, name, MPV_FORMAT_FLAG, &value);
  expect(result >= 0, name);
  return value != 0;
}

// mpv, paused on a slow file. Selecting a subtitle track waits 50 ms for its
// line, which can be read some time after that; nothing reports that it can.
// Or mpv misses the track: it answers at once (not when the Mac is busy), and
// never has the line.
struct SlowSubtitleMpv {
  static inline std::chrono::steady_clock::time_point selected;
  static inline int selections = 0;
  static inline int asked = 0;
  static inline bool line = true;
  static inline int misses = 0;
  static inline bool busy = false;
  static inline std::chrono::milliseconds reads{450};

  static int setProperty(mpv_handle *handle, const char *name, mpv_format format, void *data) {
    if (std::string_view(name) == "sid") {
      selected = std::chrono::steady_clock::now();
      if (++selections > misses || busy)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return mpv_set_property(handle, name, format, data);
  }
  static char *getPropertyString(mpv_handle *handle, const char *name) {
    if (std::string_view(name) != "sub-text")
      return mpv_get_property_string(handle, name);
    ++asked;
    const bool read = selections > misses &&
                      std::chrono::steady_clock::now() - selected >= reads;
    // Through an unused option of this mpv, so that mpv_free can free it.
    mpv_set_property_string(handle, "term-title", line && read ? "Slow line" : "");
    return mpv_get_property_string(handle, "term-title");
  }
  static std::shared_ptr<const wam::playback::mpv::MpvRuntime> runtime() {
    return wam::playback::mpv::makeInjectedLinkedMpvRuntime(
        &setProperty, &getPropertyString);
  }
};

// An mpv that is at its end and has paused itself, and did not say so.
struct EndedMpv {
  static inline bool ended = false;
  static int getProperty(mpv_handle *handle, const char *name, mpv_format format, void *data) {
    if (!ended || (std::string_view(name) != "pause" && std::string_view(name) != "eof-reached"))
      return mpv_get_property(handle, name, format, data);
    *static_cast<int *>(data) = 1;
    return 0;
  }
};

// mpv's track list of a Blu-ray stream: a picture, then DTS and AC-3.
struct TwoSoundsMpv {
  static inline std::vector<std::int64_t> chosen;
  static inline bool listed = false;
  static int setProperty(mpv_handle *handle, const char *name, mpv_format format, void *data) {
    if (std::string_view(name) != "aid")
      return mpv_set_property(handle, name, format, data);
    chosen.push_back(*static_cast<std::int64_t *>(data));
    return 0;
  }
  static char *getPropertyString(mpv_handle *handle, const char *name) {
    static const std::map<std::string_view, const char *> list{
        {"file-format", "mpegts"}, {"track-list/0/type", "video"}, {"track-list/1/type", "audio"}, {"track-list/2/type", "audio"},
        {"track-list/1/id", "1"}, {"track-list/1/ff-index", "1"}, {"track-list/1/src-id", "4352"},
        {"track-list/2/id", "2"}, {"track-list/2/ff-index", "2"}, {"track-list/2/src-id", "4353"}};
    const auto entry = list.find(name);
    if (!listed || entry == list.end())
      return mpv_get_property_string(handle, name);
    // Through an unused option of this mpv, so that mpv_free can free it.
    mpv_set_property_string(handle, "term-title", entry->second);
    return mpv_get_property_string(handle, "term-title");
  }
};

}  // namespace

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  {
    wam::qt::CaptionLiveBridge bridge;
    int notifications = 0;
    QObject::connect(&bridge, &wam::qt::CaptionLiveBridge::available, &app, [&] {
      ++notifications;
      expect(QThread::currentThread()==app.thread(), "caption events are queued to UI");
    }, Qt::QueuedConnection);
    std::thread producer([&] {
      for (int i=0;i<1000;++i)
        bridge.publish({});
    });
    producer.join();
    expect(notifications==0, "caption worker cannot call UI directly");
    QCoreApplication::processEvents();
    expect(notifications==1 && bool(bridge.latest), "caption event queue is coalesced");
  }
  {
    // A timeline sweep belongs to the media it was sweeping: opening another
    // file ends it, so its settle cannot seek the new file to the old target.
    QTemporaryDir dir;
    wam::StateStore store(std::filesystem::path(dir.path().toStdString()) / "state.tsv");
    wam::qt::AppSettings settings(store);
    wam::qt::PlayerController controller;
    controller.bindSettings(settings);
    wam::qt::PlayerControllerTestAccess::setSource(
        controller, QUrl::fromLocalFile(dir.path() + QStringLiteral("/a.mp4")));
    expect(controller.scrollGesture(-200.0, 0.0, 0.0, 0.0, false, 2) == 2 &&
               controller.scrollGestureActive(),
           "a horizontal scroll opens a timeline sweep");
    static_cast<void>(controller.open(QUrl::fromLocalFile(dir.path() + QStringLiteral("/b.mp4"))));
    expect(!controller.scrollGestureActive(), "opening another file ends the sweep");
  }
  {
    // A track load superseded by a sidecar selection must not
    // deliver its result afterwards: the cancel retires its generation.
    QTemporaryDir dir;
    const std::filesystem::path sidecar =
        std::filesystem::path(dir.path().toStdString()) / "cue.srt";
    std::ofstream(sidecar) << "1\n00:00:00,000 --> 00:00:10,000\nSidecar\n";
    wam::qt::SubtitleSources tracks;
    wam::qt::SubtitleSources::Source embedded;
    embedded.label = QStringLiteral("Embedded");
    embedded.mp4Track = 1;
    embedded.filePath = std::filesystem::path(dir.path().toStdString()) / "absent.mp4";
    tracks.setEmbeddedTracks({embedded});
    const int sidecarId = tracks.addFileSource(
        sidecar, wam::qt::SubtitleSources::Origin::External, {}, 0);
    int failures = 0;
    QObject::connect(&tracks, &wam::qt::SubtitleSources::loadFailed,
                     [&failures](const QString &) { ++failures; });
    tracks.beginNativeLoad(tracks.sources().front().id);
    expect(tracks.loading(), "an embedded track loads on a worker");
    tracks.setActiveId(sidecarId);
    tracks.beginNativeLoad(sidecarId);
    expect(tracks.loading(), "sidecar reads return to the event loop before publishing cues");
    expect(processEventsUntil([&] { return !tracks.loading(); }), "sidecar read completes");
    for (int i = 0; i < 20; ++i) {
      QCoreApplication::processEvents();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    expect(failures == 0, "a superseded track load delivers nothing");
    expect(tracks.textAt(-0.001).isEmpty() && tracks.textAt(0.0) == QStringLiteral("Sidecar"),
           "a positive delay leaves the interval before a time-zero cue empty");
    expect(tracks.textAt(1.0) == QStringLiteral("Sidecar"),
           "the sidecar's cues are the ones shown");
  }
  {
    wam::qt::SubtitleSources tracks;
    using Cue = wam::media::subtitles::Cue;
    auto live = std::make_shared<const std::vector<Cue>>(std::vector<Cue>{{0,2000000000,"volatile"}});
    const auto id = tracks.updateGenerated(1,"captions.srt","Captions","en",live);
    tracks.setActiveId(id);
    expect(tracks.textAt(1)=="volatile", "live cue reaches selected track");
    auto final = std::make_shared<const std::vector<Cue>>(std::vector<Cue>{{0,2000000000,"Final."}});
    expect(tracks.updateGenerated(1,"captions.srt","Captions","en",final)==id,
           "commit replaces source without duplicate or selection change");
    expect(tracks.sources().size()==1 && tracks.textAt(1)=="Final.", "atomic committed cue swap");
    const auto generated = *tracks.find(id);
    wam::qt::SubtitleSources::Source external;
    external.origin = wam::qt::SubtitleSources::Origin::External;
    external.filePath = generated.filePath;
    external.mpvSid = 1;
    tracks.setEmbeddedTracks({external});
    tracks.setActiveId(tracks.remap(generated));
    expect(tracks.sources().size() == 1 && tracks.activeIsGenerated() &&
               tracks.textAt(1) == "Final.", "mpv listing the caption file preserves generated cues");
    tracks.setActiveId(-1);
    expect(!tracks.activeIsGenerated(), "Off suppresses live captions");
    tracks.clear();
    expect(tracks.sources().empty(), "media change discards live source");
  }
  {
    // Two 2x2 PGS objects shown together, the second at (16000, 8000) of a
    // stated 65535x65535 canvas. The composed picture spans both, so its size
    // came from the file: 512 MB here, 17 GB in the far corner.
    const QByteArray oversized = QByteArray::fromHex(
        "1a45dfa3a34286810142f7810142f2810442f381084282886d6174726f736b61428781044285810218538067"
        "40b81549a966a02ad7b1830f4240448988408f4000000000004d808466757a7a57418466757a7a1654ae6b98"
        "ae96d7810273c58102838111868a535f48444d562f5047531f43b675f1e78100a0d0a1ca8200000016001bff"
        "ffffff100000800000020000000000000000000000003e801f4014000c000001eb8080ff0252f05aff150013"
        "000000c000000c0002000201010000010100008000009b8201f4a09aa1958202580016000b00640032100001"
        "000000008000009b8101");
    QByteArray drawable = oversized;
    drawable.replace(QByteArray::fromHex("3e801f40"), QByteArray::fromHex("00640032"));
    QTemporaryDir dir;
    const auto compose = [&dir](const char *name, const QByteArray &bytes) {
      wam::qt::SubtitleSources tracks;
      wam::qt::SubtitleSources::Source source;
      source.matroskaTrack = 2;
      source.bitmapCodec = wam::media::subtitles::BitmapCodec::HdmvPgs;
      source.filePath = std::filesystem::path(dir.path().toStdString()) / name;
      std::ofstream(source.filePath, std::ios::binary).write(bytes.constData(), bytes.size());
      tracks.setEmbeddedTracks({source});
      tracks.beginNativeLoad(tracks.sources().front().id);
      expect(processEventsUntil([&tracks] { return !tracks.loading(); }), "the PGS track loads");
      (void)processEventsUntil([&tracks] { return tracks.bitmapFrameAt(0.1).visible; }, std::chrono::milliseconds(500));
      return tracks.bitmapFrameAt(0.1).image.size();
    };
    expect(compose("near.mkv", drawable) == QSize(102, 52), "two PGS objects compose into one picture");
    expect(compose("far.mkv", oversized).isEmpty(), "a composition past the picture bound is not drawn");

    // A minute of fading in one epoch: the caption once, then compositions a
    // millisecond apart that show it again. There are more of them than a text
    // track may have captions.
    constexpr std::size_t kSteps = wam::media::subtitles::kMaximumCues + 1;
    const auto element = [](const char *id, const QByteArray &body) {
      QByteArray size(8, '\0');
      qToBigEndian<quint64>(quint64{1} << 56 | quint64(body.size()), size.data());
      return QByteArray::fromHex(id) + size + body;
    };
    const auto composition = [](const char *state) {
      return QByteArray::fromHex("160013" "00640032" "10" "0000") + QByteArray::fromHex(state) +
             QByteArray::fromHex("0000" "01" "0000" "00" "00" "0000" "0000");
    };
    const QByteArray end = QByteArray::fromHex("800000");
    const QByteArray caption = composition("80") +
        QByteArray::fromHex("14000c" "0000" "01eb8080ff" "0252f05aff"
                            "150013" "0000" "00" "c0" "00000c" "00020002" "0101000001010000") + end;
    QByteArray clusters;
    for (std::size_t i = 0; i < kSteps;) {
      QByteArray start(4, '\0');
      qToBigEndian<quint32>(quint32(i), start.data());
      QByteArray cluster = QByteArray::fromHex("e784") + start;
      for (qint16 into = 0; into < 30'000 && i < kSteps; ++into, ++i) {
        QByteArray time(2, '\0');
        qToBigEndian<qint16>(into, time.data());
        cluster += element("a3", QByteArray::fromHex("82") + time + QByteArray::fromHex("80") +
                                     (i == 0 ? caption : composition("00") + end));
      }
      clusters += element("1f43b675", cluster);
    }
    wam::qt::SubtitleSources::Source source;
    source.matroskaTrack = 2;
    source.bitmapCodec = wam::media::subtitles::BitmapCodec::HdmvPgs;
    source.filePath = std::filesystem::path(dir.path().toStdString()) / "long.mkv";
    const QByteArray file = drawable.first(40) +
        element("18538067", drawable.sliced(46, 66) + clusters);
    std::ofstream(source.filePath, std::ios::binary).write(file.constData(), file.size());
    wam::qt::SubtitleSources tracks;
    bool cut = false;
    QObject::connect(&tracks, &wam::qt::SubtitleSources::loadNotice, [&cut] { cut = true; });
    tracks.setEmbeddedTracks({source});
    tracks.beginNativeLoad(tracks.sources().front().id);
    expect(processEventsUntil([&tracks] { return !tracks.loading(); }), "the long PGS track loads");
    expect(!cut, "and is not cut short");
    // Four times the speed, thirty pictures a second: most steps are passed
    // over, and none of those it comes to is drawn in time.
    expect(processEventsUntil([&tracks] { return tracks.bitmapFrameAt(1.0).visible; }), "the caption is drawn");
    bool flickered = false, drew = true;
    int drawn = 0;
    double at = 1.1;
    // As the player does: a picture that was drawn is asked for.
    const auto count = QObject::connect(&tracks, &wam::qt::SubtitleSources::cuesChanged, [&] {
      ++drawn;
      (void)tracks.bitmapFrameAt(at);
    });
    for (; at < 10.0; at += 4.0 / 30.0) {
      const int before = drawn;
      flickered = flickered || !tracks.bitmapFrameAt(at).visible;
      drew = drew && processEventsUntil([&] { return drawn > before; });
    }
    QObject::disconnect(count);
    expect(drew && !flickered, "a fade played fast does not flicker");
    expect(processEventsUntil([&tracks] { return tracks.bitmapFrameAt(65.5).visible; }),
           "a seek to the end of the epoch finds its beginning");
    EXPECT(!tracks.rangeAt(65.5));
    tracks.setActiveId(tracks.sources().front().id);
    const auto shown = tracks.rangeAt(65.5);
    expect(shown && shown->first <= 65.5 && shown->second > 65.5, "a picture caption can be looped");
  }
  {
    using namespace wam::media;
    wam::qt::PlayerController controller;
    const MediaDisplaySize exact{{615240,307},{1080,1}};
    wam::qt::PlayerControllerTestAccess::setVideoFacts(controller, exact);
    expect(controller.exactVideoDisplaySize() == exact,
           "Qt retains the exact prepared rational size independently of QSizeF");
    expect(displayAspect(controller.exactVideoDisplaySize()) == MediaRational{1709,921},
           "Qt aspect lock consumes the reduced rational aspect");
    expect(displayFit(controller.exactVideoDisplaySize(),480,270) ==
               MediaDisplaySize{{480,1},{442080,1709}},
           "Qt fit keeps exact geometry until physical pixels");
    expect(displayPhysicalPixels(controller.exactVideoDisplaySize().width) == 2004,
           "Qt actual size rounds only at its physical-pixel boundary");
    expect(controller.videoDisplaySize().width() > 2004.0 &&
               controller.videoDisplaySize().width() < 2004.04,
           "QML projection retains the fractional size rather than truncating it");
    expect(!controller.videoHdr(), "an SDR open states SDR");
    wam::qt::PlayerControllerTestAccess::setVideoFacts(controller, exact, true);
    expect(controller.videoHdr(), "the backend's HDR answer is the controller's");
    wam::qt::PlayerControllerTestAccess::setVideoFacts(controller, {}, false);
    expect(controller.videoHdr(), "a backend with no picture cannot clear HDR");
    wam::qt::PlayerControllerTestAccess::resetTimeline(controller);
    expect(!controller.videoHdr() && controller.videoDisplaySize().isEmpty(),
           "a media transition forgets the previous file's video facts");
  }
  {
    wam::qt::PlayerController controller;
    controller.setMuted(true);
    controller.setVolume(controller.volume());
    expect(!controller.muted(), "volume adjustment unmutes even at a clamped limit");
    controller.setRate(5);
    expect(nearlyEqual(controller.rate(), 4), "speed is capped at 4x");
    controller.setRate(0.1);
    expect(nearlyEqual(controller.rate(), 0.25), "speed is floored at 0.25x");
    controller.setRate(1.37);
    expect(nearlyEqual(controller.rate(), 88.0 / 64), "stored speed matches the engine grid");
  }
  expect(std::setlocale(LC_NUMERIC, "C") != nullptr,
         "LC_NUMERIC can be restored for libmpv");

  {
    QTemporaryDir dir;
    wam::StateStore store(std::filesystem::path(dir.path().toStdString()) / "state.tsv");
    wam::qt::AppSettings settings(store);
    settings.setRememberVolume(true);
    const QUrl next = QUrl::fromLocalFile(dir.filePath("next.mkv"));
    wam::FileMemory memory;
    memory.volume = 42;
    settings.rememberFileMemory(next, memory);
    wam::qt::PlayerController controller;
    controller.bindSettings(settings);
    controller.setMuted(true);
    expect(wam::qt::PlayerControllerTestAccess::provisionRuntime(controller) &&
               controller.open(next) && nearlyEqual(controller.volume(), 0.42) &&
               controller.muted(), "recalling the incoming gain preserves window mute");
    settings.setMaximumVolume(4.0);
    controller.setVolume(3.0);
    controller.setMuted(true);
    int clamped = 0;
    QObject::connect(&controller, &wam::qt::PlayerController::volumeClamped, [&] { ++clamped; });
    settings.setMaximumVolume(1.5);
    expect(nearlyEqual(controller.volume(), 1.5) && clamped == 1, "a lower maximum brings the volume down");
    expect(controller.muted(), "and leaves a muted window muted");
  }
  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    Access::setSource(controller, QUrl("wam-test://loop"));
    Access::setCachedTransportState(controller, 3.0, false, false, false);
    EXPECT(controller.cycleAbLoop() == 1);
    Access::publishNativeMainPosition(controller, 5.0);
    int seeks = 0;
    QObject::connect(&controller, &wam::qt::PlayerController::seekRequested, [&] { ++seeks; });
    EXPECT(controller.cycleAbLoop() == 2);
    Access::publishNativeMainPosition(controller, 5.04);
    expect(seeks == 1 && controller.playing(), "setting B in forward playback starts the loop");
    // A loop asked for plays now, wherever the playhead was; one around the
    // playhead goes on from there.
    EXPECT(controller.setLoop(4.0, 9.0) == 2 && seeks == 1);
    EXPECT(controller.setLoop(8.0, 9.0) == 2 && seeks == 2);
    EXPECT(controller.setLoopPoint(true, 2.0) == 2 && seeks == 3);
    EXPECT(controller.loopStart() == 0.0 && controller.loopEnd() == 2.0);
    EXPECT(controller.setLoopPoint(true, 0.05) == 3 && controller.setLoop(3.0, 3.01) == 3);
    EXPECT(controller.loopEnd() == 2.0 && seeks == 3);
    EXPECT(controller.setLoopPoint(false, 7.0) == 1 && controller.loopEnd() < 0.0);
  }
  {
    // mpv repeats the file by itself, but not past an A-B loop: one that ends
    // with the file goes round there, to its own start.
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    REQUIRE(Access::initializeEngine(controller));
    Access::setSource(controller, QUrl("wam-test://repeat"));
    const auto repeats = [&](const QString &value) {
      return waitUntil([&] { return Access::mpvString(controller, "loop-file") == value; }, std::chrono::seconds(5));
    };
    controller.setRepeatsFile(true);
    EXPECT(repeats("inf"));
    EXPECT(controller.setLoop(3.0, 9.0) == 2);
    EXPECT(repeats("no"));
    Access::setSource(controller, QUrl("wam-test://another"));
    EXPECT(repeats("inf"));
    controller.setRepeatsFile(false);
    EXPECT(repeats("no"));
  }
  {
    // The end of the file: a loop that reaches it goes round there, and only
    // that; the queue (and Repeat One) hear of an end outside the loop.
    using Access = wam::qt::PlayerControllerTestAccess;
    const auto endsAfter = [](double start, double end, double from, double &position) {
      wam::qt::PlayerController controller;
      REQUIRE(Access::initializeEngine(controller));
      Access::setSource(controller, QUrl("wam-test://end"));
      Access::setCachedTransportState(controller, from, false, false, false);
      if (end > 0.0)
        EXPECT(controller.setLoop(start, end) == 2);
      int ended = 0;
      QObject::connect(&controller, &wam::qt::PlayerController::endReached, [&] { ++ended; });
      Access::playToEnd(controller, 19.97, 20.0);
      QCoreApplication::processEvents();
      position = controller.position();
      return ended;
    };
    double position = 0.0;
    EXPECT(endsAfter(0, 0, 18, position) == 1);
    expect(endsAfter(15, 20, 18, position) == 0 && position == 15.0, "a loop to the end goes round at the end");
    expect(endsAfter(15, 30, 18, position) == 0 && position == 15.0, "so does one past the end");
    expect(endsAfter(15, 19, 18, position) == 1, "a loop left behind does not hold the end");
  }
  {
    // mpv says `eof-reached` once all is decoded, and pauses itself once all of
    // it has been heard: only then may anything follow.
    using Access = wam::qt::PlayerControllerTestAccess;
    const auto near_the_end = [](const auto &then) {
      wam::qt::PlayerController controller;
      REQUIRE(Access::initializeEngine(controller));
      processEventsUntil([] { return false; }, std::chrono::milliseconds(300)); // What it says of itself at first.
      Access::seedCommittedMedia(controller, QUrl("wam-test://tail"), 910, Access::makeRendererReady(controller), 911, 1, 1, 0, true);
      Access::setCachedTransportState(controller, 19.6, false, false, false);
      controller.play();
      int ended = 0;
      QObject::connect(&controller, &wam::qt::PlayerController::endReached, [&] { ++ended; });
      const auto ends = [&] { QCoreApplication::processEvents(); return ended; };
      Access::observeEof(controller, true);
      expect(ends() == 0 && controller.playing() && !Access::eof(controller), "the rest of the sound is still to be heard");
      then(controller, ends);
    };
    near_the_end([](auto &controller, const auto &ends) {
      Access::observePause(controller, true);
      expect(ends() == 1 && Access::eof(controller), "mpv's own pause is the end");
      // Starting over, until mpv is back at the start it still says both.
      controller.play();
      Access::observePause(controller, false);
      Access::observeEof(controller, false);
      expect(ends() == 1 && controller.playing() && !Access::eof(controller), "and playing again is not");
    });
    near_the_end([](auto &controller, const auto &ends) {
      controller.pause();
      Access::observePause(controller, true);
      expect(ends() == 0 && controller.paused(), "nor is a pause of the person's");
    });
    near_the_end([](auto &, const auto &ends) {
      expect(processEventsUntil([&] { return ends() == 1; }, std::chrono::seconds(10)), "an mpv that never pauses still ends");
    });
    for (const bool paused : {false, true}) {
      // Dragged there, mpv may say nothing: it is asked, and not for long.
      wam::qt::PlayerController controller;
      REQUIRE(Access::provisionRuntime(controller, wam::playback::mpv::makeInjectedLinkedMpvRuntime(
                                                       &::mpv_set_property, &::mpv_get_property_string, &EndedMpv::getProperty)) &&
              Access::initializeEngine(controller));
      processEventsUntil([] { return false; }, std::chrono::milliseconds(300));
      Access::seedCommittedMedia(controller, QUrl("wam-test://dragged"), 920, Access::makeRendererReady(controller), 921, 1, 1, 0, true);
      Access::setDuration(controller, 20.0);
      Access::setCachedTransportState(controller, 3.0, paused, false, false);
      paused ? controller.pause() : controller.play();
      int ended = 0;
      QObject::connect(&controller, &wam::qt::PlayerController::endReached, [&] { ++ended; });
      Access::finishScrubAt(controller, 8.0, paused);
      expect(!Access::watchesForEnd(controller), "nothing is watched in the middle of a file");
      EndedMpv::ended = true;
      Access::finishScrubAt(controller, 20.0, paused);
      expect(processEventsUntil([&] { return Access::eof(controller); }, std::chrono::seconds(5)) && controller.paused(),
             "a drag to the end is noticed");
      QCoreApplication::processEvents();
      expect(ended == (paused ? 0 : 1), "and is an end only to a file that played");
      expect(!Access::watchesForEnd(controller), "then nothing is watched any more");
      EndedMpv::ended = false;
    }
    near_the_end([](auto &controller, const auto &ends) {
      expect(processEventsUntil([&] { return !Access::watchesForEnd(controller); }, std::chrono::seconds(10)) && ends() == 1,
             "the watch ends by itself");
    });
    near_the_end([](auto &controller, const auto &ends) {
      Access::observeEof(controller, false);
      expect(!processEventsUntil([&] { return ends() > 0; }, std::chrono::seconds(4)), "one that was sought back does not");
    });
  }
  {
    // Every open starts as the file says, the open file's too; with the
    // preference on, as the file was last turned. It is filed either way, as
    // the volume and the speed are.
    using Access = wam::qt::PlayerControllerTestAccess;
    QTemporaryDir dir;
    wam::StateStore store(std::filesystem::path(dir.path().toStdString()) / "state.tsv");
    wam::qt::AppSettings settings(store);
    const QUrl turned = QUrl::fromLocalFile(dir.filePath("turned.mkv"));
    const QUrl other = QUrl::fromLocalFile(dir.filePath("other.mkv"));
    wam::qt::PlayerController controller;
    controller.bindSettings(settings);
    REQUIRE(Access::provisionRuntime(controller));
    QObject::connect(&controller, &wam::qt::PlayerController::fileMemoryChanged, [&] {
      wam::FileMemory memory = controller.fileMemory();
      memory.subtitle = wam::FileMemory::Subtitle::Unset; // No engine here puts a subtitle back.
      settings.rememberFileMemory(controller.source(), memory);
    });
    const auto open = [&](const QUrl &file) {
      expect(controller.open(file), "the fixture opens");
      Access::setSource(controller, file);
    };
    const auto stands = [&](int rotation, bool horizontal, bool vertical) {
      return controller.videoRotation() == rotation && controller.videoFlipHorizontal() == horizontal &&
             controller.videoFlipVertical() == vertical;
    };
    open(turned);
    controller.rotateVideo(1);
    controller.flipVideo(false);
    expect(settings.fileMemory(turned) && settings.fileMemory(turned)->rotation == 90 &&
               settings.fileMemory(turned)->flip_vertical, "a turn is filed with the preference off");
    open(turned);
    expect(stands(0, false, false), "the same file opened again starts upright");
    controller.rotateVideo(-1);
    controller.flipVideo(true);
    settings.setRememberRotation(true);
    expect(stands(270, true, false), "switching the preference turns nothing");
    open(other);
    expect(stands(0, false, false), "a file never turned starts upright");
    open(turned);
    expect(stands(270, true, false), "with the preference on the turn comes back");
    open(turned);
    expect(stands(270, true, false), "also when the same file is opened again");
    controller.resetVideoTransform();
    open(other);
    open(turned);
    expect(stands(0, false, false), "turned back upright is remembered too");
    controller.rotateVideo(2);
    settings.setRememberRotation(false);
    open(other);
    open(turned);
    expect(stands(0, false, false), "with the preference off again it stays away");
  }
  {
    // The loop is kept with the file.
    using Access = wam::qt::PlayerControllerTestAccess;
    QTemporaryDir dir;
    wam::StateStore store(std::filesystem::path(dir.path().toStdString()) / "state.tsv");
    wam::qt::AppSettings settings(store);
    const QUrl looped = QUrl::fromLocalFile(dir.filePath("looped.mkv"));
    const QUrl other = QUrl::fromLocalFile(dir.filePath("other.mkv"));
    settings.rememberFileMemory(looped, {.loop_start = 2.0, .loop_end = 4.0});
    wam::qt::PlayerController controller;
    controller.bindSettings(settings);
    REQUIRE(Access::provisionRuntime(controller));
    int restored = 0;
    std::optional<wam::FileMemory> filed;
    QObject::connect(&controller, &wam::qt::PlayerController::loopRestored, [&] { ++restored; });
    QObject::connect(&controller, &wam::qt::PlayerController::fileMemoryChanged,
                     [&] { filed = controller.fileMemory(); });
    REQUIRE(controller.open(looped));
    Access::startLoading(controller, looped);
    Access::setSource(controller, looped);
    expect(controller.loopStart() == 2.0 && controller.loopEnd() == 4.0, "opening a file puts its loop back");
    int seeks = 0;
    QObject::connect(&controller, &wam::qt::PlayerController::seekRequested, [&] { ++seeks; });
    Access::setCachedTransportState(controller, 3.5, false, false, false);
    for (const double position : {3.9, 4.1})
      Access::publishNativeMainPosition(controller, position);
    expect(seeks == 0, "the file being replaced does not run into the new one's loop");
    Access::finishLoading(controller);
    controller.announceRestoredLoop();
    expect(restored == 0, "a loop the playhead is past is not said to be on");
    Access::publishNativeMainPosition(controller, 1.0);
    controller.announceRestoredLoop();
    controller.announceRestoredLoop();
    expect(restored == 1, "it is once playback can run into it, and only once");
    EXPECT(controller.setLoop(3.0, 5.0) == 2);
    expect(filed && filed->loop_start == 3.0 && filed->loop_end == 5.0, "a changed loop is filed");
    controller.clearAbLoop();
    expect(filed && filed->loop_end == -1.0, "a cleared loop is forgotten");
    REQUIRE(controller.open(other));
    Access::setSource(controller, other);
    expect(controller.loopStart() == -1.0, "another file has no loop");
    REQUIRE(controller.open(looped));
    Access::setSource(controller, looped);
    EXPECT(controller.loopStart() == 2.0);
    EXPECT(controller.setLoop(0.5, 3.0) == 2);
    controller.announceRestoredLoop();
    expect(restored == 1, "a loop just set needs no such line");
  }
  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    REQUIRE(Access::initializeEngine(controller));
    auto *tracks = controller.findChild<wam::qt::SubtitleSources *>();
    REQUIRE(tracks);
    wam::qt::SubtitleSources::Source bitmap;
    bitmap.mpvSid = 1;
    bitmap.bitmapCodec = wam::media::subtitles::BitmapCodec::HdmvPgs;
    tracks->setEmbeddedTracks({bitmap});
    controller.selectSubtitleTrack(tracks->sources().front().id);
    auto *handle = Access::core(controller)->handle();
    REQUIRE(readFlag(handle, "sub-visibility"));
    auto cues = std::make_shared<const std::vector<wam::media::subtitles::Cue>>(
        std::vector<wam::media::subtitles::Cue>{{0, 2000000000, "Generated"}});
    controller.selectSubtitleTrack(tracks->updateGenerated(1, "captions.srt", "Captions", "en", cues));
    expect(controller.subtitleText() == "Generated" && !readFlag(handle, "sub-visibility"),
           "generated captions take over from the mpv bitmap compositor");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    using Mpv = SlowSubtitleMpv;
    wam::qt::PlayerController controller;
    REQUIRE(Access::provisionRuntime(controller, Mpv::runtime()) && Access::initializeEngine(controller));
    Access::setSource(controller, QUrl(QStringLiteral("wam-test://subtitles/slow")));
    auto &tracks = Access::subtitles(controller);
    wam::qt::SubtitleSources::Source text;
    text.mpvSid = 1;
    tracks.setEmbeddedTracks({text});
    const int track = tracks.sources().front().id;
    const auto select = [&] {
      Access::setCachedPlaybackState(controller, 4.0, true);
      Mpv::asked = Mpv::selections = 0;
      controller.selectSubtitleTrack(track);
    };
    const auto asksNoMore = [&] {
      // What is already on its way may still come.
      processEventsUntil([] { return false; }, std::chrono::milliseconds(150));
      const int asked = Mpv::asked;
      processEventsUntil([] { return false; }, std::chrono::milliseconds(400));
      return Mpv::asked == asked;
    };

    select();
    processEventsUntil([&] { return !controller.subtitleText().isEmpty(); }, std::chrono::seconds(4));
    expect(Mpv::selections == 1, "a track mpv is reading is not selected again, which starts that read anew");
    expect(controller.subtitleText() == "Slow line", "the line is shown once mpv has read it");
    expect(asksNoMore(), "with the line there, mpv is asked no more");

    Mpv::misses = 2;
    select();
    expect(processEventsUntil([&] { return Mpv::selections == 3 && controller.subtitleText().isEmpty(); },
                              std::chrono::seconds(4)),
           "a track mpv missed is selected again until mpv reads it");
    expect(processEventsUntil([&] { return !controller.subtitleText().isEmpty(); }, std::chrono::seconds(4)) &&
               Mpv::selections == 3,
           "and is then left alone until its line is there");
    // A miss that took as long as a read does looks like one: not for good.
    // The read that follows has as long as the first would have had.
    Mpv::misses = 1;
    Mpv::busy = true;
    Mpv::reads = std::chrono::seconds(5);
    select();
    expect(processEventsUntil([&] { return Mpv::selections == 2 && controller.subtitleText().isEmpty(); },
                              std::chrono::seconds(6)),
           "a track that seems to be read but has no line for three seconds is selected again");
    expect(processEventsUntil([&] { return !controller.subtitleText().isEmpty(); }, std::chrono::seconds(9)) &&
               Mpv::selections == 2,
           "once, and its line is shown, also when that takes 5 seconds");
    Mpv::reads = std::chrono::milliseconds(450);
    Mpv::busy = false;
    Mpv::misses = 0;

    Mpv::line = false;
    select();
    expect(processEventsUntil([] { return Mpv::asked > 1; }), "while there is no line, mpv is asked for it");
    expect(controller.subtitleText().isEmpty(), "the line of the track before is gone");
    controller.selectSubtitleTrack(wam::qt::SubtitleSources::kOffId);
    expect(asksNoMore(), "with subtitles off, mpv is asked no more");
    select();
    REQUIRE(processEventsUntil([] { return Mpv::asked > 0; }));
    Access::setCachedPlaybackState(controller, 4.0, false);
    expect(asksNoMore(), "once it plays, mpv is asked no more");
    select();
    REQUIRE(processEventsUntil([] { return Mpv::asked > 0; }));
    Access::setSource(controller, QUrl(QStringLiteral("wam-test://subtitles/other")));
    expect(asksNoMore(), "with another file open, mpv is asked no more");

    Access::setSource(controller, QUrl(QStringLiteral("wam-test://subtitles/between")));
    tracks.setEmbeddedTracks({text});
    controller.selectSubtitleTrack(tracks.sources().front().id);
    Access::setCachedPlaybackState(controller, 4.0, true);
    Mpv::asked = 0;
    controller.selectSubtitleTrack(tracks.sources().front().id);
    REQUIRE(processEventsUntil([] { return Mpv::asked > 0; }));
    expect(processEventsUntil(asksNoMore, std::chrono::seconds(20)) && Mpv::asked < 150,
           "paused between two lines, mpv is asked no more after some seconds");
  }

  {
    wam::qt::PlayerController controller;
    const auto core = wam::qt::PlayerControllerTestAccess::core(controller);

    expect(controller.available(), "a dormant controller remains available");
    expect(!controller.hasMedia(), "a blank controller has no media");
    expect(core != nullptr, "a blank controller owns its lifetime wrapper");
    expect(core && core->handle() == nullptr,
           "a blank controller has no libmpv handle");
    expect(core && !core->ready() && !core->failed(),
           "a blank controller remains dormant");

    controller.setVolume(0.37);
    controller.setRate(1.75);
    controller.setMuted(true);
    controller.setCaptionsVisible(false);
    controller.setPreservePitch(false);

    expect(nearlyEqual(controller.volume(), 0.37),
           "volume is cached while dormant");
    expect(nearlyEqual(controller.rate(), 1.75),
           "speed is cached while dormant");
    expect(controller.muted(), "mute is cached while dormant");
    expect(!controller.captionsVisible(),
           "caption visibility is cached while dormant");
    expect(!controller.preservePitch(),
           "pitch preservation is cached while dormant");

    controller.play();
    controller.pause();
    controller.seekTo(12.5);
    controller.stop();
    expect(!controller.open(QUrl{}), "an empty open request is rejected");

    expect(core->handle() == nullptr,
           "transport and invalid open commands do not initialize libmpv");
    expect(!core->ready() && !core->failed(),
           "transport commands leave the engine dormant");
    expect(nearlyEqual(controller.volume(), 0.37),
           "dormant transport preserves cached volume");
    expect(nearlyEqual(controller.rate(), 1.75),
           "dormant transport preserves cached speed");
    expect(controller.muted(), "dormant transport preserves cached mute");
    expect(!controller.captionsVisible(),
           "dormant transport preserves cached captions");
    expect(!controller.preservePitch(),
           "dormant transport preserves cached pitch correction");

    expect(wam::qt::PlayerControllerTestAccess::provisionRuntime(controller),
           "the fallback router can provision an injected runtime lazily");

    // This URL deliberately has no renderer and is never loaded: open() must
    // initialize libmpv, restore settings, then retain the request until the
    // render handshake. The test therefore performs no media or network I/O.
    expect(controller.open(QUrl(QStringLiteral("https://lazy.invalid/player"))),
           "the first valid open initializes the playback engine");
    expect(controller.available(),
           "the initialized playback engine remains available");
    expect(core->ready(), "the playback engine becomes ready on first open");
    // Only files and web addresses may reach loadfile; the open already
    // pending is not disturbed by a refused one.
    for (const char *url : {"fdclose://3", "edl://a.mp4", "file:edl://a.mp4"}) {
      expect(!controller.open(QUrl(QString::fromLatin1(url))),
             std::string("refused: ") + url);
      expect(wam::qt::PlayerControllerTestAccess::pendingSource(controller) ==
                 QUrl(QStringLiteral("https://lazy.invalid/player")),
             std::string("never pending for loadfile: ") + url);
      expect(controller.lastError().contains(QStringLiteral("https://")),
             "the refusal names what WAM opens");
    }
    expect(!controller.loadSubtitleFile(QUrl::fromLocalFile(QStringLiteral("/dev/null"))) &&
               controller.lastError().contains(QStringLiteral("ordinary file")),
           "a device never reaches mpv's sub-add");
    mpv_handle *handle = core->handle();
    expect(handle != nullptr, "first open creates a libmpv handle");

    if (handle) {
      // Exercise the controller's normal property-event path before checking
      // either side of the restored state.
      wam::qt::PlayerControllerTestAccess::drainMpvEvents(controller);
      expect(nearlyEqual(readDouble(handle, "volume"), 37.0),
             "cached volume is restored to libmpv");
      expect(nearlyEqual(readDouble(handle, "speed"), 1.75),
             "cached speed is restored to libmpv");
      expect(readFlag(handle, "mute"), "cached mute is restored to libmpv");
      expect(!readFlag(handle, "sub-visibility"),
             "cached caption visibility is restored to libmpv");
      expect(!readFlag(handle, "audio-pitch-correction"),
             "cached pitch correction is restored to libmpv");
    }

    expect(nearlyEqual(controller.volume(), 0.37),
           "initial property events preserve cached volume");
    expect(nearlyEqual(controller.rate(), 1.75),
           "initial property events preserve cached speed");
    expect(controller.muted(), "initial property events preserve cached mute");
    expect(!controller.captionsVisible(),
           "initial property events preserve cached captions");
    expect(!controller.preservePitch(),
           "initial property events preserve cached pitch correction");

    // While native owns playback the retained mpv core has its old settings.
    int unmuted = 0;
    double oldGain = 100.0;
    expect(mpv_set_property(handle, "mute", MPV_FORMAT_FLAG, &unmuted) >= 0 &&
               mpv_set_property(handle, "volume", MPV_FORMAT_DOUBLE, &oldGain) >= 0,
           "seed the previous mpv session");
    expect(wam::qt::PlayerControllerTestAccess::initializeEngine(controller) &&
               readFlag(handle, "mute") && nearlyEqual(readDouble(handle, "volume"), 37.0),
           "reusing the fallback core restores the window mute and gain before playback");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    // mpv takes a file over without sound, and gets the right track once it has
    // listed them, before its first picture: none of another one is heard.
    using Mpv = TwoSoundsMpv;
    wam::qt::PlayerController controller;
    REQUIRE(Access::provisionRuntime(controller, wam::playback::mpv::makeInjectedLinkedMpvRuntime(
                                                     &Mpv::setProperty, &Mpv::getPropertyString)) &&
            Access::initializeEngine(controller));
    const QUrl movie("wam-test://two-sounds");
    EXPECT(Access::handOver(controller, movie, {"i:4353"}, 0) == "aid=no");
    Access::seedOpenAttempt(controller, movie, 900, 901, Access::makeRendererReady(controller));
    Mpv::chosen.clear();
    Access::startFile(controller, 902);
    Access::playbackReady(controller, true);
    expect(Mpv::chosen.empty(), "with no track listed yet there is none to choose");
    Mpv::listed = true;
    Access::playbackReady(controller, true);
    EXPECT(Mpv::chosen == std::vector<std::int64_t>{2});
    // Nothing else tells mpv where in a stream without an index a picture can
    // be shown from: it enters it earlier, at once for the position it takes over.
    const auto lead = [&](const char *value) {
      Access::noteFormat(controller);
      return waitUntil([&] { return Access::mpvString(controller, "hr-seek-demuxer-offset") == value; }, std::chrono::seconds(5));
    };
    EXPECT(lead("3.500000"));
    Mpv::listed = false; // Another file, of no such format.
    EXPECT(lead("0.000000"));
    EXPECT(Access::handOver(controller, QUrl::fromLocalFile("/film.m2ts"), {"i:4353"}, 0) == "aid=no,hr-seek-demuxer-offset=3.5");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    // Both legal event orders must leave the GUI free to deliver frame one.
    // An accepted command alone must not run the synchronous metadata commit.
    for (bool reply_first : {true, false}) {
      wam::qt::PlayerController deferred;
      expect(Access::initializeEngine(deferred), "deferred open initializes");
      const auto ticket = Access::makeRendererReady(deferred);
      Access::seedOpenAttempt(deferred, QUrl("wam-test://deferred"), 900, 901, ticket);
      if (reply_first) Access::observeOpenReply(deferred, 901);
      Access::startFile(deferred, 902);
      Access::playbackReady(deferred, true);
      expect(Access::hasPendingOpen(deferred) && !Access::hasCommittedOpen(deferred),
             "FILE_LOADED leaves first-frame metadata reads deferred");
      Access::playbackReady(deferred, false);
      if (!reply_first) {
        expect(!Access::hasCommittedOpen(deferred), "restart waits for command acceptance");
        Access::observeOpenReply(deferred, 901);
      }
      expect(Access::hasCommittedOpen(deferred) && !Access::hasPendingOpen(deferred) &&
                 Access::committedEntry(deferred) == 902 &&
                 Access::startupPlaybackSyncQueued(deferred),
             "accepted reply and first-frame restart commit the same entry in either order");
    }
    const QUrl source(QStringLiteral("wam-test://startup/autoplay"));
    wam::qt::PlayerController controller;
    expect(Access::initializeEngine(controller),
           "startup synchronization has a live libmpv client");
    const auto ready = Access::makeRendererReady(controller);
    Access::seedOpenAttempt(controller, source, 101, 701, ready);

    // Reproduce libmpv's real initial ordering: the only pause/idle/duration
    // observations can precede both authoritative START_FILE and open commit.
    Access::applyObservedTimeline(controller, 9.0, 180.0, false, false,
                                  false);
    Access::completeOpenAttempt(controller, 701);
    expect(Access::hasStartupPlaybackSync(controller) &&
               Access::committedEntry(controller) == -1,
           "COMMAND_REPLY installs startup gating before START_FILE identity");
    Access::applyObservedTimeline(controller, 10.0, 180.0, false, false,
                                  false);
    Access::startFile(controller, 501);
    expect(Access::hasStartupPlaybackSync(controller) &&
               Access::committedEntry(controller) == 501 &&
               controller.paused() && nearlyEqual(controller.duration(), 0.0),
           "START_FILE promotes the initially unknown synchronized entry");
    Access::applyObservedTimeline(controller, 11.0, 180.0, false, false,
                                  false);
    expect(controller.paused() && nearlyEqual(controller.duration(), 0.0),
           "startup observations remain gated until matching readiness");
    Access::playbackReady(controller, true);
    Access::playbackReady(controller, false);
    expect(Access::startupPlaybackSyncQueued(controller),
           "matching PLAYBACK_RESTART queues startup state completion");

    Access::commitStartupPlaybackState(controller, false, false, false, 18.0,
                                       180.0);
    expect(!Access::hasStartupPlaybackSync(controller) &&
               controller.playing() && !controller.paused() &&
               !Access::idle(controller) && !Access::eof(controller) &&
               nearlyEqual(controller.position(), 18.0) &&
               nearlyEqual(controller.duration(), 180.0) &&
               nearlyEqual(controller.trimOut(), 180.0),
           "startup completion publishes autoplay timeline and duration");

    wam::qt::PlayerController paused_controller;
    expect(Access::initializeEngine(paused_controller),
           "paused startup has a live libmpv client");
    mpv_handle *paused_handle = Access::core(paused_controller)->handle();
    int paused = 1;
    expect(paused_handle &&
               mpv_set_property(paused_handle, "pause", MPV_FORMAT_FLAG,
                                &paused) >= 0,
           "paused startup establishes an intentional engine pause");
    const auto paused_ready = Access::makeRendererReady(paused_controller);
    Access::seedOpenAttempt(paused_controller, source, 102, 702,
                            paused_ready);
    Access::startFile(paused_controller, 502);
    Access::completeOpenAttempt(paused_controller, 702);
    Access::playbackReady(paused_controller);
    Access::commitStartupPlaybackState(paused_controller, true, false, false,
                                       4.0, 60.0);
    expect(paused_controller.paused() &&
               !paused_controller.playing() &&
               !Access::idle(paused_controller) &&
               nearlyEqual(paused_controller.duration(), 60.0),
           "intentional paused startup remains paused after synchronization");

    wam::qt::PlayerController intent_controller;
    expect(Access::initializeEngine(intent_controller),
           "startup intent race has a live libmpv client");
    const auto intent_ready = Access::makeRendererReady(intent_controller);
    Access::seedOpenAttempt(intent_controller, source, 103, 703,
                            intent_ready);
    Access::startFile(intent_controller, 503);
    Access::completeOpenAttempt(intent_controller, 703);
    Access::playbackReady(intent_controller);
    intent_controller.pause();
    expect(Access::startupPlaybackSyncQueued(intent_controller) &&
               Access::startupPlaybackIntendsPause(intent_controller) &&
               !Access::startupAcceptsLiveState(intent_controller, false,
                                                false, false) &&
               Access::startupAcceptsLiveState(intent_controller, true,
                                               false, false) &&
               Access::startupAcceptsLiveState(intent_controller, false,
                                               false, true),
           "queued startup completion preserves newer Pause and terminal EOF");
    intent_controller.play();
    expect(!Access::startupPlaybackIntendsPause(intent_controller) &&
               !Access::startupAcceptsLiveState(intent_controller, true,
                                                false, false) &&
               Access::startupAcceptsLiveState(intent_controller, false,
                                               false, false),
           "queued startup completion also preserves newer Play intent");
    intent_controller.seekTo(42.0);
    expect(Access::startupPositionOverridden(intent_controller) &&
               nearlyEqual(Access::startupIntendedPosition(intent_controller),
                           42.0),
           "startup synchronization records a newer user seek target");
    Access::commitStartupPlaybackState(intent_controller, false, false, false,
                                       3.0, 120.0);
    expect(nearlyEqual(intent_controller.position(), 42.0) &&
               intent_controller.playing(),
           "startup completion cannot overwrite a queued user seek");

    wam::qt::PlayerController exhausted_controller;
    expect(Access::initializeEngine(exhausted_controller),
           "startup retry exhaustion has a live libmpv client");
    const auto exhausted_ready =
        Access::makeRendererReady(exhausted_controller);
    Access::seedOpenAttempt(exhausted_controller, source, 107, 707,
                            exhausted_ready);
    Access::startFile(exhausted_controller, 507);
    Access::completeOpenAttempt(exhausted_controller, 707);
    Access::playbackReady(exhausted_controller);
    exhausted_controller.pause();
    exhausted_controller.seekTo(48.0);
    Access::reconcileStartupPlaybackState(
        exhausted_controller, false, false, false, 7.0, 180.0);
    expect(!Access::hasStartupPlaybackSync(exhausted_controller) &&
               exhausted_controller.paused() &&
               !Access::idle(exhausted_controller) &&
               nearlyEqual(exhausted_controller.position(), 48.0) &&
               nearlyEqual(exhausted_controller.duration(), 180.0) &&
               nearlyEqual(exhausted_controller.trimOut(), 180.0) &&
               !exhausted_controller.playing(),
           "retry exhaustion keeps Pause/seek intent while publishing live "
           "idle and duration");

    wam::qt::PlayerController terminal_controller;
    expect(Access::initializeEngine(terminal_controller),
           "terminal startup has a live libmpv client");
    const auto terminal_ready = Access::makeRendererReady(terminal_controller);
    Access::seedOpenAttempt(terminal_controller, source, 104, 704,
                            terminal_ready);
    Access::startFile(terminal_controller, 504);
    Access::completeOpenAttempt(terminal_controller, 704);
    expect(Access::hasStartupPlaybackSync(terminal_controller),
           "terminal startup begins with a live synchronization gate");
    Access::endFile(terminal_controller, MPV_END_FILE_REASON_EOF, 504);
    expect(!Access::hasStartupPlaybackSync(terminal_controller) &&
               Access::eof(terminal_controller) &&
               !terminal_controller.playing(),
           "END_FILE before PLAYBACK_RESTART clears startup synchronization");

    wam::qt::PlayerController invalidation_controller;
    expect(Access::initializeEngine(invalidation_controller),
           "startup invalidation has a live libmpv client");
    mpv_handle *invalidation_handle =
        Access::core(invalidation_controller)->handle();
    paused = 0;
    expect(invalidation_handle &&
               mpv_set_property(invalidation_handle, "pause",
                                MPV_FORMAT_FLAG, &paused) >= 0,
           "startup invalidation establishes playing engine intent");
    const auto invalidation_ready =
        Access::makeRendererReady(invalidation_controller);
    Access::seedOpenAttempt(invalidation_controller, source, 105, 705,
                            invalidation_ready);
    Access::startFile(invalidation_controller, 505);
    Access::completeOpenAttempt(invalidation_controller, 705);
    invalidation_controller.seekTo(37.0);
    expect(invalidation_controller.paused() &&
               Access::hasStartupPlaybackSync(invalidation_controller),
           "startup cache remains gated before immediate invalidation");
    const auto retired = Access::invalidateRenderer(invalidation_controller);
    Access::renderInvalidated(invalidation_controller, retired);
    expect(!Access::hasStartupPlaybackSync(invalidation_controller) &&
               Access::hasRenderRecovery(invalidation_controller) &&
               !Access::recoveryPaused(invalidation_controller) &&
               nearlyEqual(Access::recoveryPosition(invalidation_controller),
                           37.0) &&
               Access::committedRenderStamp(invalidation_controller) == 0,
           "render recovery inherits startup play/seek intent and retires gate");

    wam::qt::PlayerController terminal_invalidation_controller;
    expect(Access::initializeEngine(terminal_invalidation_controller),
           "terminal startup invalidation has a live libmpv client");
    const auto terminal_invalidation_ready =
        Access::makeRendererReady(terminal_invalidation_controller);
    Access::seedOpenAttempt(terminal_invalidation_controller, source, 106, 706,
                            terminal_invalidation_ready);
    Access::startFile(terminal_invalidation_controller, 506);
    Access::completeOpenAttempt(terminal_invalidation_controller, 706);
    const auto terminal_retired =
        Access::invalidateRenderer(terminal_invalidation_controller);
    Access::renderInvalidated(terminal_invalidation_controller,
                              terminal_retired);
    expect(!Access::hasStartupPlaybackSync(terminal_invalidation_controller) &&
               Access::hasRenderRecovery(terminal_invalidation_controller) &&
               Access::recoveryPaused(terminal_invalidation_controller) &&
               Access::recoveryIsFullReload(
                   terminal_invalidation_controller),
           "terminal startup reloads only in the live paused state");
    const auto terminal_replacement =
        Access::makeRendererReady(terminal_invalidation_controller);
    const auto terminal_attempt = Access::seedFullReloadAttempt(
        terminal_invalidation_controller, terminal_replacement, 506, false);
    Access::completeRecoveryAttempt(terminal_invalidation_controller,
                                    terminal_attempt);
    expect(Access::hasRenderRecovery(terminal_invalidation_controller) &&
               Access::recoveryPaused(terminal_invalidation_controller) &&
               Access::committedRenderStamp(terminal_invalidation_controller) ==
                   terminal_replacement.stamp,
           "terminal full reload binds the replacement without autoplay");
    Access::commitRecoveryState(terminal_invalidation_controller, true, false,
                                true, 0.0, 12.0);
    expect(!Access::hasRenderRecovery(terminal_invalidation_controller) &&
               terminal_invalidation_controller.paused() &&
               Access::eof(terminal_invalidation_controller) &&
               nearlyEqual(terminal_invalidation_controller.duration(),
                           12.0) &&
               nearlyEqual(terminal_invalidation_controller.trimOut(), 12.0) &&
               !terminal_invalidation_controller.playing(),
           "terminal replacement completes on a paused, restartable frame");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    Access::setCachedTransportState(controller, 10.0, false, false, false);
    Access::setDuration(controller, 100.0);
    expect(Access::beginNativeScrub(controller),
           "preview-failure fixture owns one gesture");
    const std::uint64_t gesture = Access::nativeScrubGesture(controller);
    Access::NativePreviewProbe previews;
    expect(Access::submitNativePreview(controller, 20.0, previews),
           "preview-failure A dispatches");
    const std::uint64_t request_a = Access::nativePreviewRequest(controller);
    expect(Access::submitNativePreview(controller, 30.0, previews),
           "preview-failure B coalesces");
    const std::uint64_t request_b = Access::nativePreviewRequest(controller);
    expect(Access::submitNativePreview(controller, 40.0, previews),
           "preview-failure C replaces pending B");
    const std::uint64_t request_c = Access::nativePreviewRequest(controller);

    expect(!Access::failNativePreview(controller, gesture, request_b,
                                      &previews) &&
               previews.submissions == 1 &&
               Access::nativeDispatchedPreviewRequest(controller) == request_a &&
               nearlyEqual(controller.position(), 40.0),
           "failure for never-dispatched B is stale and cannot move the handle");
    expect(Access::failNativePreview(controller, gesture, request_a,
                                    &previews) &&
               previews.submissions == 2 &&
               previews.requests.back() == request_c &&
               Access::nativeDispatchedPreviewRequest(controller) == request_c &&
               nearlyEqual(controller.position(), 40.0),
           "exact A failure frees one slot and dispatches only latest C");
    expect(Access::failNativePreview(controller, gesture, request_c,
                                    &previews) &&
               previews.submissions == 2 &&
               Access::nativeDispatchedPreviewRequest(controller) == 0 &&
               nearlyEqual(controller.position(), 40.0),
           "latest C failure clears demand without retry or PTS regression");
    expect(Access::submitNativePreview(controller, 50.0, previews) &&
               previews.submissions == 3 &&
               Access::nativeDispatchedPreviewRequest(controller) ==
                   previews.requests.back() &&
               nearlyEqual(controller.position(), 50.0),
           "the next pointer move reuses the idle slot after latest failure");
    Access::invalidateNativeSeek(controller);
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    Access::setCachedTransportState(controller, 10.0, false, false, false);
    Access::setDuration(controller, 100.0);
    expect(Access::beginNativeScrub(controller),
           "failed-lane retry fixture owns one gesture");
    const std::uint64_t gesture = Access::nativeScrubGesture(controller);
    Access::NativePreviewProbe previews;
    expect(Access::submitNativePreview(controller, 20.0, previews),
           "failed-lane retry A dispatches");
    const std::uint64_t request_a = Access::nativePreviewRequest(controller);
    expect(Access::submitNativePreview(controller, 30.0, previews),
           "failed-lane retry B coalesces");
    Access::rejectNativePreview(previews);
    expect(Access::failNativePreview(controller, gesture, request_a,
                                    &previews) &&
               previews.submissions == 2 &&
               nearlyEqual(previews.targets.back(), 30.0) &&
               Access::nativeDispatchedPreviewRequest(controller) == 0 &&
               nearlyEqual(controller.position(), 30.0),
           "A failure attempts latest B once and synchronous refusal leaves "
           "the slot idle without moving the handle");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    const QUrl source(QStringLiteral("wam-test://tickets/current"));
    expect(Access::initializeEngine(controller),
           "A/V recovery has a live libmpv client");
    const auto ready = Access::makeRendererReady(controller);
    expect(ready.stamp != 0, "a synthetic renderer generation becomes Ready");
    Access::seedCommittedMedia(controller, source, 11, ready, 177, 1, 2, 3,
                               true);

    Access::setCachedPlaybackState(controller, 84.25, true);

    const auto retired = Access::invalidateRenderer(controller);
    expect(retired == ready, "renderer teardown retires the committed ticket");
    Access::applyObservedPlaybackState(controller, 0.0, false);
    expect(controller.paused(),
           "retired-renderer pause events cannot erase paused recovery");
    expect(nearlyEqual(controller.position(), 84.25),
           "retired-renderer position events cannot erase seek recovery");
    Access::renderInvalidated(controller, retired);
    expect(!Access::hasPendingOpen(controller),
           "ordinary A/V recovery never queues a replacement loadfile");
    expect(Access::hasCommittedOpen(controller) &&
               Access::committedEntry(controller) == 177,
           "ordinary A/V recovery retains the committed playlist entry");
    expect(Access::hasRenderRecovery(controller),
           "renderer recovery preserves playback state");
    expect(Access::recoveryIsVideoReselect(controller),
           "an active audio track selects the state-preserving vid path");

    const auto replacement = Access::makeRendererReady(controller);
    expect(Access::flush(controller, replacement),
           "the replacement generation accepts an asynchronous vid request");
    expect(Access::hasRecoveryAttempt(controller) &&
               Access::recoveryAttemptIsVideoReselect(controller),
           "A/V recovery queues only exact numeric video reselection");
    const auto recovery_attempt = Access::recoveryAttemptId(controller);
    Access::playbackReady(controller);
    expect(!Access::recoveryPlaybackRestarted(controller),
           "a restart predating the command reply is rejected as stale");
    Access::completeRecoveryAttempt(controller, recovery_attempt);
    expect(Access::hasRenderRecovery(controller),
           "a set-property reply alone cannot consume recovery");
    expect(Access::committedEntry(controller) == 177,
           "video reselection preserves subtitle and track-bearing entry");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    Access::setCachedTransportState(controller, 0.0, false, false, false);
    Access::setDuration(controller, 1000.0);
    expect(Access::beginNativeScrub(controller),
           "failure replacement stress owns one native gesture");
    const std::uint64_t gesture = Access::nativeScrubGesture(controller);
    Access::NativePreviewProbe previews;
    expect(Access::submitNativePreview(controller, 1.0, previews),
           "failure replacement stress dispatches A");
    const std::uint64_t first = Access::nativePreviewRequest(controller);
    for (unsigned index = 2; index <= 512; ++index) {
      expect(Access::submitNativePreview(controller, index, previews),
             "failure replacement stress retains latest movement");
    }
    const std::uint64_t latest = Access::nativePreviewRequest(controller);
    expect(previews.submissions == 1 &&
               Access::failNativePreview(controller, gesture, first,
                                         &previews) &&
               previews.submissions == 2 && previews.requests.back() == latest &&
               Access::nativeDispatchedPreviewRequest(controller) == latest &&
               nearlyEqual(controller.position(), 512.0),
           "A failure after 512 movements dispatches exactly the 512th desire");
    expect(Access::failNativePreview(controller, gesture, latest, &previews) &&
               previews.submissions == 2 &&
               Access::nativeDispatchedPreviewRequest(controller) == 0 &&
               nearlyEqual(controller.position(), 512.0),
           "latest failure ends stress demand without recursive retry");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    expect(Access::initializeEngine(controller),
           "recovery barrier can initialize libmpv without loading media");
    const auto ready = Access::makeRendererReady(controller);
    mpv_handle *handle = Access::core(controller)->handle();
    expect(handle != nullptr, "recovery barrier has a live libmpv handle");
    if (handle) {
      const QUrl source(QStringLiteral("wam-test://tickets/recovery-barrier"));
      int pause = 0;
      expect(mpv_set_property(handle, "pause", MPV_FORMAT_FLAG, &pause) >= 0,
             "idle libmpv accepts the recovery pause baseline");
      Access::seedCommittedRecovery(controller, source, 61, ready, 902, 0.0,
                                    true);

      Access::startFile(controller, 901);
      Access::playbackReady(controller);
      expect(Access::hasRenderRecovery(controller),
             "a stale FILE_LOADED cannot consume current recovery");
      expect(!readFlag(handle, "pause"),
             "a stale FILE_LOADED cannot alter current pause state");

      Access::startFile(controller, 902);
      Access::playbackReady(controller);
      expect(Access::hasRenderRecovery(controller) &&
                 Access::recoveryCompletionQueued(controller),
             "the matching FILE_LOADED queues a gated transport refresh");
      expect(readFlag(handle, "pause"),
             "the matching FILE_LOADED restores pause synchronously");
      expect(!Access::livePlaybackPositionAvailable(controller),
             "idle/nonseekable playback may legitimately omit time-pos");
      expect(!Access::livePlaybackEofAvailable(controller),
             "idle playback may legitimately omit eof-reached");
      Access::finishQueuedRecoveryCompletion(controller);
      expect(!Access::hasRenderRecovery(controller),
             "queued completion consumes recovery without time-pos");
      expect(controller.lastError().isEmpty(),
             "unavailable time-pos is not a recovery error");
      expect(controller.paused() && Access::idle(controller),
             "queued completion publishes live paused/idle state");
      expect(!Access::eof(controller),
             "unavailable live EOF preserves the cached non-EOF state");
      expect(nearlyEqual(controller.position(), 0.0),
             "queued completion preserves captured position without time-pos");

      pause = 0;
      expect(mpv_set_property(handle, "pause", MPV_FORMAT_FLAG, &pause) >= 0,
             "idle libmpv resets the failure-path pause baseline");
      Access::seedCommittedRecovery(controller, source, 62, ready, 903, 84.25,
                                    true);
      Access::startFile(controller, 903);
      expect(Access::hasRenderRecovery(controller),
             "recovery remains authoritative until matching readiness");
      expect(!readFlag(handle, "pause"),
             "pending readiness cannot alter pause state");

      controller.play();
      controller.seekTo(42.0);
      expect(!Access::recoveryPaused(controller),
             "play during recovery supersedes the captured pause state");
      expect(nearlyEqual(Access::recoveryPosition(controller), 42.0),
             "seek during recovery supersedes the captured position");
      controller.pause();
      expect(Access::recoveryPaused(controller),
             "pause during recovery becomes the state restored at readiness");
    }
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    const auto ready = Access::makeRendererReady(controller);
    const QUrl source(
        QStringLiteral("wam-test://tickets/coherent-recovery-commit"));
    Access::seedCommittedRecovery(controller, source, 63, ready, 904, 93.0,
                                  false);

    // Model transient reload observations that must not survive the recovery
    // gate and leave QML showing Play while libmpv is advancing.
    Access::setCachedTransportState(controller, 93.0, true, true, true);
    int paused_changes = 0;
    int playing_changes = 0;
    bool signal_state_was_coherent = true;
    QObject::connect(&controller, &wam::qt::PlayerController::pausedChanged,
                     &controller, [&] {
                       ++paused_changes;
                       signal_state_was_coherent =
                           signal_state_was_coherent &&
                           !Access::hasRenderRecovery(controller) &&
                           !controller.paused() && controller.playing() &&
                           nearlyEqual(controller.position(), 114.0);
                     });
    QObject::connect(&controller, &wam::qt::PlayerController::playingChanged,
                     &controller, [&] { ++playing_changes; });

    Access::queueRecoveryCompletion(controller);
    expect(Access::hasRenderRecovery(controller) &&
               Access::recoveryCompletionQueued(controller),
           "successful recovery keeps observations gated until its queued "
           "transport refresh");
    Access::applyObservedTimeline(controller, 1.0, 2.0, false, false, false);
    expect(controller.paused() && Access::idle(controller) &&
               Access::eof(controller) &&
               nearlyEqual(controller.position(), 93.0),
           "same-drain reload observations remain gated before completion");

    Access::commitRecoveryState(controller, false, false, false, 114.0);
    expect(!Access::hasRenderRecovery(controller) && controller.playing() &&
               !controller.paused() && !Access::idle(controller) &&
               !Access::eof(controller) &&
               nearlyEqual(controller.position(), 114.0),
           "unpaused recovery publishes the sampled live transport state");
    expect(paused_changes == 1 && playing_changes == 1 &&
               signal_state_was_coherent,
           "recovery completion emits one coherent playing transition");

    wam::qt::PlayerController paused_controller;
    const auto paused_ready = Access::makeRendererReady(paused_controller);
    Access::seedCommittedRecovery(paused_controller, source, 64, paused_ready,
                                  905, 84.0, true);
    Access::setCachedTransportState(paused_controller, 83.0, false, false,
                                    false);
    Access::queueRecoveryCompletion(paused_controller);
    Access::commitRecoveryState(paused_controller, true, false, false, 84.0);
    expect(!Access::hasRenderRecovery(paused_controller) &&
               paused_controller.paused() &&
               !paused_controller.playing() &&
               !Access::idle(paused_controller) &&
               !Access::eof(paused_controller) &&
               nearlyEqual(paused_controller.position(), 84.0),
           "paused recovery remains paused while refreshing idle/eof/position");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    const QUrl source(QStringLiteral("wam-test://tickets/completion-races"));

    wam::qt::PlayerController terminal_controller;
    const auto terminal_ready =
        Access::makeRendererReady(terminal_controller);
    Access::seedCommittedRecovery(terminal_controller, source, 66,
                                  terminal_ready, 906, 119.0, false);
    expect(!Access::recoveryAcceptsLiveState(terminal_controller, true, false,
                                             false) &&
               Access::recoveryAcceptsLiveState(terminal_controller, true,
                                                false, true) &&
               Access::recoveryAcceptsLiveState(terminal_controller, true,
                                                true, false),
           "only live EOF/idle may override an unpaused recovery intent");
    Access::queueRecoveryCompletion(terminal_controller);
    Access::endFile(terminal_controller, MPV_END_FILE_REASON_EOF, 906);
    Access::finishQueuedRecoveryCompletion(terminal_controller);
    QCoreApplication::processEvents(QEventLoop::AllEvents);
    QCoreApplication::processEvents(QEventLoop::AllEvents);
    expect(!Access::hasRenderRecovery(terminal_controller) &&
               Access::eof(terminal_controller) &&
               !terminal_controller.playing(),
           "natural EOF supersedes an already queued recovery completion");

    wam::qt::PlayerController mutation_controller;
    expect(Access::initializeEngine(mutation_controller),
           "transport-race recovery has a live libmpv client");
    const auto mutation_ready = Access::makeRendererReady(mutation_controller);
    Access::seedCommittedRecovery(mutation_controller, source, 67,
                                  mutation_ready, 907, 31.0, false);
    Access::queueRecoveryCompletion(mutation_controller);
    mutation_controller.pause();
    mutation_controller.play();
    mutation_controller.seekTo(42.0);
    mutation_controller.pause();
    expect(Access::recoveryCompletionQueued(mutation_controller) &&
               Access::recoveryPaused(mutation_controller) &&
               !Access::recoveryTransportRestored(mutation_controller) &&
               nearlyEqual(Access::recoveryPosition(mutation_controller),
                           42.0),
           "play/pause/seek after queueing supersede captured transport");
    const bool latest_transport_settled = processEventsUntil([&] {
      // libmpv property writes complete asynchronously, and recovery completion
      // itself advances through zero-delay Qt timers. Pump both boundaries
      // before asserting the final user intent; their relative latency differs
      // across libmpv backends and operating systems.
      Access::drainMpvEvents(mutation_controller);
      return !Access::hasRenderRecovery(mutation_controller) &&
             mutation_controller.paused() &&
             nearlyEqual(mutation_controller.position(), 42.0);
    });
    expect(latest_transport_settled,
           "queued user transport settles within the bounded event drain");
    expect(!Access::hasRenderRecovery(mutation_controller),
           "new user intent completes the queued recovery");
    expect(mutation_controller.paused(),
           "newest queued user pause remains authoritative");
    expect(nearlyEqual(mutation_controller.position(), 42.0),
           "newest queued user seek remains authoritative");
    expect(mutation_controller.lastError().isEmpty(),
           "queued user transport changes do not create a recovery error");

    wam::qt::PlayerController invalidation_controller;
    const auto invalidation_ready =
        Access::makeRendererReady(invalidation_controller);
    Access::seedCommittedRecovery(invalidation_controller, source, 68,
                                  invalidation_ready, 908, 51.0, false);
    Access::queueRecoveryCompletion(invalidation_controller);
    const auto retired = Access::invalidateRenderer(invalidation_controller);
    Access::renderInvalidated(invalidation_controller, retired);
    expect(Access::hasRenderRecovery(invalidation_controller) &&
               !Access::recoveryCompletionQueued(invalidation_controller) &&
               Access::committedRenderStamp(invalidation_controller) == 0,
           "a second invalidation retires an already queued completion token");
    Access::finishQueuedRecoveryCompletion(invalidation_controller);
    expect(Access::hasRenderRecovery(invalidation_controller) &&
               Access::committedRenderStamp(invalidation_controller) == 0,
           "the retired completion cannot ungate the next render generation");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    const auto ready = Access::makeRendererReady(controller);
    const QUrl source(QStringLiteral("wam-test://tickets/retry-exhaustion"));
    Access::seedCommittedRecovery(controller, source, 65, ready, 965, 0.0,
                                  true);
    Access::exhaustRecoveryRetry(
        controller, QStringLiteral("Unable to restore selected tracks."));
    expect(!Access::hasRenderRecovery(controller) &&
               !controller.lastError().isEmpty() &&
               !Access::hasReadyApi(controller) &&
               Access::core(controller)->handle() == nullptr,
           "bounded restore retry exhaustion degrades without resolving a "
           "dormant mpv table");
    Access::applyObservedTimeline(controller, 5.0, 25.0, false, false,
                                  false);
    expect(!controller.paused() && nearlyEqual(controller.position(), 5.0) &&
               nearlyEqual(controller.duration(), 25.0),
           "degraded recovery accepts live observations again");
  }

  {
    // A video reselect whose entry fails escalates to a full reload while a
    // restore retry is queued; that stale retry must not strand the budget.
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    const auto ready = Access::makeRendererReady(controller);
    const QUrl source(QStringLiteral("wam-test://tickets/escalated-retry"));
    Access::seedCommittedRecovery(controller, source, 66, ready, 966, 12.0,
                                  false);
    Access::setRecoveryVideoReselect(controller);
    Access::scheduleRecoveryRetry(
        controller, QStringLiteral("Restored video output did not become ready."));
    Access::endFile(controller, MPV_END_FILE_REASON_ERROR, 966,
                    MPV_ERROR_LOADING_FAILED);
    expect(Access::recoveryIsFullReload(controller),
           "an unloaded reselect escalates to a full reload");
    QCoreApplication::processEvents();
    Access::acceptRecoveryGeneration(controller, ready);
    for (int attempt = 0; attempt < 8 && Access::hasRenderRecovery(controller);
         ++attempt) {
      Access::scheduleRecoveryRetry(
          controller, QStringLiteral("Unable to restore selected media tracks."));
      // Long enough for the slowest (50 ms) retry timer to fire.
      static_cast<void>(processEventsUntil([] { return false; },
                                           std::chrono::milliseconds(80)));
    }
    expect(!Access::hasRenderRecovery(controller) &&
               !controller.lastError().isEmpty(),
           "restore failures after escalation still retry, then degrade");
  }


  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    expect(Access::initializeEngine(controller),
           "video-only recovery has a live libmpv client");
    const auto ready = Access::makeRendererReady(controller);
    const QUrl source(QStringLiteral("wam-test://tickets/video-only"));
    const QUrl replacement_source(
        QStringLiteral("https://tickets.invalid/replacement"));
    Access::seedCommittedMedia(controller, source, 71, ready, 177, 1, 0, 0,
                               false);
    Access::seedAttachedSubtitle(
        controller, std::filesystem::path("/tmp/wam-generated.srt"));

    const auto retired = Access::invalidateRenderer(controller);
    Access::endFile(controller, MPV_END_FILE_REASON_ERROR, 177,
                    MPV_ERROR_LOADING_FAILED);
    expect(controller.lastError().isEmpty(),
           "video-only VO error before invalidation is deferred");
    Access::renderInvalidated(controller, retired);
    expect(Access::recoveryIsFullReload(controller),
           "video-only media selects the guarded full-reload fallback");
    expect(Access::recoverySubtitleCount(controller) == 1,
           "video-only fallback snapshots WAM subtitle attachments");
    expect(Access::recoveryAudioTrack(controller) == 0 &&
               Access::recoverySubtitleTrack(controller) == 0,
           "full reload preserves explicit aid=no and sid=no selections");
    expect(!Access::hasPendingOpen(controller) &&
               Access::committedEntry(controller) == 177,
           "fallback intent retains the committed entry until accepted");

    const auto replacement = Access::makeRendererReady(controller);
    expect(Access::flush(controller, replacement),
           "video-only fallback queues against the replacement generation");
    expect(Access::hasRecoveryAttempt(controller) &&
               Access::recoveryAttemptIsFullReload(controller),
           "only confirmed video-only recovery queues loadfile");
    const std::uint64_t stale_attempt =
        Access::recoveryAttemptId(controller);
    Access::startFile(controller, 188);
    Access::endFile(controller, MPV_END_FILE_REASON_ERROR, 177,
                    MPV_ERROR_LOADING_FAILED);
    expect(controller.lastError().isEmpty() &&
               Access::activeEntry(controller) == 188,
           "a stale old-entry error cannot poison a started fallback");

    expect(controller.open(replacement_source),
           "a newer user open supersedes video-only recovery");
    expect(Access::attachedSubtitleCount(controller) == 1,
           "a pending replacement retains rollback subtitle state");
    Access::completeRecoveryAttempt(controller, stale_attempt);
    expect(Access::hasPendingOpen(controller) &&
               Access::pendingSource(controller) == replacement_source,
           "a stale fallback reply cannot clear a newer Open");
    controller.stop();
    Access::completeRecoveryAttempt(controller, stale_attempt);
    expect(!Access::hasPendingOpen(controller) &&
               !Access::hasRenderRecovery(controller) &&
               Access::attachedSubtitleCount(controller) == 0,
           "Stop clears fallback, subtitle snapshot and stale replies");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    expect(Access::initializeEngine(controller),
           "audio-only recovery has a live libmpv client");
    const auto ready = Access::makeRendererReady(controller);
    const QUrl source(QStringLiteral("wam-test://tickets/audio-only"));
    Access::seedCommittedMedia(controller, source, 72, ready, 272, 0, 2, 0,
                               true);
    Access::setCachedPlaybackState(controller, 10.0, false);
    const auto retired = Access::invalidateRenderer(controller);
    Access::renderInvalidated(controller, retired);
    expect(Access::recoveryIsNoReselection(controller),
           "audio-only media requires no video-track operation");
    const auto replacement = Access::makeRendererReady(controller);
    expect(Access::flush(controller, replacement),
           "audio-only recovery accepts a replacement renderer");
    expect(!Access::hasRecoveryAttempt(controller),
           "audio-only recovery queues neither vid nor loadfile");
    expect(Access::hasRenderRecovery(controller) &&
               Access::recoveryCompletionQueued(controller),
           "audio-only adoption keeps observations gated through completion");
    Access::commitRecoveryState(controller, false, false, false, 10.0);
    expect(!Access::hasRenderRecovery(controller) &&
               nearlyEqual(controller.position(), 10.0),
           "unpaused audio-only adoption never seeks to its old timestamp");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    const auto ready = Access::makeRendererReady(controller);
    const QUrl source(QStringLiteral("wam-test://tickets/pre-file-loaded"));
    Access::seedCommittedMedia(controller, source, 73, ready, 373, 1, 2, 0,
                               true);
    Access::clearTrackSnapshot(controller);
    const auto retired = Access::invalidateRenderer(controller);
    Access::renderInvalidated(controller, retired);
    expect(Access::recoveryIsFullReload(controller),
           "invalidation before FILE_LOADED uses the safe reload path");
    expect(!Access::recoveryTrackSnapshotProven(controller),
           "the pre-FILE_LOADED placeholder is explicitly unproven");

    const auto replacement = Access::makeRendererReady(controller);
    Access::finishRecoveryWithLiveSnapshot(controller, 1, 2, 0, true);
    const auto retired_again = Access::invalidateRenderer(controller);
    expect(retired_again == replacement,
           "the successfully recovered renderer can invalidate again");
    Access::renderInvalidated(controller, retired_again);
    expect(Access::recoveryIsVideoReselect(controller) &&
               Access::recoveryTrackSnapshotProven(controller),
           "a second invalidation uses the proven live A/V snapshot");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    const auto ready = Access::makeRendererReady(controller);
    const QUrl source(QStringLiteral("wam-test://tickets/reload-restart-order"));
    Access::seedCommittedMedia(controller, source, 74, ready, 474, 1, 0, 0,
                               false);
    Access::clearTrackSnapshot(controller);
    Access::renderInvalidated(controller, Access::invalidateRenderer(controller));
    const auto replacement = Access::makeRendererReady(controller);
    const std::uint64_t reload = Access::seedFullReloadAttempt(
        controller, replacement, 475, false);
    Access::startFile(controller, 475);
    Access::playbackReady(controller);
    Access::completeRecoveryAttempt(controller, reload);
    expect(Access::hasRenderRecovery(controller) &&
               Access::recoveryPlaybackRestarted(controller),
           "a reload's restart that beats its command reply still counts");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    expect(Access::authoritativePlaylistEntry(202, 101) == 202,
           "B's live playlist entry outranks a queued START_FILE from A");
    expect(Access::authoritativePlaylistEntry(-1, 202) == 202,
           "captured START_FILE remains the fallback before live position");
    expect(Access::authoritativePlaylistEntry(303, 202) == 303,
           "a retried FullReload reply rejects its stale-generation START");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    const auto ready = Access::makeRendererReady(controller);
    const QUrl playlist(QStringLiteral("wam-test://playlist/root"));
    const QUrl promoted_child(
        QStringLiteral("wam-test://playlist/promoted-child"));
    Access::seedCommittedMedia(controller, playlist, 75, ready, 10, 1, 0, 0,
                               false);
    Access::endFile(controller, MPV_END_FILE_REASON_REDIRECT, 10, 0, 100, 3);
    Access::startFile(controller, 101);
    Access::setCommittedEntrySource(controller, promoted_child);
    Access::setCommittedPlaylistPosition(controller, 1);
    Access::clearTrackSnapshot(controller);
    const auto retired = Access::invalidateRenderer(controller);
    Access::renderInvalidated(controller, retired);
    expect(Access::recoveryIsFullReload(controller) &&
               Access::recoveryReloadSource(controller) == promoted_child &&
               Access::recoveryReloadSource(controller) != playlist &&
               Access::recoveryPlaylistPosition(controller) == 1 &&
               Access::recoveryPreservesPlaylistContext(controller),
           "promoted-child FullReload retains the exact child playlist index");

    const auto replacement = Access::makeRendererReady(controller);
    const std::uint64_t recovery_attempt = Access::seedFullReloadAttempt(
        controller, replacement, 101, true);
    Access::completeRecoveryAttempt(controller, recovery_attempt);
    expect(Access::committedEntry(controller) == 101 &&
               Access::recoveryPlaylistPosition(controller) == 1,
           "playlist-play-index recovery resumes promoted child N");

    Access::finishRecoveryForTest(controller, replacement);
    Access::endFile(controller, MPV_END_FILE_REASON_EOF, 101);
    Access::startFile(controller, 102);
    expect(Access::committedEntry(controller) == 102 &&
               Access::activeEntry(controller) == 102 &&
               !Access::eof(controller),
           "promoted child N keeps its playlist continuation to sibling N+1");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    expect(Access::initializeEngine(controller),
           "EOF recovery lineage has a live libmpv client");
    const auto ready = Access::makeRendererReady(controller);
    const QUrl source(QStringLiteral("wam-test://tickets/eof-recovery"));
    Access::seedCommittedMedia(controller, source, 79, ready, 10, 1, 2, 0,
                               true);
    Access::setCachedPlaybackState(controller, 30.0, false);
    Access::endFile(controller, MPV_END_FILE_REASON_REDIRECT, 10, 0, 100, 2);
    Access::startFile(controller, 100);

    const auto retired = Access::invalidateRenderer(controller);
    Access::renderInvalidated(controller, retired);
    Access::endFile(controller, MPV_END_FILE_REASON_EOF, 100);
    expect(Access::hasRenderRecovery(controller) &&
               Access::recoveryIsNoReselection(controller) &&
               Access::recoveryVideoTrack(controller) == -1 &&
               Access::committedRenderStamp(controller) == 0,
           "EOF keeps only neutral generation adoption while renderer waits");

    Access::startFile(controller, 101);
    expect(Access::hasRenderRecovery(controller) &&
               Access::committedEntry(controller) == 101 &&
               !Access::recoveryTrackSnapshotProven(controller),
           "an accepted sibling starts with a fresh unproven snapshot");
    const auto replacement = Access::makeRendererReady(controller);
    expect(Access::flush(controller, replacement) &&
               Access::committedRenderStamp(controller) == replacement.stamp,
           "the sibling binds to the accepted replacement renderer");
    Access::applyObservedTimeline(controller, 9.0, 90.0, true, true, true);
    expect(!controller.paused() && nearlyEqual(controller.position(), 0.0) &&
               nearlyEqual(controller.duration(), 0.0) &&
               !Access::eof(controller),
           "sibling observations remain gated until its fresh snapshot");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    const auto ready = Access::makeRendererReady(controller);
    const QUrl source(QStringLiteral("wam-test://tickets/redirect"));
    Access::seedCommittedMedia(controller, source, 81, ready, 10, 1, 2, 0,
                               true);

    Access::endFile(controller, MPV_END_FILE_REASON_REDIRECT, 10, 0, 100, 3);
    Access::startFile(controller, 101);
    expect(Access::committedEntry(controller) == 101,
           "a child inside an inserted redirect range is promoted");
    Access::endFile(controller, MPV_END_FILE_REASON_REDIRECT, 101, 0, 200,
                    2);
    Access::startFile(controller, 201);
    expect(Access::committedEntry(controller) == 201,
           "a nested redirect child is promoted through retained lineage");

    Access::startFile(controller, 999);
    expect(Access::activeEntry(controller) == -1 &&
               Access::committedEntry(controller) == 201,
           "an unknown START_FILE cannot enter current lineage");
    Access::startFile(controller, 201);
    Access::endFile(controller, MPV_END_FILE_REASON_EOF, 201);
    expect(Access::eof(controller),
           "EOF from a promoted redirect child reaches current playback");

    Access::startFile(controller, 200);
    expect(!Access::eof(controller) &&
               Access::committedEntry(controller) == 200,
           "the next accepted redirect sibling clears prior-child EOF");
    Access::applyObservedTimeline(controller, 5.0, 50.0, false, false,
                                  false);
    Access::endFile(controller, MPV_END_FILE_REASON_ERROR, 200,
                    MPV_ERROR_LOADING_FAILED);
    expect(!controller.lastError().isEmpty() && controller.paused() &&
               Access::idle(controller) &&
               nearlyEqual(controller.position(), 0.0) &&
               nearlyEqual(controller.duration(), 0.0),
           "a child error synchronously publishes terminal playback state");

    wam::qt::PlayerController unknown_controller;
    const auto unknown_ready = Access::makeRendererReady(unknown_controller);
    Access::seedCommittedMedia(unknown_controller, source, 82, unknown_ready,
                               -1, 1, 2, 0, true);
    Access::startFile(unknown_controller, 500);
    expect(Access::activeEntry(unknown_controller) == -1 &&
               Access::committedEntry(unknown_controller) == -1,
           "an unknown committed ID is never treated as a wildcard");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    const auto ready = Access::makeRendererReady(controller);
    const QUrl source_a(QStringLiteral("wam-test://observations/a"));
    const QUrl source_b(QStringLiteral("wam-test://observations/b"));
    Access::seedCommittedMedia(controller, source_a, 91, ready, 901, 1, 2,
                               0, true);
    Access::applyObservedTimeline(controller, 10.0, 50.0, false, false,
                                  false);
    expect(!controller.paused() && nearlyEqual(controller.position(), 10.0) &&
               nearlyEqual(controller.duration(), 50.0) &&
               !Access::idle(controller) && !Access::eof(controller),
           "current-entry observations establish the playback baseline");

    Access::seedPendingReplacement(controller, source_b, 92);
    Access::applyObservedTimeline(controller, 1.0, 2.0, true, true, true);
    expect(!controller.paused() && nearlyEqual(controller.position(), 10.0) &&
               nearlyEqual(controller.duration(), 50.0) &&
               !Access::idle(controller) && !Access::eof(controller),
           "old-entry observations are suppressed while replacement waits");

    controller.stop();
    Access::applyObservedTimeline(controller, 9.0, 90.0, false, false, true);
    expect(controller.paused() && nearlyEqual(controller.position(), 0.0) &&
               nearlyEqual(controller.duration(), 0.0) &&
               Access::idle(controller) && !Access::eof(controller),
           "late pause/time/duration/idle/eof observations cannot undo Stop");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    const QUrl source(QStringLiteral("wam-test://tickets/before-reply"));
    const auto ready = Access::makeRendererReady(controller);
    Access::seedOpenAttempt(controller, source, 21, 2, ready);
    const auto retired = Access::invalidateRenderer(controller);
    Access::renderInvalidated(controller, retired);
    expect(Access::hasPendingOpen(controller),
           "invalidation before a reply preserves the pending request");
    expect(Access::activeAttempt(controller) == 0,
           "invalidation retires the old-generation active attempt");
    Access::completeOpenAttempt(controller, 2);
    expect(Access::hasPendingOpen(controller),
           "a stale old-generation reply cannot clear pending intent");
    expect(controller.source().isEmpty(),
           "a stale old-generation reply cannot publish ghost media");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    const QUrl source(QStringLiteral("wam-test://tickets/stop"));
    const auto ready = Access::makeRendererReady(controller);
    Access::seedOpenAttempt(controller, source, 31, 3, ready);
    Access::completeOpenAttempt(controller, 3);
    const auto retired = Access::invalidateRenderer(controller);
    controller.stop();
    Access::renderInvalidated(controller, retired);
    expect(!Access::hasPendingOpen(controller),
           "a queued invalidation cannot resurrect media after Stop");
    expect(!Access::hasRenderRecovery(controller),
           "Stop clears queued renderer recovery state");
    expect(controller.source().isEmpty(),
           "Stop keeps the visible source empty after stale callbacks");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    const auto ready = Access::makeRendererReady(controller);
    const QUrl source_a(QStringLiteral("wam-test://tickets/a"));
    const QUrl source_b(QStringLiteral("wam-test://tickets/b"));
    Access::seedOpenAttempt(controller, source_a, 41, 4, ready);
    Access::seedOpenAttempt(controller, source_b, 42, 5, ready);
    Access::completeOpenAttempt(controller, 4);
    expect(Access::hasPendingOpen(controller),
           "a stale A reply cannot clear the newer B request");
    expect(Access::pendingSource(controller) == source_b,
           "the newer B source remains authoritative");
    expect(Access::activeAttempt(controller) == 5,
           "the newer B attempt remains active after a stale A reply");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    const auto ready = Access::makeRendererReady(controller);
    const QUrl source(QStringLiteral("wam-test://tickets/error"));
    Access::seedOpenAttempt(controller, source, 45, 8, ready);
    Access::completeOpenAttempt(controller, 8, MPV_ERROR_LOADING_FAILED);
    expect(!Access::hasPendingOpen(controller),
           "a current command failure terminates that pending attempt");
    expect(controller.source().isEmpty() && !controller.hasMedia(),
           "a failed command cannot publish ghost media");
    expect(!Access::hasReadyApi(controller) &&
               Access::core(controller)->handle() == nullptr &&
               !controller.lastError().isEmpty(),
           "a synthetic dormant failure reports a stable fallback detail "
           "without resolving libmpv");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    const QUrl source(QStringLiteral("wam-test://tickets/failure"));
    int error_notifications = 0;
    QObject::connect(&controller, &wam::qt::PlayerController::lastErrorChanged,
                     [&error_notifications] { ++error_notifications; });
    const auto failed = Access::makeRendererFailed(controller);
    Access::seedOpenAttempt(controller, source, 51, 6, failed);
    Access::renderFailed(controller, QStringLiteral("renderer failed"),
                         failed);
    Access::renderFailed(controller, QStringLiteral("renderer failed"),
                         failed);
    expect(error_notifications == 1,
           "one failed renderer generation reports exactly one error");
    expect(Access::retryRenderer(controller),
           "an explicit retry advances a failed renderer generation");
    const auto failed_again = Access::makeRendererFailed(controller);
    Access::renderFailed(controller, QStringLiteral("renderer failed again"),
                         failed_again);
    expect(error_notifications == 2,
           "a new failed generation may report one new error");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    expect(Access::initializeEngine(controller),
           "scrubbing tests have a live libmpv client");
    const auto ready = Access::makeRendererReady(controller);
    const QUrl source(QStringLiteral("wam-test://scrub/capacity-one"));
    Access::seedCommittedMedia(controller, source, 101, ready, 1001, 1, 2,
                               0, true);
    Access::setCachedTransportState(controller, 10.0, false, false, false);
    int playing = 0;
    mpv_set_property(Access::core(controller)->handle(), "pause",
                     MPV_FORMAT_FLAG, &playing);

    controller.beginScrub();
    expect(Access::hasScrub(controller) && !controller.paused(),
           "beginScrub captures playing intent while physically pausing");
    QTimer *const scrub_timer = Access::scrubTimeoutTimer(controller);
    expect(scrub_timer && scrub_timer->isSingleShot() &&
               !Access::scrubTimeoutActive(controller),
           "one dormant single-shot timer is owned for the scrub gesture");
    Access::applyObservedPlaybackState(controller, 11.0, true);
    expect(!controller.paused() && nearlyEqual(controller.position(), 10.0),
           "physical pause and decoder position observations stay hidden");

    controller.previewSeekTo(20.0);
    const std::uint64_t first = Access::scrubCommand(controller);
    expect(std::string_view(Access::scrubCommandMode(controller)) ==
                   "absolute+keyframes" &&
               !Access::scrubCommandExact(controller),
           "pointer movement issues an approximate keyframe seek");
    expect(Access::scrubTimeoutTimer(controller) == scrub_timer &&
               Access::scrubTimeoutOwnsActiveCommand(controller) &&
               Access::scrubTimeoutCommand(controller) == first,
           "the reusable watchdog is armed to the full command identity");
    controller.previewSeekTo(30.0);
    controller.previewSeekTo(40.0);
    expect(first != 0 && Access::scrubCommand(controller) == first &&
               Access::scrubPendingTarget(controller) &&
               nearlyEqual(*Access::scrubPendingTarget(controller), 40.0),
           "preview traffic is capacity-one with one latest pending target");

    Access::scrubCommandReply(controller, first + 99);
    Access::scrubPlaybackRestart(controller);
    Access::scrubTimeout(controller, first + 99);
    expect(Access::scrubCommand(controller) == first &&
               Access::scrubTimeoutActive(controller) &&
               Access::scrubTimeoutCommand(controller) == first,
           "stale replies and restarts before SEEK cannot retire a flight");
    Access::scrubSeekStarted(controller);
    Access::scrubCommandReply(controller, first);
    expect(Access::scrubTimeoutActive(controller),
           "a successful command reply keeps the decoded-frame watchdog");
    Access::scrubRestart(controller, 7.0);
    const std::uint64_t second = Access::scrubCommand(controller);
    expect(second != 0 && second != first &&
               nearlyEqual(Access::scrubTarget(controller), 40.0) &&
               std::string_view(Access::scrubCommandMode(controller)) ==
                   "absolute+keyframes" &&
               Access::scrubTimeoutTimer(controller) == scrub_timer &&
               Access::scrubTimeoutOwnsActiveCommand(controller) &&
               Access::scrubTimeoutCommand(controller) == second,
           "an approximate restart at any finite position dispatches only "
           "the latest preview and rearms the same timer");

    controller.endScrub(55.0);
    expect(Access::scrubFinal(controller) &&
               Access::scrubPendingTarget(controller) &&
               nearlyEqual(*Access::scrubPendingTarget(controller), 55.0),
           "release during a preview retains its exact final target");
    Access::scrubSeekStarted(controller);
    Access::scrubRestart(controller, 40.0);
    expect(Access::scrubCommand(controller) == second,
           "restart before command reply waits without stacking work");
    Access::scrubCommandReply(controller, second);
    const std::uint64_t final = Access::scrubCommand(controller);
    expect(final != 0 && final != second &&
               nearlyEqual(Access::scrubTarget(controller), 55.0) &&
               Access::scrubCommandExact(controller) &&
               std::string_view(Access::scrubCommandMode(controller)) ==
                   "absolute+exact" &&
               Access::scrubTimeoutTimer(controller) == scrub_timer &&
               Access::scrubTimeoutOwnsActiveCommand(controller) &&
               Access::scrubTimeoutCommand(controller) == final,
           "release target becomes the one final exact command on the same "
           "watchdog");
    Access::scrubSeekStarted(controller);
    Access::scrubCommandReply(controller, final);
    Access::scrubRestart(controller, 54.0);
    expect(Access::hasScrub(controller) &&
               Access::scrubTimeoutOwnsActiveCommand(controller),
           "an early restart keeps its watchdog while exact convergence "
           "remains outside 50 ms");
    Access::scrubObservedPosition(controller, 55.0);
    expect(!Access::hasScrub(controller) && !controller.paused() &&
               !Access::scrubTimeoutActive(controller) &&
               Access::scrubTimeoutCommand(controller) == 0,
           "later exact position convergence restores play intent and "
           "cancels the reusable watchdog");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    expect(Access::initializeEngine(controller),
           "lineage-reset scrub test has a live libmpv client");
    const auto ready = Access::makeRendererReady(controller);
    const QUrl source(QStringLiteral("wam-test://scrub/lineage-reset"));
    Access::seedCommittedMedia(controller, source, 103, ready, 1003, 1, 2,
                               0, true);
    Access::setCachedTransportState(controller, 10.0, false, false, false);
    controller.beginScrub();
    controller.previewSeekTo(20.0);
    expect(Access::hasScrub(controller) && Access::scrubCommand(controller) != 0,
           "a mid-drag gesture owns an in-flight seek");
    Access::startNewLineage(controller);
    expect(!Access::hasScrub(controller) &&
               !Access::scrubTimeoutActive(controller),
           "a new lineage (stop, owner error) ends the scrub gesture with it");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    expect(Access::initializeEngine(controller),
           "scrub failure tests have a live libmpv client");
    const auto ready = Access::makeRendererReady(controller);
    const QUrl source(QStringLiteral("wam-test://scrub/fail-safe"));
    Access::seedCommittedMedia(controller, source, 102, ready, 1002, 1, 2,
                               0, true);
    Access::setCachedTransportState(controller, 5.0, true, false, false);
    int paused = 1;
    mpv_set_property(Access::core(controller)->handle(), "pause",
                     MPV_FORMAT_FLAG, &paused);

    controller.beginScrub();
    controller.previewSeekTo(-5.0);
    const std::uint64_t preview = Access::scrubCommand(controller);
    expect(nearlyEqual(Access::scrubTarget(controller), 0.0),
           "preview targets clamp to the current timeline");
    controller.play();
    controller.pause();
    controller.play();
    expect(!Access::scrubIntendsPause(controller),
           "play and pause update only post-gesture intent");
    controller.endScrub(500.0);
    Access::scrubCommandReply(controller, preview, MPV_ERROR_COMMAND);
    const std::uint64_t final = Access::scrubCommand(controller);
    expect(final != 0 && final != preview &&
               nearlyEqual(Access::scrubTarget(controller), 500.0),
           "a failed preview still dispatches the retained final target");
    Access::scrubTimeout(controller, final);
    expect(Access::hasScrub(controller) &&
               Access::scrubAbortPending(controller) &&
               !Access::scrubTimeoutActive(controller),
           "timeout requests abort while retaining capacity-one ownership");
    Access::scrubCommandReply(controller, final, MPV_ERROR_COMMAND);
    expect(!Access::hasScrub(controller),
           "the exact abort reply exits after the one final replacement");

    controller.beginScrub();
    controller.previewSeekTo(8.0);
    expect(Access::hasScrub(controller),
           "a new scrub can begin after timeout cleanup");
    controller.stop();
    expect(!Access::hasScrub(controller) && controller.paused(),
           "Stop burns scrub identity without a late transport restore");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    expect(Access::initializeEngine(controller),
           "scrub lifecycle tests have a live libmpv client");
    auto ready = Access::makeRendererReady(controller);
    const QUrl source(QStringLiteral("wam-test://scrub/lifecycle"));
    Access::seedCommittedMedia(controller, source, 103, ready, 1003, 1, 2,
                               0, true);
    Access::setCachedTransportState(controller, 6.0, true, false, false);
    int paused = 1;
    mpv_set_property(Access::core(controller)->handle(), "pause",
                     MPV_FORMAT_FLAG, &paused);
    controller.beginScrub();
    controller.previewSeekTo(12.0);
    const std::uint64_t first = Access::scrubCommand(controller);
    Access::scrubSeekStarted(controller);
    Access::scrubCommandReply(controller, first);
    Access::scrubRestart(controller, 12.0);
    controller.endScrub(13.0);
    const std::uint64_t final = Access::scrubCommand(controller);
    expect(Access::scrubCommandExact(controller) &&
               std::string_view(Access::scrubCommandMode(controller)) ==
                   "absolute+exact",
           "release after a drained preview still dispatches an exact seek");
    Access::scrubSeekStarted(controller);
    Access::scrubCommandReply(controller, final);
    Access::scrubRestart(controller, 13.0);
    expect(!Access::hasScrub(controller) && controller.paused(),
           "successful final seek restores an initially paused player");

    controller.beginScrub();
    controller.previewSeekTo(14.0);
    const std::uint64_t retired = Access::scrubCommand(controller);
    const auto retired_render = Access::invalidateRenderer(controller);
    Access::renderInvalidated(controller, retired_render);
    expect(!Access::hasScrub(controller) &&
               !Access::scrubTimeoutActive(controller),
           "renderer invalidation burns scrub ownership and its watchdog");
    Access::scrubCommandReply(controller, retired);
    expect(!Access::hasScrub(controller),
           "a stale reply cannot resurrect invalidated scrub ownership");

    ready = Access::makeRendererReady(controller);
    Access::finishRecoveryForTest(controller, ready);
    Access::seedCommittedMedia(controller, source, 103, ready, 1003, 1, 2,
                               0, true);
    controller.beginScrub();
    controller.previewSeekTo(14.5);
    const std::uint64_t timed_out = Access::scrubCommand(controller);
    controller.endScrub(14.75);
    Access::scrubTimeout(controller, timed_out);
    expect(Access::scrubAbortPending(controller) &&
               Access::scrubCommand(controller) == timed_out,
           "timeout cannot publish a replacement before abort completion");
    Access::scrubSeekStarted(controller);
    Access::scrubRestart(controller, 14.5);
    expect(Access::scrubCommand(controller) == timed_out,
           "late seek events cannot retire a timed-out command");
    Access::scrubCommandReply(controller, timed_out);
    expect(!Access::hasScrub(controller),
           "timed-out success reply exits without an overlapping replacement");
    Access::scrubSeekStarted(controller);
    Access::scrubPlaybackRestart(controller);
    expect(!Access::hasScrub(controller),
           "late events from a timed-out seek remain inert after cleanup");

    controller.beginScrub();
    controller.previewSeekTo(14.9);
    const std::uint64_t reply_first = Access::scrubCommand(controller);
    controller.endScrub(15.1);
    Access::scrubCommandReply(controller, reply_first);
    expect(Access::scrubTimeoutActive(controller) &&
               Access::scrubTimeoutCommand(controller) == reply_first,
           "reply-before-restart keeps its original timeout identity armed");
    Access::scrubTimeout(controller, reply_first);
    expect(!Access::hasScrub(controller) &&
               !Access::scrubTimeoutActive(controller),
           "reply-first timeout drops pending final instead of overlapping "
           "an unproven decoder seek");

    controller.beginScrub();
    controller.previewSeekTo(15.0);
    Access::endFile(controller, MPV_END_FILE_REASON_EOF, 1003);
    expect(!Access::hasScrub(controller),
           "terminal EOF burns scrub ownership without restoring playback");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    Access::setCachedTransportState(controller, 10.0, false, false, false);
    Access::setDuration(controller, 100.0);

    expect(Access::beginNativeScrub(controller) &&
               Access::hasNativeScrub(controller) &&
               Access::nativeScrubGesture(controller) != 0 &&
               !Access::nativeIntendsPause(controller),
           "native scrub captures one nonzero gesture and playing intent");
    const std::uint64_t gesture = Access::nativeScrubGesture(controller);
    expect(Access::beginNativeScrub(controller) &&
               Access::nativeScrubGesture(controller) == gesture,
           "duplicate begin is idempotent within one native pointer gesture");

    expect(Access::previewNativeScrub(controller, -5.0) &&
               nearlyEqual(Access::nativeScrubTarget(controller), 0.0) &&
               nearlyEqual(controller.position(), 0.0) &&
               !Access::hasNativeSeek(controller),
           "native preview clamps and moves the visible playhead without an "
           "exact request");
    expect(Access::previewNativeScrub(controller, 30.0) &&
               Access::previewNativeScrub(controller, 40.0) &&
               nearlyEqual(Access::nativeScrubTarget(controller), 40.0) &&
               nearlyEqual(controller.position(), 40.0),
           "native preview traffic retains only the latest visual target");
    Access::setNativePauseIntent(controller, true);
    expect(Access::nativeIntendsPause(controller),
           "play/pause changes replace only native post-gesture intent");

    expect(Access::endNativeScrub(controller, 55.0) &&
               !Access::hasNativeScrub(controller) &&
               Access::hasNativeSeek(controller) &&
               Access::nativeSeekGesture(controller) == gesture &&
               Access::nativeSeekRequest(controller) != 0 &&
               nearlyEqual(Access::nativeSeekTarget(controller), 55.0) &&
               nearlyEqual(controller.position(), 55.0) &&
               Access::nativeIntendsPause(controller),
           "native release creates one exact identity at the final target and "
           "retains pause intent");
    const std::uint64_t first_request = Access::nativeSeekRequest(controller);
    // NativeMediaSession::preflightCommitTarget requires seconds < duration,
    // so a target at or past the duration clamps to one 1/64 s grid step
    // before it, which is the whole of what that strict inequality needs.
    expect(Access::stageNativeSeek(controller, 500.0) &&
               Access::nativeSeekGesture(controller) != gesture &&
               Access::nativeSeekRequest(controller) > first_request &&
               nearlyEqual(Access::nativeSeekTarget(controller), 99.984375) &&
               nearlyEqual(controller.position(), 99.984375),
           "ordinary native seeks use fresh identities and clamp strictly "
           "inside the duration");
    expect(!Access::previewNativeScrub(
               controller, std::numeric_limits<double>::quiet_NaN()) &&
               controller.lastError().isEmpty(),
           "invalid or unowned native preview stays silent instead of opening "
           "an error dialog");
    Access::invalidateNativeSeek(controller);
    expect(!Access::hasNativeScrub(controller) &&
               !Access::hasNativeSeek(controller),
           "native Stop/open invalidation burns both gesture and exact intent");
  }

  {
    // Pointer scrubbing produces arbitrary interpolated doubles. Both native
    // preflights admit only media::exactNonnegativeMediaTime, so every native
    // preview and commit target has to leave the controller already exact --
    // otherwise a real drag is refused with "Native seeking cannot represent
    // this exact target" and nothing moves.
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    Access::setCachedTransportState(controller, 10.0, false, false, false);
    Access::setDuration(controller, 100.0);
    expect(Access::beginNativeScrub(controller),
           "exactness fixture owns one native gesture");

    // media::exactNonnegativeMediaTime admits k / 2^n with n <= 30. Landing on
    // the 1/64 s grid is the sufficient condition the controller guarantees,
    // and it is checkable here without linking the media translation unit.
    const auto onGrid = [](double seconds) {
      const double ticks = seconds * 64.0;
      return std::isfinite(ticks) && ticks == std::floor(ticks);
    };

    const double pointer_targets[] = {37.412839, 0.0001,  12.5,
                                      63.4821,   98.9375, 1.0 / 3.0};
    for (const double raw : pointer_targets) {
      expect(Access::previewNativeScrub(controller, raw),
             "an arbitrary pointer target is admitted as a preview");
      const double preview = Access::nativeScrubTarget(controller);
      expect(onGrid(preview),
             "every native preview target is exactly representable");
      expect(preview <= raw + 1.0 / 64.0 && preview >= raw - 1.0 / 64.0 &&
                 preview < 100.0,
             "the preview target stays within one 1/64 s grid step of the "
             "pointer and strictly inside the duration");
    }

    expect(Access::previewNativeScrub(controller, 99.9999999) &&
               onGrid(Access::nativeScrubTarget(controller)) &&
               nearlyEqual(Access::nativeScrubTarget(controller), 99.984375),
           "a preview at the right end of the track stops one grid step short "
           "of the duration");

    Access::NativeSeekProbe exact_commit;
    expect(Access::finishNativeScrub(controller, 63.4821, exact_commit) &&
               onGrid(exact_commit.target) &&
               nearlyEqual(exact_commit.target, 63.46875),
           "a released drag commits the exact grid point under the pointer");

    // The right end of the track is the duration itself; committing it exactly
    // is always refused downstream, so it must land one grid step short.
    Access::NativeSeekProbe end_commit;
    expect(Access::beginNativeScrub(controller), "second gesture begins");
    expect(Access::finishNativeScrub(controller, 100.0, end_commit) &&
               onGrid(end_commit.target) && end_commit.target < 100.0 &&
               nearlyEqual(end_commit.target, 99.984375),
           "a drag to the end of the timeline commits on the last grid point "
           "inside the duration instead of being refused");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    Access::setCachedTransportState(controller, 10.0, false, false, false);
    Access::setDuration(controller, 100.0);
    expect(Access::beginNativeScrub(controller),
           "preview identity fixture owns one native gesture");
    const std::uint64_t gesture = Access::nativeScrubGesture(controller);

    Access::NativePreviewProbe previews;
    Access::NativePreviewDemandProbe demands;
    Access::installPublicNativePreviewSeam(controller, previews, demands);
    controller.previewSeekTo(20.0);
    const std::uint64_t request_a = Access::nativePreviewRequest(controller);
    expect(request_a != 0 && previews.submissions == 1,
           "public A demand is admitted immediately");
    controller.previewSeekTo(30.0);
    const std::uint64_t request_b = Access::nativePreviewRequest(controller);
    controller.previewSeekTo(40.0);
    const std::uint64_t request_c = Access::nativePreviewRequest(controller);
    expect(previews.submissions == 1 && previews.requests.size() == 1 &&
               previews.requests[0] == request_a && request_a < request_b &&
               request_b < request_c &&
               demands.requests ==
                   std::vector<std::uint64_t>{request_a, request_b, request_c} &&
               demands.targets == std::vector<double>{20.0, 30.0, 40.0} &&
               demands.observedAt ==
                   std::vector<std::uint64_t>{1, 3, 4} &&
               previews.submittedAt == std::vector<std::uint64_t>{2} &&
               Access::nativeDispatchedPreviewRequest(controller) ==
                   request_a &&
               nearlyEqual(controller.position(), 40.0),
           "public A/B/C records each exact demand before pacing, publishes "
           "optimistic C, and submits only A while native work is in flight");
    Access::publishNativeMainPosition(controller, 10.25);
    Access::publishNativeMainPosition(controller, 10.5);
    expect(nearlyEqual(controller.position(), 40.0),
           "paused audio clock and main-video draw drains advance privately "
           "without repainting over optimistic C");
    expect(!Access::presentNativePreview(controller, gesture, request_b,
                                         29.9, &previews) &&
               nearlyEqual(controller.position(), 40.0),
           "a coalesced request that was never dispatched cannot publish");
    expect(Access::presentNativePreview(controller, gesture, request_a, 19.9,
                                        &previews) &&
               previews.submissions == 2 && previews.requests.size() == 2 &&
               previews.requests[1] == request_c &&
               previews.submittedAt ==
                   std::vector<std::uint64_t>{2, 5} &&
               Access::nativeDispatchedPreviewRequest(controller) ==
                   request_c &&
               nearlyEqual(controller.position(), 40.0),
           "A's real draw makes progress without regressing the C handle and "
           "dispatches only previously timestamped demand C; B stays demand-only");
    expect(Access::presentNativePreview(controller, gesture, request_c,
                                        39.875, &previews) &&
               nearlyEqual(controller.position(), 39.875),
           "the exact latest C presentation publishes its actual PTS");
    Access::clearPublicNativePreviewSeam(controller);

    Access::NativeSeekProbe commit;
    expect(Access::finishNativeScrub(controller, 42.0, commit) &&
               commit.submissions == 1 && commit.gesture == gesture &&
               commit.request > request_c &&
               nearlyEqual(commit.target, 42.0) &&
               !commit.intended_paused &&
               !Access::presentNativePreview(controller, gesture,
                                             request_c, 39.9, &previews) &&
               nearlyEqual(controller.position(), 42.0),
           "release burns preview completion, submits one fresh final commit, "
           "and keeps the captured playing intent");
    Access::invalidateNativeSeek(controller);

    Access::setCachedTransportState(controller, 42.0, true, false, false);
    expect(Access::beginNativeScrub(controller),
           "paused preview fixture owns a new gesture");
    const std::uint64_t paused_gesture =
        Access::nativeScrubGesture(controller);
    Access::NativePreviewProbe rejected;
    Access::rejectNativePreview(rejected);
    expect(Access::submitNativePreview(controller, 50.0, rejected) &&
               rejected.submissions == 1 &&
               Access::nativeDispatchedPreviewRequest(controller) == 0 &&
               controller.lastError().isEmpty() &&
               nearlyEqual(controller.position(), 50.0),
           "preview refusal is quiet, releases demand, and retains the "
           "optimistic pointer target");
    Access::acceptNativePreview(rejected);
    expect(Access::submitNativePreview(controller, 60.0, rejected) &&
               rejected.submissions == 2 &&
               Access::nativeDispatchedPreviewRequest(controller) ==
                   rejected.requests[1] &&
               nearlyEqual(controller.position(), 60.0),
           "the next pointer target can issue after synchronous refusal");
    Access::invalidateNativeSeek(controller);
    expect(!Access::presentNativePreview(controller, paused_gesture,
                                         rejected.requests[1], 59.9,
                                         &rejected) &&
               nearlyEqual(controller.position(), 60.0),
           "Stop/open cancellation makes an otherwise exact presentation stale");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    Access::setCachedTransportState(controller, 0.0, false, false, false);
    Access::setDuration(controller, 1000.0);
    expect(Access::beginNativeScrub(controller),
           "replacement stress owns one native gesture");
    const std::uint64_t gesture = Access::nativeScrubGesture(controller);
    Access::NativePreviewProbe previews;
    expect(Access::submitNativePreview(controller, 1.0, previews),
           "replacement stress dispatches its first request");
    const std::uint64_t first = Access::nativePreviewRequest(controller);
    for (unsigned index = 2; index <= 512; ++index) {
      expect(Access::submitNativePreview(controller, index, previews),
             "replacement stress retains each finite desired target");
    }
    const std::uint64_t latest = Access::nativePreviewRequest(controller);
    expect(previews.submissions == 1 && latest > first &&
               nearlyEqual(controller.position(), 512.0),
           "512 movements retain bounded backend demand and an immediate "
           "latest handle");
    expect(Access::presentNativePreview(controller, gesture, first, 0.875,
                                        &previews) &&
               previews.submissions == 2 && previews.requests.back() == latest &&
               nearlyEqual(controller.position(), 512.0),
           "first completion dispatches only the 512th target");
    expect(Access::presentNativePreview(controller, gesture, latest, 511.875,
                                        &previews) &&
               previews.submissions == 2 &&
               nearlyEqual(controller.position(), 511.875),
           "latest completion publishes without an intermediate command storm");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    Access::setCachedTransportState(controller, 10.0, false, false, false);
    Access::setDuration(controller, 100.0);
    expect(Access::beginNativeScrub(controller),
           "release cancellation fixture owns a gesture");
    const std::uint64_t gesture = Access::nativeScrubGesture(controller);
    Access::NativePreviewProbe previews;
    expect(Access::submitNativePreview(controller, 20.0, previews),
           "release fixture dispatches A");
    const std::uint64_t request_a = Access::nativePreviewRequest(controller);
    expect(Access::submitNativePreview(controller, 30.0, previews),
           "release fixture coalesces B");
    Access::NativeSeekProbe commit;
    expect(Access::finishNativeScrub(controller, 32.0, commit) &&
               !Access::presentNativePreview(controller, gesture, request_a,
                                             19.9, &previews) &&
               !Access::failNativePreview(controller, gesture, request_a,
                                          &previews) &&
               previews.submissions == 1 &&
               nearlyEqual(controller.position(), 32.0),
           "release burns both preview terminals and A cannot dispatch B");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    Access::setCachedTransportState(controller, 10.0, false, false, false);
    Access::setDuration(controller, 100.0);
    expect(Access::beginNativeScrub(controller),
           "reentrant preview fixture owns a gesture");
    const std::uint64_t gesture = Access::nativeScrubGesture(controller);
    Access::NativePreviewProbe previews;
    previews.reenterController = &controller;
    previews.reenterTarget = 30.0;
    expect(Access::submitNativePreview(controller, 20.0, previews) &&
               previews.submissions == 1 && previews.reentered &&
               nearlyEqual(controller.position(), 30.0),
           "synchronous submitter reentry coalesces instead of recursively "
           "issuing media work");
    const std::uint64_t request_a = previews.requests.front();
    const std::uint64_t request_b = Access::nativePreviewRequest(controller);
    expect(request_b > request_a &&
               Access::presentNativePreview(controller, gesture, request_a,
                                            19.9, &previews) &&
               previews.submissions == 2 && previews.requests.back() == request_b &&
               nearlyEqual(controller.position(), 30.0),
           "reentrant latest desire dispatches once after A completes");
    expect(Access::presentNativePreview(controller, gesture, request_b, 29.9,
                                        &previews) &&
               nearlyEqual(controller.position(), 29.9),
           "reentrant follow-up publishes only its own exact presentation");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    Access::setCachedTransportState(controller, 10.0, false, false, false);
    Access::setDuration(controller, 100.0);
    expect(Access::beginNativeScrub(controller),
           "synchronous failure fixture owns a gesture");

    Access::NativePreviewProbe immediate;
    immediate.failController = &controller;
    immediate.failDuringSubmit = true;
    expect(Access::submitNativePreview(controller, 20.0, immediate) &&
               immediate.submissions == 1 &&
               immediate.failedDuringSubmitAccepted &&
               Access::nativeDispatchedPreviewRequest(controller) == 0 &&
               nearlyEqual(controller.position(), 20.0),
           "failure during submit retires A without the outer Accepted result "
           "restoring its slot");
    Access::invalidateNativeSeek(controller);

    expect(Access::beginNativeScrub(controller),
           "reentrant failure fixture owns a fresh gesture");
    const std::uint64_t gesture = Access::nativeScrubGesture(controller);
    Access::NativePreviewProbe reentrant;
    reentrant.reenterController = &controller;
    reentrant.reenterTarget = 40.0;
    reentrant.failController = &controller;
    reentrant.failDuringSubmit = true;
    expect(Access::submitNativePreview(controller, 30.0, reentrant) &&
               reentrant.reentered && reentrant.failedDuringSubmitAccepted &&
               reentrant.submissions == 2 && reentrant.requests.size() == 2 &&
               reentrant.requests[1] > reentrant.requests[0] &&
               Access::nativeDispatchedPreviewRequest(controller) ==
                   reentrant.requests[1] &&
               nearlyEqual(controller.position(), 40.0),
           "submitter reentry stages B before A failure and dispatches B once");
    expect(Access::failNativePreview(controller, gesture,
                                    reentrant.requests[1], &reentrant) &&
               Access::nativeDispatchedPreviewRequest(controller) == 0,
           "reentrant follow-up failure retires the exact B slot");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    Access::setCachedTransportState(controller, 10.0, false, false, false);
    Access::setDuration(controller, 100.0);
    expect(Access::beginNativeScrub(controller),
           "position-signal Stop fixture owns a gesture");

    Access::NativePreviewProbe retired;
    bool stopped = false;
    QMetaObject::Connection stop_connection;
    stop_connection = QObject::connect(
        &controller, &wam::qt::PlayerController::positionChanged, &controller,
        [&] {
          QObject::disconnect(stop_connection);
          stopped = true;
          Access::invalidateNativeSeek(controller);
        });
    expect(Access::submitNativePreview(controller, 20.0, retired) && stopped &&
               retired.submissions == 0 &&
               !Access::hasNativeScrub(controller),
           "a synchronous positionChanged Stop prevents the retired preview "
           "from reaching the backend");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    Access::setCachedTransportState(controller, 10.0, false, false, false);
    Access::setDuration(controller, 100.0);
    expect(Access::beginNativeScrub(controller),
           "position-signal Commit fixture owns a gesture");

    Access::NativePreviewProbe retired;
    Access::NativeSeekProbe commit;
    bool committed = false;
    QMetaObject::Connection commit_connection;
    commit_connection = QObject::connect(
        &controller, &wam::qt::PlayerController::positionChanged, &controller,
        [&] {
          QObject::disconnect(commit_connection);
          committed = Access::finishNativeScrub(controller, 25.0, commit);
        });
    expect(Access::submitNativePreview(controller, 20.0, retired) &&
               committed && retired.submissions == 0 &&
               commit.submissions == 1 && Access::hasNativeSeek(controller) &&
               !Access::hasNativeScrub(controller) &&
               nearlyEqual(controller.position(), 25.0),
           "a synchronous positionChanged Commit burns the preview identity "
           "before native preview submission");
    Access::invalidateNativeSeek(controller);
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    Access::setCachedTransportState(controller, 10.0, false, false, false);
    Access::setDuration(controller, 100.0);
    expect(Access::beginNativeScrub(controller),
           "position-signal replacement fixture owns gesture A");
    const std::uint64_t gesture_a = Access::nativeScrubGesture(controller);

    Access::NativePreviewProbe retired;
    Access::NativePreviewProbe replacement;
    Access::NativeSeekProbe commit;
    bool replaced = false;
    QMetaObject::Connection replacement_connection;
    replacement_connection = QObject::connect(
        &controller, &wam::qt::PlayerController::positionChanged, &controller,
        [&] {
          QObject::disconnect(replacement_connection);
          const bool committed =
              Access::finishNativeScrub(controller, 25.0, commit);
          const bool began = Access::beginNativeScrub(controller);
          const bool previewed =
              Access::submitNativePreview(controller, 40.0, replacement);
          replaced = committed && began && previewed;
        });
    expect(Access::submitNativePreview(controller, 20.0, retired) && replaced &&
               retired.submissions == 0 && commit.submissions == 1 &&
               replacement.submissions == 1 &&
               Access::nativeScrubGesture(controller) != gesture_a &&
               Access::nativeDispatchedPreviewRequest(controller) ==
                   replacement.requests.front() &&
               nearlyEqual(controller.position(), 40.0),
           "Commit followed by a new gesture submits only the replacement "
           "preview after positionChanged reentry");
    Access::invalidateNativeSeek(controller);
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    Access::setCachedTransportState(controller, 10.0, false, false, false);
    Access::setDuration(controller, 100.0);
    expect(Access::beginNativeScrub(controller),
           "preview outcome fixture owns a gesture");
    const std::uint64_t gesture = Access::nativeScrubGesture(controller);

    Access::NativePreviewProbe outcomes;
    Access::replaceNativePreview(outcomes);
    expect(Access::submitNativePreview(controller, 20.0, outcomes) &&
               outcomes.submissions == 1 &&
               Access::nativeDispatchedPreviewRequest(controller) ==
                   outcomes.requests.back() &&
               Access::presentNativePreview(
                   controller, gesture, outcomes.requests.back(), 19.75,
                   &outcomes),
           "a synchronous Replaced disposition retains ownership until its "
           "exact presentation");

    Access::staleNativePreview(outcomes);
    expect(Access::submitNativePreview(controller, 30.0, outcomes) &&
               outcomes.submissions == 2 &&
               Access::nativeDispatchedPreviewRequest(controller) == 0,
           "a synchronous Stale disposition releases the work slot");

    Access::acceptNativePreview(outcomes);
    expect(Access::submitNativePreview(controller, 40.0, outcomes),
           "a later request can reuse the slot after Stale");
    const std::uint64_t finite_request = outcomes.requests.back();
    expect(!Access::presentNativePreview(
               controller, gesture, finite_request,
               std::numeric_limits<double>::quiet_NaN(), &outcomes) &&
               !Access::presentNativePreview(
                   controller, gesture, finite_request,
                   std::numeric_limits<double>::infinity(), &outcomes) &&
               Access::nativeDispatchedPreviewRequest(controller) ==
                   finite_request &&
               Access::presentNativePreview(controller, gesture,
                                            finite_request, 39.75, &outcomes),
           "non-finite presentation facts are ignored without consuming the "
           "valid in-flight identity");

    Access::NativePreviewProbe synchronous;
    synchronous.presentController = &controller;
    synchronous.presentDuringSubmit = true;
    synchronous.presentedActual = 49.75;
    expect(Access::submitNativePreview(controller, 50.0, synchronous) &&
               synchronous.submissions == 1 &&
               synchronous.presentedDuringSubmitAccepted &&
               Access::nativeDispatchedPreviewRequest(controller) == 0 &&
               nearlyEqual(controller.position(), 49.75),
           "Presented during submission is consumed once without restoring "
           "the retired work slot");
    Access::invalidateNativeSeek(controller);
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController exhausted_gesture;
    Access::exhaustNativeGestureIds(exhausted_gesture);
    expect(!Access::beginNativeScrub(exhausted_gesture) &&
               !Access::hasNativeScrub(exhausted_gesture),
           "native gesture identity exhaustion never wraps to a live value");

    wam::qt::PlayerController exhausted_request;
    expect(Access::beginNativeScrub(exhausted_request),
           "request exhaustion fixture first owns a gesture");
    Access::exhaustNativeRequestIds(exhausted_request);
    expect(!Access::endNativeScrub(exhausted_request, 1.0) &&
               !Access::hasNativeScrub(exhausted_request) &&
               !Access::hasNativeSeek(exhausted_request),
           "native request identity exhaustion releases gesture without "
           "forging a commit");
  }

  {
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    Access::setCachedTransportState(controller, 12.0, false, false, false);
    Access::setDuration(controller, 100.0);

    Access::NativeSeekProbe release;
    expect(Access::beginNativeScrub(controller),
           "native dispatch fixture owns one pointer gesture");
    const std::uint64_t release_gesture =
        Access::nativeScrubGesture(controller);
    expect(Access::previewNativeScrub(controller, 25.0) &&
               Access::finishNativeScrub(controller, 30.0, release) &&
               release.submissions == 1 &&
               release.gesture == release_gesture && release.request != 0 &&
               nearlyEqual(release.target, 30.0) &&
               !release.intended_paused && Access::hasNativeSeek(controller),
           "native release submits one exact command with the gesture, "
           "request, target, and captured play intent");
    expect(!Access::completeNativeSeek(controller, release.gesture,
                                       release.request + 1,
                                       release.target) &&
               Access::hasNativeSeek(controller),
           "a stale CommitReady identity cannot clear an accepted seek");
    expect(Access::completeNativeSeek(controller, release.gesture,
                                      release.request, release.target) &&
               !Access::hasNativeSeek(controller),
           "only exact CommitReady identity clears controller ownership");

    Access::NativeSeekProbe rejected;
    Access::rejectNativeSubmission(rejected);
    expect(Access::submitNativeSeek(controller, 45.0, rejected) &&
               rejected.submissions == 1 &&
               !Access::hasNativeSeek(controller) &&
               nearlyEqual(controller.position(), 30.0),
           "a synchronous native refusal is consumed without staging a "
           "false seek or leaving the optimistic playhead behind");

    Access::NativeSeekProbe compatibility;
    Access::useCompatibilitySubmission(compatibility);
    expect(Access::routesNativeSeekToCompatibility(controller, 50.0,
                                                    compatibility) &&
               compatibility.submissions == 1 &&
               !Access::hasNativeSeek(controller) &&
               nearlyEqual(controller.position(), 30.0),
           "a compatibility disposition falls through without claiming "
           "native ownership or publishing an unsubmitted target");

    Access::NativeSeekProbe immediate_ready;
    Access::completeNativeSubmissionSynchronously(immediate_ready,
                                                  controller);
    expect(Access::submitNativeSeek(controller, 60.0, immediate_ready) &&
               immediate_ready.submissions == 1 &&
               !Access::hasNativeSeek(controller) &&
               nearlyEqual(controller.position(), 60.0),
           "CommitReady during submission is retained without a staging "
           "race or permanently owned seek");

    Access::NativeSeekProbe immediate_failure;
    Access::failNativeSubmissionSynchronously(immediate_failure, controller);
    expect(Access::submitNativeSeek(controller, 70.0, immediate_failure) &&
               immediate_failure.submissions == 1 &&
               !Access::hasNativeSeek(controller) &&
               nearlyEqual(controller.position(), 60.0),
           "failure during submission cannot be overwritten by late local "
           "intent staging");

    Access::NativeSeekProbe later_failure;
    expect(Access::submitNativeSeek(controller, 80.0, later_failure) &&
               Access::hasNativeSeek(controller),
           "an accepted native command remains owned until a terminal fact");
    Access::failNativeSeek(controller, later_failure.gesture,
                           later_failure.request + 1);
    expect(Access::hasNativeSeek(controller),
           "a stale failure identity cannot clear an accepted native seek");
    Access::failNativeSeek(controller, later_failure.gesture,
                           later_failure.request);
    expect(!Access::hasNativeSeek(controller),
           "the exact failure identity clears controller ownership");

    Access::NativeSeekProbe nested;
    Access::NativeSeekProbe outer;
    Access::rejectNativeSubmission(outer);
    Access::nestNativeSubmissionSynchronously(outer, controller, 95.0,
                                              nested);
    expect(Access::submitNativeSeek(controller, 90.0, outer) &&
               outer.submissions == 1 && nested.submissions == 1 &&
               Access::hasNativeSeek(controller) &&
               Access::nativeSeekGesture(controller) == nested.gesture &&
               Access::nativeSeekRequest(controller) == nested.request &&
               nearlyEqual(Access::nativeSeekTarget(controller), 95.0) &&
               nearlyEqual(controller.position(), 95.0),
           "a reentrant accepted seek supersedes the outer refusal without "
           "rollback or compatibility fallthrough");
    Access::failNativeSeek(controller, nested.gesture, nested.request);
  }

  {
    // A frame step pressed before the frame on screen was proved stays armed
    // only while its own settling commit converges. A refused or failed
    // settle used to leave it armed, and the next drawn frame (the first one
    // after Play) fired it, pausing playback by itself.
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    Access::NativeSeekProbe probe;
    Access::rejectNativeSubmission(probe);
    Access::stepNativeFrame(controller, true, probe);
    expect(probe.submissions == 1, "an unproved frame step settles first");
    expect(!Access::frameStepArmed(controller),
           "a refused settle leaves no frame step armed");

    Access::acceptNativeSubmission(probe);
    Access::stepNativeFrame(controller, true, probe);
    expect(Access::frameStepArmed(controller),
           "an accepted settle arms the step for its own landing");
    Access::publishFrameGeometry(controller, 5.0, 0.04);
    expect(Access::frameStepArmed(controller),
           "a main-draw proof does not spend the step");
    Access::failNativeSeek(controller, probe.gesture, probe.request);
    expect(!Access::frameStepArmed(controller) && !Access::hasNativeSeek(controller),
           "a failed settle disarms its step");
  }
  {
    // ------------------------------------------------------------------
    // Frame stepping: the exactness property, against real sample timing.
    //
    // The claim the feature rests on is precisely this: given the frame
    // covering the playhead, the target computed for a step lands inside the
    // NEIGHBOURING frame's half-open presentation interval -- the same
    // interval rule native accurate seek uses (exactFrameCovers in
    // native_exact_playback.hpp). Proving that over real PTS tables proves
    // the step, without needing a live transport.
    //
    // The rounding direction is the load-bearing part. Forward must round UP
    // (rounding a frame boundary DOWN lands back inside the frame you are
    // already on, and the step silently does nothing); backward must round
    // DOWN (so it falls strictly short of this frame's start).
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;

    const auto covers = [](double target, double start, double next) {
      return target >= start && target < next;
    };

    // Walks a PTS table and asserts the property at every interior frame.
    const auto walk = [&](const std::vector<double> &pts, const char *label) {
      Access::setDuration(controller, pts.back() + 1.0);
      bool forward_ok = true;
      bool backward_ok = true;
      for (std::size_t i = 1; i + 2 < pts.size(); ++i) {
        // Forward from frame i: raw target is frame i's start plus frame i's
        // OWN duration, which is exactly frame i+1's PTS.
        const double forward =
            Access::frameStepTarget(controller, pts[i + 1], true);
        if (!covers(forward, pts[i + 1], pts[i + 2]))
          forward_ok = false;
        // Backward from frame i: raw target is frame i's start; the result
        // must land inside frame i-1.
        const double backward =
            Access::frameStepTarget(controller, pts[i], false);
        if (!covers(backward, pts[i - 1], pts[i]))
          backward_ok = false;
      }
      expect(forward_ok, label);
      expect(backward_ok, label);
    };

    // Constant frame rates, including both NTSC 1001-denominator rates, whose
    // frame boundaries are irrational on any binary grid and are exactly the
    // case a coarse 1/64 grid could not represent.
    for (const auto &rate : std::vector<std::pair<double, const char *>>{
             {30.0, "frame step is exact at 30 fps"},
             {30000.0 / 1001.0, "frame step is exact at 29.97 fps"},
             {24000.0 / 1001.0, "frame step is exact at 23.976 fps"},
             {60000.0 / 1001.0, "frame step is exact at 59.94 fps"},
             {120.0, "frame step is exact at 120 fps"}}) {
      std::vector<double> pts;
      pts.reserve(200);
      for (int frame = 0; frame < 200; ++frame)
        pts.push_back(static_cast<double>(frame) / rate.first);
      walk(pts, rate.second);
    }

    {
      // Variable frame rate: durations deliberately jump between 1/24, 1/30
      // and 1/60 of a second, so any implementation that multiplied by a
      // nominal interval instead of using each frame's own duration would
      // drift off the sample grid within a few steps.
      std::vector<double> pts;
      double t = 0.0;
      const double steps[] = {1.0 / 24.0, 1.0 / 60.0, 1.0 / 30.0, 1.0 / 24.0,
                              1.0 / 60.0, 1.0 / 60.0, 1.0 / 30.0};
      for (int frame = 0; frame < 200; ++frame) {
        pts.push_back(t);
        t += steps[static_cast<std::size_t>(frame) % 7];
      }
      walk(pts, "frame step is exact on a variable-frame-rate sample table");
    }

    // The grid is dyadic, which is what the native commit preflight
    // (media::exactNonnegativeMediaTime) actually requires -- k/2^n with
    // n <= 30. Every target must therefore be an exact multiple of 2^-12.
    Access::setDuration(controller, 600.0);
    bool dyadic = true;
    for (int frame = 1; frame < 500; ++frame) {
      const double source = static_cast<double>(frame) * 1001.0 / 30000.0;
      for (const bool up : {true, false}) {
        const double target = Access::frameStepTarget(controller, source, up);
        if (target * 4096.0 != std::floor(target * 4096.0))
          dyadic = false;
      }
    }
    expect(dyadic,
           "every frame-step target is an exact multiple of 2^-12 seconds");

    // Rounding direction, stated as its own fact rather than inferred.
    Access::setDuration(controller, 600.0);
    const double boundary = 1.0 / 30.0;  // 0.0333..., not on any binary grid
    expect(Access::frameStepTarget(controller, boundary, true) >= boundary,
           "a forward frame-step target never rounds back before the frame it "
           "is trying to reach");
    expect(Access::frameStepTarget(controller, boundary, false) < boundary,
           "a backward frame-step target always falls strictly short of the "
           "current frame's start");

    // Near the duration the target must stay strictly inside, exactly as the
    // scrubber's own grid rule does -- the preflight refuses a target at or
    // past the duration.
    Access::setDuration(controller, 10.0);
    expect(Access::frameStepTarget(controller, 10.0, true) < 10.0,
           "a frame-step target past the end is clamped strictly inside the "
           "duration");
  }

  {
    // test-media/edit-list/audio-empty-edit-trim.mp4: the video edit ends at
    // exactly 10 s, the audio edit at 3758/375 s (10.021333...). The native
    // route publishes the video's end as its seek ceiling; the snap must hold
    // every native target strictly below it, or a drag to the end of the
    // timeline commits a target with no frame to draw.
    using Access = wam::qt::PlayerControllerTestAccess;
    wam::qt::PlayerController controller;
    Access::setDuration(controller, 3758.0 / 375.0);
    expect(Access::exactNativeSeekTarget(controller, 10.75) == 10.015625,
           "without a ceiling the duration alone admits the video-less tail");
    Access::setNativeSeekCeiling(controller, 10.0);
    expect(Access::exactNativeSeekTarget(controller, 10.75) == 9.984375 &&
               Access::exactNativeSeekTarget(controller, 10.015625) ==
                   9.984375 &&
               Access::exactNativeSeekTarget(controller, 10.0) == 9.984375,
           "a native target at or past the video's end snaps to the last grid "
           "point below the ceiling");
    expect(Access::exactNativeSeekTarget(controller, 9.984375) == 9.984375 &&
               Access::exactNativeSeekTarget(controller, 5.5) == 5.5,
           "targets below the ceiling are untouched by it");
    expect(Access::frameStepTarget(controller, 10.75, true) < 10.0 &&
               Access::frameStepTarget(controller, 10.0, false) < 10.0,
           "frame steps hold the same ceiling on their finer grid");
    expect(nearlyEqual(controller.duration(), 3758.0 / 375.0),
           "the ceiling never shortens the published duration");
    Access::setNativeSeekCeiling(controller, 0.0);
    expect(Access::exactNativeSeekTarget(controller, 10.75) == 10.015625,
           "clearing the ceiling restores the duration bound (fallback route)");
  }
  {
    // A seek to the end of an ordinary MP4 stops at the end of the picture,
    // with a few dozen milliseconds of sound left. Play starts over there; it
    // used to sound the rest and stop.
    using Access = wam::qt::PlayerControllerTestAccess;
    const auto startsOver = [](double duration, double ceiling, double position, bool paused) {
      wam::qt::PlayerController controller;
      Access::setDuration(controller, duration);
      Access::setNativeSeekCeiling(controller, ceiling);
      Access::setCachedTransportState(controller, position, paused, false, false);
      return Access::playStartsOver(controller);
    };
    expect(startsOver(6.057, 6.0, 5.984, true), "a seek to the end is at the end");
    expect(startsOver(6.0, 5.92, 5.906, true), "also where the sound is what ends first");
    expect(!startsOver(7.0, 6.0, 5.984, true), "a second of sound after the picture is worth playing");
    expect(!startsOver(6.057, 6.0, 5.9, true), "before the last pictures Play goes on");
    expect(!startsOver(6.057, 6.0, 5.984, false), "a Play while the rest is playing does not start over");
    expect(startsOver(6.0, 0.0, 5.96, true) && !startsOver(6.0, 0.0, 5.9, true), "without a limit, as before");
  }

  // Any wakeup posted during initialization is context-bound to the destroyed
  // controller and must be discarded safely.
  app.processEvents(QEventLoop::AllEvents);

  if (failures == 0)
    std::cout << "lazy player controller tests passed\n";
  return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
