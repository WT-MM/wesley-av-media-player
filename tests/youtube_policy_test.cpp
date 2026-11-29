#include "qt/youtube_policy.hpp"

#include <QFile>
#include <QString>
#include <QUrl>

#include <chrono>
#include <string>

#include "support/expect.hpp"

namespace yt = wam::qt::youtube;
using namespace std::chrono_literals;

namespace {

QByteArray fixture(const char *name) {
  QFile file(QStringLiteral(WAM_YOUTUBE_FIXTURES "/") + QLatin1String(name));
  if (!file.open(QIODevice::ReadOnly)) {
    std::cerr << "missing fixture " << name << '\n';
    ++failures;
    return {};
  }
  return file.readAll();
}

QString idOf(const char *url) {
  const auto link = yt::parseLink(QUrl(QString::fromLatin1(url)));
  return link ? link->videoId : QString();
}

double startOf(const char *url) {
  const auto link = yt::parseLink(QUrl(QString::fromLatin1(url)));
  return link ? link->startSeconds : -1.0;
}

void testLinks() {
  const QString id = QStringLiteral("dQw4w9WgXcQ");
  expect(idOf("https://www.youtube.com/watch?v=dQw4w9WgXcQ") == id, "watch URL");
  expect(idOf("http://youtube.com/watch?feature=share&v=dQw4w9WgXcQ&list=PL1") == id,
         "watch URL with other query items");
  expect(idOf("https://youtu.be/dQw4w9WgXcQ?si=abc") == id, "youtu.be short link");
  expect(idOf("https://www.youtube.com/shorts/dQw4w9WgXcQ") == id, "shorts");
  expect(idOf("https://www.youtube.com/live/dQw4w9WgXcQ?feature=shared") == id, "live");
  expect(idOf("https://m.youtube.com/watch?v=dQw4w9WgXcQ") == id, "mobile host");
  expect(idOf("https://music.youtube.com/watch?v=dQw4w9WgXcQ") == id, "music host");
  expect(idOf("https://WWW.YouTube.com/watch?v=dQw4w9WgXcQ") == id, "host case");
  expect(idOf("https://www.youtube-nocookie.com/embed/dQw4w9WgXcQ") == id, "embed");

  expect(idOf("https://www.youtube.com/playlist?list=PL123").isEmpty(),
         "playlist page is not a video");
  expect(idOf("https://www.youtube.com/watch?v=short").isEmpty(), "bad id length");
  expect(idOf("https://www.youtube.com/watch?v=dQw4w9WgXc!").isEmpty(), "bad id chars");
  expect(idOf("https://notyoutube.com/watch?v=dQw4w9WgXcQ").isEmpty(), "lookalike host");
  expect(idOf("https://youtube.com.evil.example/watch?v=dQw4w9WgXcQ").isEmpty(),
         "suffix host");
  expect(idOf("https://vimeo.com/123456").isEmpty(), "other site");
  expect(idOf("file:///Users/me/watch?v=dQw4w9WgXcQ").isEmpty(), "local file");
  expect(idOf("ftp://youtube.com/watch?v=dQw4w9WgXcQ").isEmpty(), "non-http scheme");

  expect(startOf("https://youtu.be/dQw4w9WgXcQ?t=90") == 90.0, "t=90");
  expect(startOf("https://www.youtube.com/watch?v=dQw4w9WgXcQ&t=1m30s") == 90.0, "t=1m30s");
  expect(startOf("https://www.youtube.com/watch?v=dQw4w9WgXcQ&t=1h2m3s") == 3723.0,
         "t=1h2m3s");
  expect(startOf("https://www.youtube.com/watch?v=dQw4w9WgXcQ&t=45s") == 45.0, "t=45s");
  expect(startOf("https://www.youtube.com/watch?v=dQw4w9WgXcQ#t=2m") == 120.0, "#t=2m");
  expect(startOf("https://www.youtube.com/embed/dQw4w9WgXcQ?start=12") == 12.0, "start=");
  expect(startOf("https://www.youtube.com/watch?v=dQw4w9WgXcQ&t=junk") == 0.0,
         "malformed t is ignored");
  expect(startOf("https://www.youtube.com/watch?v=dQw4w9WgXcQ") == 0.0, "no t");

  expect(yt::canonicalUrl(id) == QStringLiteral("https://www.youtube.com/watch?v=dQw4w9WgXcQ"),
         "canonical URL");
  expect(yt::canonicalUrl(id).startsWith(QLatin1String(yt::kCanonicalPrefix)),
         "canonical prefix");
}

void testSelection() {
  const QByteArray watch = fixture("watch_dash.json");
  QString error;
  auto chosen = yt::selectFormats(watch, 1080, &error);
  expect(chosen.has_value(), "DASH ladder selects");
  if (chosen) {
    expect(chosen->videoId == QStringLiteral("dQw4w9WgXcQ"), "video id");
    expect(chosen->title == QStringLiteral("Fixture: DASH ladder"), "title");
    expect(!chosen->live, "not live");
    expect(chosen->primaryFormatId == QStringLiteral("299"),
           "1080p: 60 fps first, then H.264 over VP9/AV1, then HTTPS over HLS");
    expect(chosen->audioFormatId == QStringLiteral("140"),
           "AAC preferred over Opus within the same bitrate band");
    expect(chosen->separateAudio(), "DASH needs separate audio");
    expect(chosen->combinedFormatId == QStringLiteral("18"), "combined fallback noted");
    expect(chosen->nativeCacheFormat == QStringLiteral("299+140"),
           "cache pair is the streamed pair when that is already H.264+AAC");
    expect(chosen->primaryUrl.toEncoded().contains("sparams=expire,ei,ip,id,itag"),
           "stream URL keeps raw commas");
  }

  chosen = yt::selectFormats(watch, 2160);
  expect(chosen && chosen->primaryFormatId == QStringLiteral("313"),
         "2160p: VP9 over AV1 at equal quality");
  expect(chosen && chosen->nativeCacheFormat == QStringLiteral("299+140"),
         "cache stays H.264+AAC (native-playable) while the stream is 4K VP9");
  chosen = yt::selectFormats(watch, 1600);
  expect(chosen && chosen->primaryFormatId == QStringLiteral("271"),
         "1600-pixel screen gets the tallest stream that fits, 1440p");
  chosen = yt::selectFormats(watch, 100);
  expect(chosen && chosen->primaryFormatId == QStringLiteral("160"),
         "nothing fits: the shortest stream above the cap, H.264 first");
  expect(chosen && chosen->combinedFormatId.isEmpty(),
         "no combined format fits a 100-pixel cap");

  const QByteArray dubbed = fixture("dubbed_lowres.json");
  chosen = yt::selectFormats(dubbed, 1080);
  expect(chosen && chosen->primaryFormatId == QStringLiteral("135"), "480p separate video");
  expect(chosen && chosen->audioFormatId == QStringLiteral("251-1"),
         "original language first; a far better bitrate beats the AAC preference");
  expect(chosen && chosen->nativeCacheFormat == QStringLiteral("135+140-1"),
         "cache audio is AAC in the original language, never the dub");
  chosen = yt::selectFormats(dubbed, 360);
  expect(chosen && chosen->primaryFormatId == QStringLiteral("18") &&
             !chosen->separateAudio(),
         "a combined format as tall as the separate video is good enough");

  chosen = yt::selectFormats(fixture("live_hls.json"), 720);
  expect(chosen && chosen->live, "live flag");
  expect(chosen && chosen->primaryFormatId == QStringLiteral("95") &&
             !chosen->separateAudio(),
         "live HLS: best combined variant within the cap");

  chosen = yt::selectFormats(fixture("audio_only.json"), 1080);
  expect(chosen && chosen->primaryFormatId == QStringLiteral("140") &&
             !chosen->separateAudio() && chosen->primaryHeight == 0,
         "audio-only content plays its best audio");
  expect(chosen && chosen->nativeCacheFormat.isEmpty(), "no video, no cache pair");

  error.clear();
  expect(!yt::selectFormats("{not json", 1080, &error) && !error.isEmpty(),
         "malformed output is an error");
  error.clear();
  expect(!yt::selectFormats(R"({"id":"x","formats":[]})", 1080, &error) &&
             !error.isEmpty(),
         "no formats is an error");
}

void testEdl() {
  const QUrl video(QStringLiteral("https://a.example/v?x=1,2&y=%2C"));
  const QUrl audio(QStringLiteral("https://a.example/a?z=3"));
  const QByteArray video_bytes = video.toEncoded();
  const QByteArray expected =
      "# mpv EDL v0\n!new_stream\n!no_clip\n%" +
      QByteArray::number(video_bytes.size()) + "%" + video_bytes +
      "\n!new_stream\n!no_clip\n%" + QByteArray::number(audio.toEncoded().size()) +
      "%" + audio.toEncoded() + "\n";
  expect(yt::edlDocument(video, audio) == expected, "two-stream EDL");
  expect(video_bytes == "https://a.example/v?x=1,2&y=%2C",
         "URL bytes survive QUrl unchanged");
  expect(yt::edlDocument(video, {}).count("!new_stream") == 1, "single-stream EDL");
}

void testEviction() {
  const auto now = std::chrono::system_clock::time_point(1'000'000h);
  const auto entry = [&](const char *name, std::uintmax_t mb, auto age, bool in_use = false) {
    return yt::CacheEntry{name, mb * 1'000'000U, now - age, in_use};
  };
  const yt::CacheLimits two_days{48h, 1000U * 1'000'000U};

  auto evicted = yt::chooseEvictions(
      {entry("old.mp4", 10, 49h), entry("fresh.mp4", 10, 1h),
       entry("old-open.mp4", 10, 100h, true)},
      two_days, now);
  expect(evicted.size() == 1 && evicted[0] == "old.mp4",
         "age limit evicts old files but never an open one");

  evicted = yt::chooseEvictions(
      {entry("a.mp4", 400, 3h), entry("b.mp4", 400, 2h), entry("c.mp4", 400, 1h)},
      two_days, now);
  expect(evicted.size() == 1 && evicted[0] == "a.mp4",
         "size limit evicts least recently used first, only as needed");

  evicted = yt::chooseEvictions(
      {entry("a.mp4", 400, 3h, true), entry("b.mp4", 400, 2h), entry("c.mp4", 400, 1h)},
      two_days, now);
  expect(evicted.size() == 1 && evicted[0] == "b.mp4",
         "an in-use file counts toward the limit but is skipped");

  evicted = yt::chooseEvictions(
      {entry("a.mp4", 900, 3h, true), entry("b.mp4", 900, 2h, true)}, two_days, now);
  expect(evicted.empty(), "nothing evictable when everything is open");

  evicted = yt::chooseEvictions(
      {entry("old.mp4", 600, 72h), entry("b.mp4", 800, 2h), entry("c.mp4", 300, 1h)},
      two_days, now);
  expect(evicted.size() == 2 && evicted[0] == "old.mp4" && evicted[1] == "b.mp4",
         "age eviction happens first, then LRU on what remains");

  evicted = yt::chooseEvictions({entry("exact.mp4", 1000, 48h)}, two_days, now);
  expect(evicted.empty(), "exactly at both limits is kept");

  evicted = yt::chooseEvictions(
      {entry("a.mp4", 1, 0h), entry("b.mp4", 1, 0h, true)}, {-1s, 0}, now);
  expect(evicted.size() == 1 && evicted[0] == "a.mp4",
         "clearing (zero limits) removes everything not in use");

  expect(yt::chooseEvictions({}, two_days, now).empty(), "empty cache");
}

} // namespace

void testArguments() {
  const QString ffmpeg = QStringLiteral("/opt/ffmpeg");
  const auto resolve = [](const QString &browser) {
    return yt::resolveArguments(browser, QStringLiteral("jNQXAC9IVRw"));
  };
  const auto download = [&](const QString &browser) {
    return yt::downloadArguments(browser, QStringLiteral("/c/info.json"),
                                 QStringLiteral("18"), QStringLiteral("/c/x.%(ext)s"),
                                 ffmpeg);
  };
  const QStringList off_resolve{
      QStringLiteral("--ignore-config"), QStringLiteral("-J"),
      QStringLiteral("--no-playlist"), QStringLiteral("--no-warnings"),
      QStringLiteral("https://www.youtube.com/watch?v=jNQXAC9IVRw")};
  expect(resolve(QString()) == off_resolve, "off: resolve arguments unchanged");
  expect(!download(QString()).contains(QStringLiteral("--cookies-from-browser")) &&
             download(QString()).first() == QStringLiteral("--ignore-config"),
         "off: no cookie flag in the download");

  for (const QStringList &arguments :
       {resolve(QStringLiteral("chrome")), download(QStringLiteral("chrome"))}) {
    expect(arguments.mid(0, 3) == QStringList{QStringLiteral("--ignore-config"),
                                             QStringLiteral("--cookies-from-browser"),
                                             QStringLiteral("chrome")},
           "chrome: --cookies-from-browser chrome right after --ignore-config");
    expect(arguments.count(QStringLiteral("--cookies-from-browser")) == 1,
           "chrome: the flag appears once");
  }
  expect(resolve(QStringLiteral("chrome")).mid(3) == off_resolve.mid(1),
         "chrome: the rest of the resolve is unchanged");

  for (const QString &bogus : {QStringLiteral("arc"), QStringLiteral("Chrome"),
                               QStringLiteral("chrome --exec rm"),
                               QStringLiteral("chrome:Profile 1")}) {
    expect(resolve(bogus) == off_resolve, "a value off the allow-list is off: resolve");
    expect(!download(bogus).contains(QStringLiteral("--cookies-from-browser")),
           "a value off the allow-list is off: download");
  }

  expect(yt::isBotCheck("ERROR: [youtube] x: Sign in to confirm you\xe2\x80\x99re not a bot."),
         "bot check, typographic apostrophe");
  expect(yt::isBotCheck("ERROR: confirm you're not a bot"), "bot check, ASCII apostrophe");
  expect(!yt::isBotCheck("ERROR: Video unavailable"), "not a bot check");
}

int main() {
  testArguments();
  testLinks();
  testSelection();
  testEdl();
  testEviction();
  if (failures == 0)
    std::cout << "youtube policy: all expectations passed\n";
  return failures == 0 ? 0 : 1;
}
