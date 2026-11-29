// Media Info's formatting (src/qt/media_info.hpp): both routes' rows, and
// the codec-record parsing that reads file bytes.
#include "qt/media_info.hpp"

#include <QVariantMap>

#include <map>
#include <random>

#include "support/expect.hpp"

namespace {

namespace mi = wam::qt::media_info;
using namespace wam::media;

QString value(const QVariantList &rows, const char *label) {
  for (const QVariant &row : rows)
    if (row.toMap().value(QStringLiteral("label")).toString() == QLatin1String(label))
      return row.toMap().value(QStringLiteral("value")).toString();
  return {};
}

void pieces() {
  EXPECT(mi::formatDuration(0).isEmpty());
  EXPECT(mi::formatDuration(65.5) == QStringLiteral("1:05 (65.500 s)"));
  EXPECT(mi::formatDuration(3661).startsWith(QStringLiteral("1:01:01")));
  EXPECT(mi::formatBitrate(1'000'000, 8.0) == QStringLiteral("1.00 Mb/s"));
  EXPECT(mi::formatBitrate(1000, 1.0) == QStringLiteral("8 kb/s"));
  EXPECT(mi::formatBitrate(-1, 1.0).isEmpty() && mi::formatBitrate(10, 0).isEmpty());
  EXPECT(mi::containerForPath(QStringLiteral("/a/b.MKV")) == QStringLiteral("Matroska (mkv)"));
  EXPECT(mi::containerForPath(QStringLiteral("/a/b.mp4")) == QStringLiteral("MPEG-4 (mp4)"));
  EXPECT(mi::channelLayout(2) == QStringLiteral("Stereo") && mi::channelLayout(6).startsWith(QStringLiteral("5.1")));

  MediaTrackDescriptor avc;
  avc.codecConfigurationKind = MediaCodecConfigurationKind::AvcC;
  avc.codecConfiguration = {std::byte{1}, std::byte{100}, std::byte{0}, std::byte{31}};
  EXPECT(mi::profileName(avc) == QStringLiteral("High"));
  avc.codecConfiguration.resize(1);
  EXPECT(mi::profileName(avc).isEmpty());
  MediaTrackDescriptor hevc;
  hevc.codecConfigurationKind = MediaCodecConfigurationKind::HvcC;
  hevc.codecConfiguration = {std::byte{1}, std::byte{0x22}};
  EXPECT(mi::profileName(hevc) == QStringLiteral("Main 10"));

  // Hostile records of every length never read out of bounds or throw.
  std::mt19937 rng(0x1F0);
  for (int round = 0; round < 2000; ++round) {
    MediaTrackDescriptor track;
    track.codecConfigurationKind = round % 2 ? MediaCodecConfigurationKind::AvcC
                                             : MediaCodecConfigurationKind::HvcC;
    track.codecConfiguration.resize(std::uniform_int_distribution<int>(0, 6)(rng));
    for (auto &b : track.codecConfiguration)
      b = std::byte(std::uniform_int_distribution<int>(0, 255)(rng));
    static_cast<void>(mi::profileName(track));
  }
}

void nativeRoute() {
  MediaSourceDescriptor descriptor;
  MediaTrackDescriptor video;
  video.id = 1;
  video.kind = MediaTrackKind::Video;
  video.codec = MediaCodec::Hevc;
  video.codecConfigurationKind = MediaCodecConfigurationKind::HvcC;
  video.codecConfiguration = {std::byte{1}, std::byte{0x02}};
  MediaVideoFormat format;
  format.codedWidth = 3840;
  format.codedHeight = 2160;
  format.displayWidth = 3840;
  format.displayHeight = 2160;
  format.bitsPerComponent = 10;
  format.colorPrimaries = MediaColorPrimaries::Bt2020;
  format.transferFunction = MediaTransferFunction::Pq;
  format.matrixCoefficients = MediaMatrixCoefficients::Bt2020Ncl;
  format.masteringDisplayColorVolumePresent = true;
  video.video = format;
  MediaTrackDescriptor audio;
  audio.id = 2;
  audio.kind = MediaTrackKind::Audio;
  audio.codec = MediaCodec::Eac3;
  audio.audio = MediaAudioFormat{};
  audio.audio->sampleRate = 48000;
  audio.audio->channels = 6;
  descriptor.tracks = {video, audio};
  descriptor.selectedVideo = 1;
  descriptor.selectedAudio = 2;

  mi::Common common{QStringLiteral("movie.mkv"), QStringLiteral("/m/movie.mkv"), 10'000'000, 10.0, 3};
  const QVariantList rows = mi::nativeRows(common, descriptor, 1.0 / 24.0);
  EXPECT(value(rows, "Container") == QStringLiteral("Matroska (mkv)"));
  EXPECT(value(rows, "Overall bitrate") == QStringLiteral("8.00 Mb/s"));
  EXPECT(value(rows, "Codec").startsWith(QStringLiteral("H.265 / HEVC, Main 10")));
  EXPECT(value(rows, "Display size") == QStringLiteral("3840 × 2160"));
  EXPECT(value(rows, "Frame rate").startsWith(QStringLiteral("24 fps")));
  EXPECT(value(rows, "Dynamic range") == QStringLiteral("HDR10 (PQ)"));
  EXPECT(value(rows, "Colour").startsWith(QStringLiteral("BT.2020 primaries, PQ transfer")));
  EXPECT(value(rows, "Sample rate") == QStringLiteral("48 kHz"));
  EXPECT(value(rows, "Subtitle tracks") == QStringLiteral("3"));
  EXPECT(value(rows, "Route") == QStringLiteral("Native (VideoToolbox)"));
  EXPECT(value(rows, "Why not native").isEmpty());

  // A selected id with no track behind it states nothing about that track.
  descriptor.selectedVideo = 99;
  EXPECT(value(mi::nativeRows(common, descriptor, 0), "Coded size").isEmpty());
}

void mpvRoute() {
  const std::map<std::string, QString> properties = {
      {"file-format", QStringLiteral("asf")},
      {"video-format", QStringLiteral("wmv2")},
      {"video-codec", QStringLiteral("Windows Media Video 8")},
      {"video-params/w", QStringLiteral("320")},
      {"video-params/h", QStringLiteral("180")},
      {"dwidth", QStringLiteral("320")},
      {"dheight", QStringLiteral("180")},
      {"container-fps", QStringLiteral("29.970030")},
      {"video-params/gamma", QStringLiteral("bt.1886")},
      {"video-params/primaries", QStringLiteral("bt.709")},
      {"video-params/colorlevels", QStringLiteral("limited")},
      {"hwdec-current", QStringLiteral("no")},
  };
  const mi::PropertyReader reader = [&properties](const char *name) -> std::optional<QString> {
    const auto found = properties.find(name);
    return found == properties.end() ? std::nullopt : std::optional<QString>(found->second);
  };
  mi::Common common{QStringLiteral("clip.wmv"), QStringLiteral("/m/clip.wmv"), -1, 20.0, 0};
  const QVariantList rows = mi::mpvRows(common, reader, QStringLiteral("Unsupported codec wmv2"));
  EXPECT(value(rows, "Codec") == QStringLiteral("Windows Media Video 8 (wmv2)"));
  EXPECT(value(rows, "Coded size") == QStringLiteral("320 × 180"));
  EXPECT(value(rows, "Frame rate") == QStringLiteral("29.970 fps"));
  EXPECT(value(rows, "Dynamic range") == QStringLiteral("SDR"));
  EXPECT(value(rows, "Range") == QStringLiteral("Limited"));
  EXPECT(value(rows, "Route") == QStringLiteral("Compatibility (mpv, software decoding)"));
  EXPECT(value(rows, "Why not native") == QStringLiteral("Unsupported codec wmv2"));
  EXPECT(value(rows, "Overall bitrate").isEmpty()); // size unknown
  // mpv with nothing to say: no invented rows, but the route is still named.
  const QVariantList empty = mi::mpvRows(common, [](const char *) { return std::nullopt; }, {});
  EXPECT(value(empty, "Codec").isEmpty() && value(empty, "Why not native") == QStringLiteral("not stated"));
}

} // namespace

int main() {
  pieces();
  nativeRoute();
  mpvRoute();
  return failures == 0 ? 0 : 1;
}
