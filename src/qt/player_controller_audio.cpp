// Audio track selection (player_controller.hpp, audio_tracks.hpp).
#include "player_controller.hpp"

#include "audio_tracks.hpp"

#include <QFile>
#include <QVariantMap>

#include <algorithm>

namespace wam::qt {
namespace {

// The descriptor's codec as reader text audioCodecName() understands.
const char *descriptorCodec(media::MediaCodec codec) {
  switch (codec) {
  case media::MediaCodec::Aac: return "aac";
  case media::MediaCodec::Alac: return "alac";
  case media::MediaCodec::Mp3: return "mp3";
  case media::MediaCodec::Opus: return "opus";
  case media::MediaCodec::Vorbis: return "vorbis";
  case media::MediaCodec::Pcm: return "pcm";
  case media::MediaCodec::Ac3: return "ac3";
  case media::MediaCodec::Eac3: return "eac3";
  case media::MediaCodec::Flac: return "flac";
  case media::MediaCodec::Dts: return "dts";
  case media::MediaCodec::TrueHd: return "truehd";
  case media::MediaCodec::Wma2: return "wma";
  default: return "";
  }
}

std::optional<std::filesystem::path> localFile(const QUrl &url) {
  if (!url.isLocalFile() || url.toLocalFile().isEmpty())
    return std::nullopt;
  return std::filesystem::path(QFile::encodeName(url.toLocalFile()).constData());
}

} // namespace

QVariantList PlayerController::audioTracks() const {
  QVariantList list;
  list.reserve(static_cast<qsizetype>(audio_tracks_.size()));
  for (std::size_t i = 0; i < audio_tracks_.size(); ++i)
    list.append(QVariantMap{{QStringLiteral("id"), static_cast<int>(i)},
                            {QStringLiteral("label"), audio_tracks_[i].label}});
  return list;
}

std::uint64_t PlayerController::audioTrackNativeId(int index) const {
  return index >= 0 && index < static_cast<int>(audio_tracks_.size())
             ? audio_tracks_[static_cast<std::size_t>(index)].nativeId
             : 0;
}

void PlayerController::resetAudioTracksForMediaChange() {
  audio_switch_.reset();
  const auto file = localFile(source_);
  // Read for every local file, whichever route ends up playing it: the
  // native ids are also what the per-file memory keeps.
  audio_list_->reset(file, native_ ? native_->audioTrackProbe() : nullptr);
  refreshAudioTracks();
}

void PlayerController::refreshAudioTracks() {
  std::vector<AudioTrackEntry> next;
  int active = -1;
  const std::vector<AudioTrackInfo> &file = audio_list_->tracks();
  if (source_.isEmpty()) {
    // nothing
  } else if (nativeRouteActive()) {
    const auto descriptor = native_->mediaDescriptor();
    const std::optional<media::MediaTrackId> selected =
        descriptor ? descriptor->selectedAudio : std::nullopt;
    for (std::size_t i = 0; i < file.size(); ++i) {
      const AudioTrackInfo &track = file[i];
      next.push_back({audioTrackLabel(static_cast<int>(i), QString::fromStdString(track.language),
                                      QString::fromStdString(track.title),
                                      QString::fromStdString(track.codec), track.channels),
                      0, track.nativeId});
      if (selected && *selected == track.nativeId)
        active = static_cast<int>(i);
    }
    // The reader saw nothing it knows (or has not finished): the session's
    // own track is the one there is.
    if (next.empty() && selected && descriptor) {
      for (const auto &track : descriptor->tracks) {
        if (track.id != *selected || !track.audio)
          continue;
        next.push_back({audioTrackLabel(0, QString::fromStdString(track.language),
                                        QString::fromStdString(track.label),
                                        QString::fromLatin1(descriptorCodec(track.codec)),
                                        track.audio->channels),
                        0, track.id});
        active = 0;
      }
    }
  } else if (engineReady() && !mpv_.opening()) {
    const std::int64_t count = std::min<std::int64_t>(
        mpv_.intProperty("track-list/count").value_or(0), 1024);
    const auto field = [this](std::int64_t index, const char *name) {
      const QByteArray property = QByteArrayLiteral("track-list/") +
                                  QByteArray::number(index) + '/' + name;
      return mpv_.stringProperty(property.constData()).value_or(QString());
    };
    const std::int64_t playing = mpv_.currentTrackId("aid");
    for (std::int64_t index = 0;
         index < count && next.size() < kMaximumAudioTracks; ++index) {
      if (field(index, "type") != QLatin1String("audio"))
        continue;
      bool ok = false;
      const std::int64_t aid = field(index, "id").toLongLong(&ok);
      if (!ok || aid <= 0)
        continue;
      const int ordinal = static_cast<int>(next.size());
      next.push_back({audioTrackLabel(ordinal, field(index, "lang"), field(index, "title"),
                                      field(index, "codec"),
                                      field(index, "demux-channel-count").toUInt()),
                      aid, 0});
      if (aid == playing)
        active = ordinal;
    }
    // The file reader numbers the same tracks in the same order; its native
    // ids ride along when both agree on how many there are.
    if (file.size() == next.size())
      for (std::size_t i = 0; i < next.size(); ++i)
        next[i].nativeId = file[i].nativeId;
    // The native route refused the switched-to track and handed the file
    // to mpv, which starts it from the top with its own choice: select what
    // was asked for and go back to where it was playing.
    if (audio_switch_ && !next.empty()) {
      const AudioSwitch wanted = *audio_switch_;
      audio_switch_.reset();
      if (wanted.index < static_cast<int>(next.size()) &&
          mpv_.setTrackSelection("aid", next[static_cast<std::size_t>(wanted.index)].mpvAid)) {
        active = wanted.index;
      } else {
        setLastNotice(QStringLiteral("Could not switch the audio track."));
      }
      // Queued: an `aid` change makes mpv re-sync its demuxer, and a seek
      // issued inside the same turn lands on the next keyframe instead.
      if (wanted.position > 0.0)
        QMetaObject::invokeMethod(
            this, [this, at = wanted.position, source = source_] {
              if (source_ == source && !nativeRouteActive())
                seekTo(at);
            },
            Qt::QueuedConnection);
      emit activeAudioTrackChanged();
    }
  }
  if (next != audio_tracks_) {
    audio_tracks_ = std::move(next);
    emit audioTracksChanged();
  }
  if (active != active_audio_track_) {
    active_audio_track_ = active;
    emit activeAudioTrackChanged();
  }
}

void PlayerController::selectAudioTrack(int index) {
  const auto done = [this] { emit activeAudioTrackChanged(); };
  if (!hasMedia() || index < 0 || index >= static_cast<int>(audio_tracks_.size()) ||
      index == active_audio_track_ || audio_switch_)
    return done(); // re-syncs a menu item that flipped its own check mark
  const AudioTrackEntry &entry = audio_tracks_[static_cast<std::size_t>(index)];
  if (!nativeRouteActive()) {
    if (entry.mpvAid > 0 && mpv_.setTrackSelection("aid", entry.mpvAid))
      active_audio_track_ = index;
    else
      setLastNotice(QStringLiteral("Could not switch to ") + entry.label + QLatin1Char('.'));
    return done();
  }
  if (entry.nativeId == 0) {
    setLastNotice(QStringLiteral("Could not switch to ") + entry.label + QLatin1Char('.'));
    return done();
  }
  // The native pipeline admits one audio track per session: re-open this
  // file where it is, in the state it is in, with that track preferred.
  // Same source, so subtitles, chapters, the A-B loop and the delays stay.
  const AudioSwitch wanted{index, entry.nativeId, position_, paused_};
  cancelScrollGesture();
  invalidateNativeSeekIntents();
  const double at = position_ > 0.0 ? exactNativeSeekTarget(position_) : 0.0;
  if (!native_->open(source_, at, wanted.paused, wanted.nativeId)) {
    setLastNotice(QStringLiteral("Could not switch to ") + entry.label + QLatin1Char('.'));
    return done();
  }
  audio_switch_ = wanted;
  setMediaPhase(MediaOpening{source_});
  done();
}

// The re-open landed natively: did the session take the track?
void PlayerController::finishNativeAudioSwitch() {
  if (!audio_switch_ || !nativeRouteActive())
    return; // not ours, or mpv got the file (refreshAudioTracks finishes it)
  const AudioSwitch wanted = *audio_switch_;
  audio_switch_.reset();
  const auto descriptor = native_->mediaDescriptor();
  const bool taken = descriptor && descriptor->selectedAudio &&
                     *descriptor->selectedAudio == wanted.nativeId;
  if (!taken) {
    const QString label = wanted.index < static_cast<int>(audio_tracks_.size())
                              ? audio_tracks_[static_cast<std::size_t>(wanted.index)].label
                              : QStringLiteral("that audio track");
    setLastNotice(QStringLiteral("Could not switch to ") + label +
                  QStringLiteral(": the native engine kept its own track."));
  }
  emit activeAudioTrackChanged();
}

} // namespace wam::qt
