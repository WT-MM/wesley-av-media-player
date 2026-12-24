#include "media_info.hpp"

#include <QFileInfo>
#include <QVariantMap>

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace wam::qt::media_info {

namespace {

using media::MediaCodec;

void add(QVariantList &rows, const char *section, const char *label, const QString &value) {
  if (value.isEmpty())
    return;
  rows.append(QVariantMap{{QStringLiteral("section"), QString::fromLatin1(section)},
                          {QStringLiteral("label"), QString::fromLatin1(label)},
                          {QStringLiteral("value"), value}});
}

QString size(qint64 width, qint64 height) {
  return width > 0 && height > 0 ? QStringLiteral("%1 × %2").arg(width).arg(height) : QString();
}

QString fps(double rate) {
  if (!std::isfinite(rate) || rate <= 0.0 || rate > 10000.0)
    return {};
  return QString::number(rate, 'f', std::fabs(rate - std::round(rate)) < 0.005 ? 0 : 3) +
         QStringLiteral(" fps");
}

QString codecName(MediaCodec codec) {
  switch (codec) {
  case MediaCodec::H264: return QStringLiteral("H.264 / AVC");
  case MediaCodec::Hevc: return QStringLiteral("H.265 / HEVC");
  case MediaCodec::Av1: return QStringLiteral("AV1");
  case MediaCodec::Vp9: return QStringLiteral("VP9");
  case MediaCodec::Vp8: return QStringLiteral("VP8");
  case MediaCodec::Mpeg2Video: return QStringLiteral("MPEG-2 Video");
  case MediaCodec::Mpeg4Visual: return QStringLiteral("MPEG-4 Part 2 (Simple Profile)");
  case MediaCodec::ProRes: return QStringLiteral("Apple ProRes 422");
  case MediaCodec::ProRes4444: return QStringLiteral("Apple ProRes 4444");
  case MediaCodec::Mjpeg: return QStringLiteral("Motion JPEG");
  case MediaCodec::Wmv3: return QStringLiteral("WMV3 / VC-1");
  case MediaCodec::Aac: return QStringLiteral("AAC");
  case MediaCodec::Alac: return QStringLiteral("Apple Lossless");
  case MediaCodec::Mp3: return QStringLiteral("MP3");
  case MediaCodec::Opus: return QStringLiteral("Opus");
  case MediaCodec::Vorbis: return QStringLiteral("Vorbis");
  case MediaCodec::Pcm: return QStringLiteral("PCM");
  case MediaCodec::Ac3: return QStringLiteral("AC-3");
  case MediaCodec::Eac3: return QStringLiteral("E-AC-3");
  case MediaCodec::Flac: return QStringLiteral("FLAC");
  case MediaCodec::AdpcmIma: return QStringLiteral("IMA ADPCM");
  case MediaCodec::AdpcmMs: return QStringLiteral("Microsoft ADPCM");
  case MediaCodec::Dts: return QStringLiteral("DTS");
  case MediaCodec::TrueHd: return QStringLiteral("Dolby TrueHD");
  case MediaCodec::Mlp: return QStringLiteral("MLP");
  case MediaCodec::Wma2: return QStringLiteral("WMA v2");
  case MediaCodec::Unknown: break;
  }
  return QStringLiteral("Unknown");
}

// Decoded by WAM's own software stages rather than VideoToolbox.
bool softwareVideo(MediaCodec codec) {
  return codec == MediaCodec::Vp8 || codec == MediaCodec::Wmv3;
}

QString primariesName(media::MediaColorPrimaries value) {
  switch (value) {
  case media::MediaColorPrimaries::Bt601: return QStringLiteral("BT.601");
  case media::MediaColorPrimaries::Bt709: return QStringLiteral("BT.709");
  case media::MediaColorPrimaries::Bt2020: return QStringLiteral("BT.2020");
  case media::MediaColorPrimaries::OtherExplicit: return QStringLiteral("other");
  case media::MediaColorPrimaries::Unknown: break;
  }
  return QStringLiteral("unspecified");
}

QString transferName(media::MediaTransferFunction value) {
  switch (value) {
  case media::MediaTransferFunction::Bt709: return QStringLiteral("BT.709");
  case media::MediaTransferFunction::Srgb: return QStringLiteral("sRGB");
  case media::MediaTransferFunction::Pq: return QStringLiteral("PQ");
  case media::MediaTransferFunction::Hlg: return QStringLiteral("HLG");
  case media::MediaTransferFunction::OtherExplicit: return QStringLiteral("other");
  case media::MediaTransferFunction::Unknown: break;
  }
  return QStringLiteral("unspecified");
}

QString matrixName(media::MediaMatrixCoefficients value) {
  switch (value) {
  case media::MediaMatrixCoefficients::Bt601: return QStringLiteral("BT.601");
  case media::MediaMatrixCoefficients::Bt709: return QStringLiteral("BT.709");
  case media::MediaMatrixCoefficients::Bt2020Ncl: return QStringLiteral("BT.2020 NCL");
  case media::MediaMatrixCoefficients::OtherExplicit: return QStringLiteral("other");
  case media::MediaMatrixCoefficients::Unknown: break;
  }
  return QStringLiteral("unspecified");
}

QString hdrKind(const media::MediaVideoFormat &video) {
  if (video.transferFunction == media::MediaTransferFunction::Pq) {
    if (video.dolbyVisionConfigurationPresent)
      return QStringLiteral("Dolby Vision (PQ base layer)");
    return video.masteringDisplayColorVolumePresent || video.contentLightLevelInfoPresent
               ? QStringLiteral("HDR10 (PQ)")
               : QStringLiteral("HDR (PQ)");
  }
  if (video.transferFunction == media::MediaTransferFunction::Hlg)
    return QStringLiteral("HLG");
  return QStringLiteral("SDR");
}

QString sampleRate(double hertz) {
  if (!std::isfinite(hertz) || hertz <= 0.0 || hertz > 10'000'000.0)
    return {};
  return QString::number(hertz / 1000.0, 'f', std::fmod(hertz, 1000.0) == 0.0 ? 0 : 1) +
         QStringLiteral(" kHz");
}

const media::MediaTrackDescriptor *track(const media::MediaSourceDescriptor &descriptor,
                                         const std::optional<media::MediaTrackId> &id) {
  if (!id)
    return nullptr;
  for (const auto &candidate : descriptor.tracks)
    if (candidate.id == *id)
      return &candidate;
  return nullptr;
}

void addCommon(QVariantList &rows, const Common &common) {
  add(rows, "File", "Name", common.fileName);
  add(rows, "File", "Container", containerForPath(common.path));
  add(rows, "File", "Duration", formatDuration(common.durationSeconds));
  if (common.fileBytes >= 0)
    add(rows, "File", "File size",
        QStringLiteral("%1 MB").arg(double(common.fileBytes) / 1e6, 0, 'f', 1));
  add(rows, "File", "Overall bitrate", formatBitrate(common.fileBytes, common.durationSeconds));
}

} // namespace

QString formatDuration(double seconds) {
  if (!std::isfinite(seconds) || seconds <= 0.0)
    return {};
  const auto total = static_cast<qint64>(std::floor(std::min(seconds, 1e9)));
  const qint64 hours = total / 3600;
  const qint64 minutes = total / 60 % 60;
  const qint64 secs = total % 60;
  const QString clock = hours > 0 ? QStringLiteral("%1:%2:%3")
                                        .arg(hours)
                                        .arg(minutes, 2, 10, QLatin1Char('0'))
                                        .arg(secs, 2, 10, QLatin1Char('0'))
                                  : QStringLiteral("%1:%2").arg(minutes).arg(secs, 2, 10, QLatin1Char('0'));
  return clock + QStringLiteral(" (%1 s)").arg(seconds, 0, 'f', 3);
}

QString formatBitrate(qint64 bytes, double seconds) {
  if (bytes <= 0 || !std::isfinite(seconds) || seconds <= 0.0)
    return {};
  const double bits = double(bytes) * 8.0 / seconds;
  if (bits >= 1e6)
    return QStringLiteral("%1 Mb/s").arg(bits / 1e6, 0, 'f', 2);
  return QStringLiteral("%1 kb/s").arg(bits / 1e3, 0, 'f', 0);
}

QString containerForPath(const QString &path) {
  const QString suffix = QFileInfo(path).suffix().toLower();
  if (suffix == QLatin1String("mp4") || suffix == QLatin1String("m4v") ||
      suffix == QLatin1String("m4a"))
    return QStringLiteral("MPEG-4 (%1)").arg(suffix);
  if (suffix == QLatin1String("mov"))
    return QStringLiteral("QuickTime (mov)");
  if (suffix == QLatin1String("mkv") || suffix == QLatin1String("mka"))
    return QStringLiteral("Matroska (%1)").arg(suffix);
  if (suffix == QLatin1String("webm"))
    return QStringLiteral("WebM");
  if (suffix == QLatin1String("ts") || suffix == QLatin1String("m2ts") ||
      suffix == QLatin1String("mts"))
    return QStringLiteral("MPEG-TS (%1)").arg(suffix);
  return suffix.isEmpty() ? QString() : suffix;
}

QString channelLayout(unsigned channels) {
  switch (channels) {
  case 0: return {};
  case 1: return QStringLiteral("Mono");
  case 2: return QStringLiteral("Stereo");
  case 6: return QStringLiteral("5.1 (6 channels)");
  case 8: return QStringLiteral("7.1 (8 channels)");
  default: return QStringLiteral("%1 channels").arg(channels);
  }
}

QString profileName(const media::MediaTrackDescriptor &track) {
  const auto &record = track.codecConfiguration;
  if (track.codecConfigurationKind == media::MediaCodecConfigurationKind::AvcC &&
      record.size() >= 2) {
    // avcC: configurationVersion, AVCProfileIndication.
    switch (std::to_integer<unsigned>(record[1])) {
    case 66: return QStringLiteral("Baseline");
    case 77: return QStringLiteral("Main");
    case 88: return QStringLiteral("Extended");
    case 100: return QStringLiteral("High");
    case 110: return QStringLiteral("High 10");
    case 122: return QStringLiteral("High 4:2:2");
    case 244: return QStringLiteral("High 4:4:4");
    default: return {};
    }
  }
  if (track.codecConfigurationKind == media::MediaCodecConfigurationKind::HvcC &&
      record.size() >= 2) {
    // hvcC: configurationVersion, then profile_space(2) tier(1) profile_idc(5).
    switch (std::to_integer<unsigned>(record[1]) & 0x1FU) {
    case 1: return QStringLiteral("Main");
    case 2: return QStringLiteral("Main 10");
    case 3: return QStringLiteral("Main Still Picture");
    case 4: return QStringLiteral("Range Extensions");
    default: return {};
    }
  }
  return {};
}

QVariantList nativeRows(const Common &common, const media::MediaSourceDescriptor &descriptor,
                        double frameDurationSeconds) {
  QVariantList rows;
  addCommon(rows, common);
  const auto *video = track(descriptor, descriptor.selectedVideo);
  if (video && video->video) {
    const auto &format = *video->video;
    const QString profile = profileName(*video);
    add(rows, "Video", "Codec",
        codecName(video->codec) + (profile.isEmpty() ? QString() : QStringLiteral(", ") + profile));
    add(rows, "Video", "Coded size", size(format.codedWidth, format.codedHeight));
    add(rows, "Video", "Display size", size(format.displayWidth, format.displayHeight));
    if (format.rotationDegrees != 0)
      add(rows, "Video", "Rotation", QStringLiteral("%1°").arg(format.rotationDegrees));
    if (frameDurationSeconds > 0.0)
      add(rows, "Video", "Frame rate", fps(1.0 / frameDurationSeconds) +
                                            QStringLiteral(" (from the frame on screen)"));
    if (format.bitsPerComponent > 0)
      add(rows, "Video", "Bit depth", QStringLiteral("%1-bit").arg(format.bitsPerComponent));
    add(rows, "Video", "Colour",
        QStringLiteral("%1 primaries, %2 transfer, %3 matrix")
            .arg(primariesName(format.colorPrimaries), transferName(format.transferFunction),
                 matrixName(format.matrixCoefficients)));
    add(rows, "Video", "Range", format.fullRangeVideo ? QStringLiteral("Full") : QStringLiteral("Limited"));
    add(rows, "Video", "Dynamic range", hdrKind(format));
  }
  const auto *audio = track(descriptor, descriptor.selectedAudio);
  if (audio && audio->audio) {
    add(rows, "Audio", "Codec", codecName(audio->codec));
    add(rows, "Audio", "Sample rate", sampleRate(audio->audio->sampleRate));
    add(rows, "Audio", "Channels", channelLayout(audio->audio->channels));
  }
  add(rows, "Tracks", "Subtitle tracks", QString::number(common.subtitleTracks));
  QString route = QStringLiteral("Native");
  if (video)
    route += softwareVideo(video->codec) ? QStringLiteral(" (software video decoder)")
                                         : QStringLiteral(" (VideoToolbox)");
  else if (audio)
    route += QStringLiteral(" (audio only)");
  add(rows, "Playback", "Route", route);
  return rows;
}

QVariantList mpvRows(const Common &common, const PropertyReader &property,
                     const QString &fallbackReason) {
  const auto text = [&property](const char *name) {
    const std::optional<QString> value = property(name);
    return value ? value->left(200) : QString();
  };
  const auto number = [&text](const char *name) {
    bool ok = false;
    const double value = text(name).toDouble(&ok);
    return ok ? value : 0.0;
  };
  QVariantList rows;
  addCommon(rows, common);
  add(rows, "File", "Format (mpv)", text("file-format"));
  const QString videoFormat = text("video-format");
  if (!videoFormat.isEmpty()) {
    const QString description = text("video-codec");
    add(rows, "Video", "Codec",
        description.isEmpty() || description == videoFormat
            ? videoFormat
            : QStringLiteral("%1 (%2)").arg(description, videoFormat));
    add(rows, "Video", "Coded size",
        size(qint64(number("video-params/w")), qint64(number("video-params/h"))));
    add(rows, "Video", "Display size", size(qint64(number("dwidth")), qint64(number("dheight"))));
    add(rows, "Video", "Frame rate", fps(number("container-fps")));
    const QString primaries = text("video-params/primaries");
    const QString gamma = text("video-params/gamma");
    if (!primaries.isEmpty() || !gamma.isEmpty())
      add(rows, "Video", "Colour",
          QStringLiteral("%1 primaries, %2 transfer, %3 matrix")
              .arg(primaries, gamma, text("video-params/colormatrix")));
    const QString levels = text("video-params/colorlevels");
    add(rows, "Video", "Range",
        levels == QLatin1String("full") ? QStringLiteral("Full")
        : levels.isEmpty()              ? QString()
                                        : QStringLiteral("Limited"));
    add(rows, "Video", "Dynamic range",
        gamma == QLatin1String("pq")    ? QStringLiteral("HDR (PQ)")
        : gamma == QLatin1String("hlg") ? QStringLiteral("HLG")
        : gamma.isEmpty()               ? QString()
                                        : QStringLiteral("SDR"));
  }
  const QString audioCodec = text("audio-codec-name");
  if (!audioCodec.isEmpty()) {
    const QString description = text("audio-codec");
    add(rows, "Audio", "Codec",
        description.isEmpty() ? audioCodec : QStringLiteral("%1 (%2)").arg(description, audioCodec));
    add(rows, "Audio", "Sample rate", sampleRate(number("audio-params/samplerate")));
    const double channels = number("audio-params/channel-count");
    add(rows, "Audio", "Channels",
        channels > 0 && channels <= 64 ? channelLayout(unsigned(channels)) : QString());
  }
  add(rows, "Tracks", "Subtitle tracks", QString::number(common.subtitleTracks));
  const QString chapters = text("chapters");
  add(rows, "Tracks", "Chapters", chapters.isEmpty() ? QString() : chapters);
  const QString hwdec = text("hwdec-current");
  add(rows, "Playback", "Route",
      QStringLiteral("Compatibility (mpv, %1)")
          .arg(hwdec.isEmpty() || hwdec == QLatin1String("no")
                   ? QStringLiteral("software decoding")
                   : QStringLiteral("hardware decoding: ") + hwdec));
  add(rows, "Playback", "Why not native",
      fallbackReason.isEmpty() ? QStringLiteral("not stated") : fallbackReason.left(400));
  return rows;
}

} // namespace wam::qt::media_info
