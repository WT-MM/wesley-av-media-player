// The Audio menu's labels (src/qt/audio_tracks.hpp): codec names from every
// reader's text, language names from ISO 639 codes, and hostile titles.
#include "qt/audio_tracks.hpp"

#include <QCoreApplication>
#include <QSemaphore>
#include <random>

#include "support/process_wait.hpp"

#include "support/expect.hpp"

namespace {

using wam::qt::audioCodecName;
using wam::qt::audioTrackLabel;

QSemaphore entered;
QSemaphore releaseProbe;

std::vector<wam::qt::AudioTrackInfo> slowProbe(const std::filesystem::path &, wam::media::CancellationToken) {
  entered.release();
  releaseProbe.acquire();
  return {};
}

void boundedProbes() {
  wam::qt::AudioTrackList tracks;
  int started = 0;
  for (int i = 0; i < 12; ++i) {
    tracks.reset("file.mkv", slowProbe);
    if (entered.tryAcquire(1, 150))
      ++started;
  }
  EXPECT(started > 0 && started <= 4);
  releaseProbe.release(12);
  REQUIRE(waitUntil([&] {
    QCoreApplication::processEvents();
    return tracks.ready();
  }, std::chrono::seconds(5)));
}

void codecs() {
  // Matroska CodecIDs, MP4 fourccs, mpv/libavformat names.
  EXPECT(audioCodecName(QStringLiteral("A_AAC")) == QStringLiteral("AAC"));
  EXPECT(audioCodecName(QStringLiteral("A_EAC3")) == QStringLiteral("E-AC-3"));
  EXPECT(audioCodecName(QStringLiteral("A_AC3")) == QStringLiteral("AC-3"));
  EXPECT(audioCodecName(QStringLiteral("A_MPEG/L3")) == QStringLiteral("MP3"));
  EXPECT(audioCodecName(QStringLiteral("mp4a")) == QStringLiteral("AAC"));
  EXPECT(audioCodecName(QStringLiteral("ec-3")) == QStringLiteral("E-AC-3"));
  EXPECT(audioCodecName(QStringLiteral("pcm_s16le")) == QStringLiteral("PCM"));
  EXPECT(audioCodecName(QStringLiteral("wmav2")) == QStringLiteral("WMA"));
  EXPECT(audioCodecName(QStringLiteral("opus")) == QStringLiteral("Opus"));
  EXPECT(audioCodecName(QStringLiteral("zzzz")).isEmpty() && audioCodecName({}).isEmpty());
}

void labels() {
  EXPECT(audioTrackLabel(0, QStringLiteral("eng"), {}, QStringLiteral("aac"), 2) ==
         QStringLiteral("Track 1: English — AAC Stereo"));
  EXPECT(audioTrackLabel(1, QStringLiteral("fre"), QStringLiteral("Commentary"), QStringLiteral("A_AC3"), 6) ==
         QStringLiteral("Track 2: Commentary (French) — AC-3 5.1"));
  EXPECT(audioTrackLabel(2, QStringLiteral("de"), {}, {}, 0) == QStringLiteral("Track 3: German"));
  // "und", no title, unknown codec: just the number and what is known.
  EXPECT(audioTrackLabel(0, QStringLiteral("und"), {}, QStringLiteral("??"), 1) == QStringLiteral("Track 1 — Mono"));
  EXPECT(audioTrackLabel(4, {}, {}, {}, 0) == QStringLiteral("Track 5"));
  // A title equal to the language is not said twice; an unknown code is kept.
  EXPECT(audioTrackLabel(0, QStringLiteral("eng"), QStringLiteral("English"), {}, 0) ==
         QStringLiteral("Track 1: English"));
  EXPECT(audioTrackLabel(0, QStringLiteral("qaa"), {}, {}, 0) == QStringLiteral("Track 1: qaa"));
  // Control characters in a title never reach the menu.
  EXPECT(audioTrackLabel(0, {}, QStringLiteral("a\nb\tc"), {}, 0) == QStringLiteral("Track 1: a b c"));
}

// Random bytes as language, title and codec: a label always comes back,
// starts with its number, is bounded and carries no control character.
void hostile() {
  std::mt19937 random(12345);
  for (int round = 0; round < 2000; ++round) {
    const auto noise = [&](int length) {
      QByteArray bytes;
      for (int i = 0; i < length; ++i)
        bytes.append(char(random() & 0xFF));
      return QString::fromUtf8(bytes);
    };
    const QString label = audioTrackLabel(round % 70, noise(int(random() % 8)), noise(int(random() % 600)),
                                          noise(int(random() % 12)), unsigned(random() % 100));
    EXPECT(label.startsWith(QStringLiteral("Track %1").arg(round % 70 + 1)));
    EXPECT(label.size() < 400);
    EXPECT(std::none_of(label.begin(), label.end(), [](QChar c) { return c.unicode() < 0x20; }));
  }
}

} // namespace

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  boundedProbes();
  codecs();
  const QStringList ui{QStringLiteral("de-DE"), QStringLiteral("fr-CA")};
  EXPECT(wam::qt::trackLanguageRank(QStringLiteral("fre"), ui) == 1);
  EXPECT(wam::qt::trackLanguageRank(QStringLiteral("deu"), ui) == 0);
  EXPECT(wam::qt::trackLanguageRank(QStringLiteral("und"), ui) == 2);
  labels();
  hostile();
  return failures == 0 ? 0 : 1;
}
