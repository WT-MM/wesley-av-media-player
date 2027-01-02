// Audio track selection (player_controller.hpp, audio_tracks.hpp).
#include "player_controller.hpp"

#include "app_settings.hpp"
#include "audio_tracks.hpp"
#include "subtitle_sources.hpp"
#include "subtitle_bitmap_provider.hpp"
#include "transport_math.hpp"

#include <QFileInfo>
#include <QLocale>
#include <utility>

#include <QVariantMap>

#include <algorithm>
#include <cmath>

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
  return QFileInfo(url.toLocalFile()).filesystemFilePath();
}

// AppSettings' memory key: the absolute path, as the resume position's.
std::string memoryKey(const QUrl &url) {
  return url.isLocalFile() && !url.toLocalFile().isEmpty()
             ? QFileInfo(url.toLocalFile()).absoluteFilePath().toUtf8().toStdString()
             : std::string();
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

std::string PlayerController::activeAudioStream() const {
  const auto at = static_cast<std::size_t>(active_audio_track_);
  if (at < audio_tracks_.size())
    return audio_tracks_[at].stream;
  const int program = playingProgram();
  return (program > 0 ? "p:" + std::to_string(program) + ":" : std::string()) + ::wam::EditOptions{}.audio_stream;
}

int PlayerController::playingProgram() const {
  if (nativeRouteActive()) {
    const auto descriptor = native_->mediaDescriptor();
    return descriptor ? descriptor->program : 0;
  }
  if (!engineReady())
    return 0;
  const auto of = [this](const char *track) { return static_cast<int>(mpv_.intProperty(track).value_or(0)); };
  const int program = of("current-tracks/video/program-id");
  return program > 0 ? program : of("current-tracks/audio/program-id");
}

bool PlayerController::audioTrackSwitching() const {
  const auto *opening = std::get_if<MediaOpening>(&media_phase_);
  const auto *loaded = std::get_if<MediaLoaded>(&media_phase_);
  return (opening && opening->audio_switch) || (loaded && loaded->audio_switch);
}

void PlayerController::resetAudioTracksForMediaChange() {
  clearTrackSwitchPicture();
  const auto file = localFile(source_);
  // Read for every local file, whichever route ends up playing it: the
  // native ids are also what the per-file memory keeps.
  audio_list_->reset(file, native_ ? native_->audioTrackProbe() : nullptr);
  refreshAudioTracks();
}

QString PlayerController::mpvTrackField(std::int64_t row, const char *name) const {
  const QByteArray property = QByteArrayLiteral("track-list/") + QByteArray::number(row) + '/' + name;
  return mpv_.stringProperty(property.constData()).value_or(QString());
}

std::vector<PlayerController::MpvAudioTrack> PlayerController::mpvAudioTracks() const {
  std::vector<MpvAudioTrack> tracks;
  for (std::int64_t row = 0;; ++row) {
    const QString type = mpvTrackField(row, "type");
    if (type.isEmpty())
      return tracks;
    if (type != QLatin1String("audio"))
      continue;
    const std::int64_t aid = mpvTrackField(row, "id").toLongLong();
    if (aid <= 0)
      continue;
    const std::string place = "a:" + std::to_string(tracks.size());
    const std::string index = mpvTrackField(row, "ff-index").toStdString();
    tracks.push_back({row, aid, {index.empty() ? place : index,
                                 "i:" + mpvTrackField(row, "src-id").toStdString(), place}});
  }
}

int PlayerController::placeOf(const std::string &stream, const std::vector<MpvAudioTrack> &tracks) {
  const auto at = std::find_if(tracks.begin(), tracks.end(), [&](const MpvAudioTrack &track) {
    return std::find(track.names.begin(), track.names.end(), stream) != track.names.end();
  });
  return at == tracks.end() ? -1 : static_cast<int>(at - tracks.begin());
}

void PlayerController::selectHandedOverAudio() {
  if (!handed_over_audio_)
    return;
  const std::vector<MpvAudioTrack> tracks = mpvAudioTracks();
  if (tracks.empty())
    return;
  int at = placeOf(handed_over_audio_->stream, tracks);
  if (at < 0)
    at = std::min(handed_over_audio_->index, static_cast<int>(tracks.size()) - 1);
  if (const std::int64_t aid = tracks[static_cast<std::size_t>(at)].aid; aid != mpv_.currentTrackId("aid"))
    static_cast<void>(mpv_.setTrackSelection("aid", aid));
}

void PlayerController::refreshAudioTracks() {
  std::vector<AudioTrackEntry> next;
  int active = -1;
  int initial = -1;
  const auto languages = QLocale::system().uiLanguages();
  std::optional<std::pair<bool, int>> best;
  const auto consider = [&](int index, bool isDefault, const QString &language) {
    if (!initial_audio_choice_) return;
    const auto rank = std::pair{!isDefault, trackLanguageRank(language, languages)};
    if (!best || rank < *best) {
      best = rank;
      initial = index;
    }
  };
  const std::vector<AudioTrackInfo> &file = audio_list_->tracks();
  // The remembered track by its native id, or by its place where that is not
  // known: it may have been another engine's list.
  const auto remembered = [&] {
    const ::wam::FileMemory &memory = pending_memory_->memory;
    for (std::size_t i = 0; memory.audio_native_id != 0 && i < next.size(); ++i)
      if (next[i].nativeId == memory.audio_native_id)
        return static_cast<int>(i);
    return memory.audio_track;
  };
  if (source_.isEmpty()) {
    // nothing
  } else if (nativeRouteActive()) {
    const auto descriptor = native_->mediaDescriptor();
    const std::optional<media::MediaTrackId> selected =
        descriptor ? descriptor->selectedAudio : std::nullopt;
    for (std::size_t i = 0; i < file.size(); ++i) {
      const AudioTrackInfo &track = file[i];
      consider(static_cast<int>(i), track.defaultFlag, QString::fromStdString(track.language));
      next.push_back({audioTrackLabel(static_cast<int>(i), QString::fromStdString(track.language),
                                      QString::fromStdString(track.title),
                                      QString::fromStdString(track.codec), track.channels),
                      0, track.nativeId, track.stream, track.program,
                      captionLanguageFromTag(QString::fromStdString(track.language))});
      if (selected && *selected == track.nativeId)
        active = static_cast<int>(i);
    }
    // Native admission may already have rejected the default and selected a
    // playable alternative. Only break ties between equally flagged tracks.
    if (active >= 0 && initial >= 0 &&
        (file[initial].defaultFlag != file[active].defaultFlag ||
         trackLanguageRank(QString::fromStdString(file[initial].language), languages) >=
             trackLanguageRank(QString::fromStdString(file[active].language), languages)))
      initial = active;
    if (pending_memory_ && pending_memory_->audio && selected && !file.empty() && !loading()) {
      initial = remembered();
      pending_memory_->audio = false;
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
                        0, track.id, "a:0", 0,
                        captionLanguageFromTag(QString::fromStdString(track.language))});
        active = 0;
      }
    }
  } else if (engineReady() && !loading() && !mpv_.opening()) {
    // While loading, mpv may still hold the file being replaced.
    const std::vector<MpvAudioTrack> tracks = mpvAudioTracks();
    if (!tracks.empty()) {
      selectHandedOverAudio(); // It may have come too early the first time.
      handed_over_audio_.reset();
    }
    const std::int64_t playing = mpv_.currentTrackId("aid");
    for (const auto &[row, aid, names] : tracks) {
      const int ordinal = static_cast<int>(next.size());
      const auto field = [&](const char *name) { return mpvTrackField(row, name); };
      consider(ordinal, field("default") == QLatin1String("yes"), field("lang"));
      next.push_back({audioTrackLabel(ordinal, field("lang"), field("title"), field("codec"),
                                      field("demux-channel-count").toUInt()),
                      aid, 0, names.front(), 0, captionLanguageFromTag(field("lang"))});
      if (aid == playing)
        active = ordinal;
    }
    // The file reader's native ids ride along: its list can be shorter.
    for (const AudioTrackInfo &track : file)
      if (const int at = placeOf(track.stream, tracks); at >= 0)
        next[static_cast<std::size_t>(at)].nativeId = track.nativeId;
    // The remembered track, once mpv has listed the file's tracks.
    if (pending_memory_ && pending_memory_->audio && !tracks.empty()) {
      pending_memory_->audio = false;
      initial_audio_choice_ = false;
      const int wanted = remembered();
      if (wanted >= 0 && wanted < static_cast<int>(next.size()) && wanted != active &&
          mpv_.setTrackSelection("aid", next[static_cast<std::size_t>(wanted)].mpvAid))
        active = wanted;
    }
    // The native route refused the switched-to track and handed the file
    // to mpv. Without an index it was an output device's re-open.
    auto *loaded = std::get_if<MediaLoaded>(&media_phase_);
    if (loaded && loaded->audio_switch && !next.empty()) {
      const AudioSwitch wanted = *std::exchange(loaded->audio_switch, std::nullopt);
      clearTrackSwitchPicture();
      if (wanted.index >= 0 && active < 0)
        setLastNotice(QStringLiteral("Could not switch the audio track."));
      emit activeAudioTrackChanged();
    }
  }
  // The route may have changed: audio delay follows it.
  if (const bool available = audioDelayAvailable(); available != audio_delay_available_) {
    audio_delay_available_ = available;
    if (!available)
      audio_delay_ = 0.0;
    emit audioDelayChanged();
  }
  if (!nativeRouteActive())
    applyMpvAudioDelay();
  if (next != audio_tracks_) {
    audio_tracks_ = std::move(next);
    emit audioTracksChanged();
  }
  const bool choose = initial_audio_choice_ && !loading() && active >= 0 && initial >= 0;
  if (choose) initial_audio_choice_ = false;
  if (active != active_audio_track_) {
    active_audio_track_ = active;
    emit activeAudioTrackChanged();
  }
  if (choose && initial != active) selectAudioTrack(initial);
}

void PlayerController::selectAudioTrack(int index) {
  const auto done = [this] { emit activeAudioTrackChanged(); };
  if (!hasMedia() || index < 0 || index >= static_cast<int>(audio_tracks_.size()) ||
      index == active_audio_track_ || audioTrackSwitching())
    return done(); // re-syncs a menu item that flipped its own check mark
  initial_audio_choice_ = false;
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
  if (!reopenNative(index, entry.nativeId))
    setLastNotice(QStringLiteral("Could not switch to ") + entry.label + QLatin1Char('.'));
  done();
}

// The native pipeline admits one audio track (and one output device) per
// session: re-open this file where it is, in the state it is in. Same
// source, so subtitles, chapters, the A-B loop and the delays stay.
bool PlayerController::reopenNative(int index, std::uint64_t nativeId) {
  const AudioSwitch wanted{index, nativeId, position_, nativeIntendedPaused()};
  cancelScrollGesture();
  invalidateNativeSeekIntents();
  const double at = position_ > 0.0 ? exactNativeSeekTarget(position_) : 0.0;
  // The retiring display layer is removed before its successor can draw.
  // Cover that interval with the last admitted picture from this window.
  const auto capture = native_->captureVideoFrame(nullptr);
  const QImage picture = capture ? capture(nullptr) : QImage();
  if (!native_->open(source_, at, wanted.paused,
                     nativeId != 0 ? std::optional(nativeId) : std::nullopt))
    return false;
  // The new session starts paused whatever was asked of it: until it reports
  // that state, a seek or another re-open goes by the request, as in open().
  requested_paused_ = wanted.paused;
  if (!picture.isNull()) {
    const auto key = quint64(reinterpret_cast<quintptr>(this));
    SubtitleBitmapStore::instance().publish(key, picture);
    track_switch_picture_ = SubtitleBitmapProvider::urlFor(key, ++track_switch_serial_);
    emit trackSwitchPictureChanged();
  }
  setMediaPhase(MediaOpening{source_, wanted});
  return true;
}

void PlayerController::clearTrackSwitchPicture() {
  if (track_switch_picture_.isEmpty()) return;
  SubtitleBitmapStore::instance().forget(quint64(reinterpret_cast<quintptr>(this)));
  track_switch_picture_.clear();
  emit trackSwitchPictureChanged();
}

void PlayerController::setAudioOutput(const QString &mpvDevice, std::uint32_t nativeDevice) {
  mpv_audio_device_ = mpvDevice;
  native_output_ = {nativeDevice, mpvDevice != QLatin1String("auto")};
  if (engineReady())
    static_cast<void>(mpv_.setPlaybackProperty("audio-device", mpvDevice.toUtf8().constData()));
  if (nativeRouteActive() && hasMedia() && !loading() && !audioTrackSwitching() &&
      native_->sessionOutput() != native_output_ &&
      !reopenNative(active_audio_track_, audioTrackNativeId(active_audio_track_)))
    setLastNotice(QStringLiteral("The new output device applies from the next file."));
}

// The re-open landed natively: did the session take the track?
void PlayerController::finishNativeAudioSwitch() {
  auto *loaded = std::get_if<MediaLoaded>(&media_phase_);
  if (!loaded || !loaded->audio_switch || !nativeRouteActive())
    return; // not ours, or mpv got the file (refreshAudioTracks finishes it)
  const AudioSwitch wanted = *std::exchange(loaded->audio_switch, std::nullopt);
  const auto descriptor = native_->mediaDescriptor();
  const bool taken = wanted.nativeId == 0 || (descriptor && descriptor->selectedAudio &&
                                              *descriptor->selectedAudio == wanted.nativeId);
  if (!taken) {
    const QString label = wanted.index >= 0 && wanted.index < static_cast<int>(audio_tracks_.size())
                              ? audio_tracks_[static_cast<std::size_t>(wanted.index)].label
                              : QStringLiteral("that audio track");
    setLastNotice(QStringLiteral("Could not switch to ") + label +
                  QStringLiteral(": the native engine kept its own track."));
  }
  emit activeAudioTrackChanged();
}

} // namespace wam::qt

namespace wam::qt {

std::optional<std::uint64_t> PlayerController::beginMemoryRestore(const QUrl &source) {
  initial_audio_choice_ = true;
  const auto previous = std::exchange(pending_memory_, std::nullopt);
  const std::optional<::wam::FileMemory> memory =
      settings_ ? settings_->fileMemory(source) : std::nullopt;
  if (!memory)
    return std::nullopt;
  pending_memory_ = PendingMemory{memoryKey(source), *memory, memory->audio_track >= 0,
                                  memory->subtitle != ::wam::FileMemory::Subtitle::Unset};
  if (source == source_) {
    // The file that is open keeps its subtitle list and choice: only what its
    // last open has not put back yet is still to be restored.
    pending_memory_->subtitle = previous && previous->subtitle;
    pending_memory_->closed_captions = previous && previous->closed_captions;
  }
  // Before the open: the speed decides which route may take the file.
  if (settings_->rememberVolume() && memory->volume >= 0)
    applyVolume(memory->volume / 100.0);
  if (settings_->rememberSpeed() && memory->speed > 0.0)
    setRate(memory->speed);
  if (memory->audio_track >= 0 && memory->audio_native_id != 0)
    return memory->audio_native_id;
  return std::nullopt;
}

void PlayerController::restoreRememberedDelay() {
  if (pending_memory_ && !source_.isEmpty() && pending_memory_->key == memoryKey(source_))
    setSubtitleDelay(pending_memory_->memory.subtitle_delay);
}

void PlayerController::restoreRememberedLoop() {
  loop_restored_ = false;
  if (!pending_memory_ || source_.isEmpty() || pending_memory_->key != memoryKey(source_))
    return;
  const ::wam::FileMemory &memory = pending_memory_->memory;
  // Uncut: the length is not known yet, and a loop that ends past it wraps at
  // the end of the file (loopWrapsAtEnd).
  if (const auto loop = transport::fitLoop(memory.loop_start, memory.loop_end, 0.0)) {
    ab_loop_ = *loop;
    applyMpvRepeat();
    emit abLoopChanged();
    loop_restored_ = true;
  }
}

void PlayerController::restoreRememberedTransform() {
  if (!settings_ || !settings_->rememberRotation() || !pending_memory_ ||
      source_.isEmpty() || pending_memory_->key != memoryKey(source_))
    return resetVideoTransform();
  const ::wam::FileMemory &memory = pending_memory_->memory;
  setVideoTransform(memory.rotation, memory.flip_horizontal, memory.flip_vertical);
}

std::filesystem::path PlayerController::rememberedSubtitleFile() const {
  if (!pending_memory_ || !pending_memory_->subtitle ||
      pending_memory_->memory.subtitle != ::wam::FileMemory::Subtitle::File ||
      pending_memory_->key != memoryKey(source_))
    return {};
  return std::filesystem::path(pending_memory_->key).parent_path() /
         pending_memory_->memory.subtitle_file;
}

void PlayerController::restoreRememberedSubtitle() {
  if (!pending_memory_ || !pending_memory_->subtitle || !subtitles_ ||
      pending_memory_->key != memoryKey(source_))
    return;
  const std::filesystem::path file = rememberedSubtitleFile();
  pending_memory_->subtitle = false;
  const ::wam::FileMemory &memory = pending_memory_->memory;
  using Kind = ::wam::FileMemory::Subtitle;
  if (memory.subtitle == Kind::Off) {
    selectSubtitleTrack(SubtitleSources::kOffId);
    return;
  }
  if (memory.subtitle == Kind::ClosedCaptions) {
    // Listed only once the stream has carried one: updateSubtitleForPosition
    // selects them then, unless another choice is made first.
    pending_memory_->closed_captions = true;
    updateSubtitleForPosition();
    return;
  }
  int embedded = 0;
  for (const SubtitleSources::Source &candidate : subtitles_->sources()) {
    const bool match =
        memory.subtitle == Kind::Embedded
            ? candidate.origin == SubtitleSources::Origin::Embedded &&
                  embedded++ == memory.subtitle_index
            : candidate.origin == SubtitleSources::Origin::External &&
                  candidate.filePath == file;
    if (match) {
      const int replaced = subtitles_->activeId();
      if (memory.subtitle == Kind::File && candidate.id == replaced)
        return;
      selectSubtitleTrack(candidate.id);
      if (memory.subtitle == Kind::File)
        replaced_subtitle_ = replaced; // Back to the default if it cannot be read.
      return;
    }
  }
  // Gone (the sidecar was deleted, the file was re-muxed): the file's own
  // default stands, and the next change is what gets remembered.
  noteFileMemoryChange();
}

::wam::FileMemory PlayerController::fileMemory() const {
  ::wam::FileMemory memory;
  memory.audio_track = active_audio_track_;
  memory.audio_native_id = audioTrackNativeId(active_audio_track_);
  int active = activeSubtitleTrack();
  // A translation that was only shown is gone next time; what it was made from
  // is not.
  bool translated = false;
  for (const Translation &made : translations_)
    if (active != SubtitleSources::kOffId && subtitles_->idForGenerated(made.key) == active) {
      active = subtitles_->remap(made.from);
      translated = true;
    }
  if (pending_memory_ && pending_memory_->closed_captions) {
    memory.subtitle = ::wam::FileMemory::Subtitle::ClosedCaptions;
  } else if (active == SubtitleSources::kOffId) {
    // Nobody turned the subtitles off when a translation's original is gone.
    memory.subtitle = translated ? ::wam::FileMemory::Subtitle::Unset : ::wam::FileMemory::Subtitle::Off;
  } else if (subtitles_) {
    int embedded = 0;
    for (const SubtitleSources::Source &candidate : subtitles_->sources()) {
      const bool isEmbedded = candidate.origin == SubtitleSources::Origin::Embedded;
      if (candidate.id == active) {
        if (candidate.closedCaptions) {
          memory.subtitle = ::wam::FileMemory::Subtitle::ClosedCaptions;
        } else if (isEmbedded) {
          memory.subtitle = ::wam::FileMemory::Subtitle::Embedded;
          memory.subtitle_index = embedded;
        } else if (!candidate.filePath.empty()) {  // A sidecar next time.
          memory.subtitle = ::wam::FileMemory::Subtitle::File;
          const auto folder = std::filesystem::path(memoryKey(source_)).parent_path();
          memory.subtitle_file = (candidate.filePath.parent_path() == folder
                                      ? candidate.filePath.filename() : candidate.filePath).generic_string();
        }
        break;
      }
      embedded += isEmbedded ? 1 : 0;
    }
  }
  memory.subtitle_delay = subtitle_delay_;
  if (ab_loop_.active()) {
    memory.loop_start = ab_loop_.a;
    memory.loop_end = ab_loop_.b;
  }
  memory.volume = static_cast<int>(std::lround(volume_ * 100.0));
  memory.speed = rate_;
  memory.rotation = video_rotation_;
  memory.flip_horizontal = video_flip_h_;
  memory.flip_vertical = video_flip_v_;
  return ::wam::StateStore::clamped(memory);
}

void PlayerController::noteFileMemoryChange() {
  // Not while a file is opening or re-opening (its lists are being rebuilt),
  // and not while a remembered choice still waits to be put back: the
  // default it would otherwise record is exactly what restoring replaces.
  // A pending memory for a DIFFERENT file is the next open restoring its
  // volume/speed while source_ still names this one: never file it here.
  if (!hasMedia() || loading() || audioTrackSwitching() || reading_subtitles_ ||
      !source_.isLocalFile() ||
      (pending_memory_ && (pending_memory_->key != memoryKey(source_) ||
                           pending_memory_->audio || pending_memory_->subtitle)))
    return;
  emit fileMemoryChanged();
}

} // namespace wam::qt

namespace wam::qt {

bool PlayerController::audioDelayAvailable() const {
  return hasMedia() && !loading() && !nativeRouteActive() && engineReady();
}

void PlayerController::setAudioDelay(double seconds) {
  const double value =
      audioDelayAvailable()
          ? std::clamp(transport::clampSubtitleDelay(seconds), -kMaximumAudioDelay, kMaximumAudioDelay)
          : 0.0;
  if (value == audio_delay_)
    return;
  audio_delay_ = value;
  applyMpvAudioDelay();
  emit audioDelayChanged();
}

void PlayerController::applyMpvAudioDelay() {
  if (nativeRouteActive() || !engineReady())
    return;
  double value = audio_delay_;
  mpv_.setPropertyAsync("audio-delay", MPV_FORMAT_DOUBLE, &value);
}

} // namespace wam::qt
