// Audio track selection (player_controller.hpp, audio_tracks.hpp).
#include "player_controller.hpp"

#include "app_settings.hpp"
#include "file_inventory.hpp"
#include "subtitle_bitmap_provider.hpp"
#include "transport_math.hpp"

#include <QFileInfo>
#include <QLocale>
#include <utility>

#include <QVariantMap>

#include <algorithm>
#include <cmath>
#include <tuple>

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

// AppSettings' memory key: the absolute path, as the resume position's.
std::string memoryKey(const QUrl &url) {
  return url.isLocalFile() && !url.toLocalFile().isEmpty()
             ? QFileInfo(url.toLocalFile()).absoluteFilePath().toUtf8().toStdString()
             : std::string();
}

// A track by its number. Its place counts where the number is not known: an
// older WAM wrote that, or another file did.
int indexOf(const std::vector<AudioTrackInfo> &tracks, std::uint64_t number, int place) {
  for (std::size_t i = 0; number != 0 && i < tracks.size(); ++i)
    if (tracks[i].number == number)
      return static_cast<int>(i);
  return place < static_cast<int>(tracks.size()) ? place : -1;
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

std::uint64_t PlayerController::audioTrackNumber(int index) const {
  return index >= 0 && index < static_cast<int>(audio_tracks_.size())
             ? audio_tracks_[static_cast<std::size_t>(index)].number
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

// The flat sub-property idiom, not MPV_FORMAT_NODE: a node read would need
// mpv_free_node_contents, which is not in the resolved symbol table, and
// leaking the whole track list on every file open to avoid one loop is not
// a trade worth making.
std::vector<PlayerController::MpvTrack> PlayerController::mpvTracks() const {
  std::vector<MpvTrack> tracks;
  bool numbered = true;
  for (std::int64_t row = 0;; ++row) {
    const auto field = [&](const char *name) {
      const QByteArray property = QByteArrayLiteral("track-list/") + QByteArray::number(row) + '/' + name;
      return mpv_.stringProperty(property.constData()).value_or(QString());
    };
    const auto yes = [&](const char *name) { return field(name) == QLatin1String("yes"); };
    MpvTrack track;
    track.type = field("type");
    if (track.type.isEmpty())
      break;
    track.id = field("id").toLongLong();
    if (track.id <= 0)
      continue;
    track.language = field("lang");
    track.title = field("title");
    track.codec = field("codec");
    track.channels = field("demux-channel-count").toUInt();
    track.defaultFlag = yes("default");
    track.forcedFlag = yes("forced");
    track.external = yes("external");
    if (track.external) {
      track.file = field("external-filename").toStdString();
    } else {
      bool known = false;
      if (const auto index = field("ff-index").toLongLong(&known); known && index >= 0)
        track.index = index;
      track.number = field("src-id").toULongLong();
      if (track.number == 0 && (track.type == QLatin1String("audio") ||
                                (track.type == QLatin1String("video") && !yes("albumart"))))
        numbered = false;
    }
    tracks.push_back(std::move(track));
  }
  // LibavformatCursor::trackNumber's rule: a container that counts from 0, or
  // not at all, has no numbers of its own. Cover art never has one, nor have the
  // closed captions that mpv lists when it meets the first.
  if (!numbered)
    for (MpvTrack &track : tracks)
      track.number = track.index ? static_cast<std::uint64_t>(*track.index) + 1U : 0U;
  return tracks;
}

std::pair<std::vector<AudioTrackInfo>, std::vector<std::int64_t>> PlayerController::mpvAudio() const {
  std::vector<AudioTrackInfo> tracks;
  std::vector<std::int64_t> aids;
  for (const MpvTrack &track : mpvTracks()) {
    if (track.type != QLatin1String("audio"))
      continue;
    tracks.push_back({track.number,
                      track.index ? std::to_string(*track.index) : "a:" + std::to_string(tracks.size()),
                      0, track.language.toStdString(), track.title.toStdString(),
                      track.codec.toStdString(), track.channels, track.defaultFlag});
    aids.push_back(track.id);
  }
  return {std::move(tracks), std::move(aids)};
}

void PlayerController::selectHandedOverAudio() {
  if (!handed_over_audio_)
    return;
  const auto [tracks, aids] = mpvAudio();
  if (tracks.empty())
    return;
  int at = indexOf(tracks, handed_over_audio_->number, handed_over_audio_->index);
  if (at < 0)
    at = static_cast<int>(tracks.size()) - 1;
  if (const std::int64_t aid = aids[static_cast<std::size_t>(at)]; aid != mpv_.currentTrackId("aid"))
    static_cast<void>(mpv_.setTrackSelection("aid", aid));
}

void PlayerController::refreshAudioTracks() {
  const bool native = nativeRouteActive();
  std::vector<AudioTrackInfo> tracks;
  std::vector<std::int64_t> aids;  // mpv's own numbers for them
  std::optional<std::uint64_t> playing;
  int active = -1;
  if (source_.isEmpty()) {
    // nothing
  } else if (native) {
    const auto descriptor = native_->mediaDescriptor();
    if (descriptor && descriptor->selectedAudio)
      playing = *descriptor->selectedAudio;
    if (inventory_->tracks())
      tracks = inventory_->tracks()->audio;
    // The reader saw nothing it knows (or has not finished): the session's
    // own track is the one there is.
    if (tracks.empty() && playing)
      for (const auto &track : descriptor->tracks)
        if (track.id == *playing && track.audio)
          tracks.push_back({track.id, "a:0", 0, track.language, track.label, descriptorCodec(track.codec),
                            static_cast<unsigned>(track.audio->channels), false});
  } else if (engineReady() && !loading() && !mpv_.opening()) {
    // While loading, mpv may still hold the file being replaced.
    std::tie(tracks, aids) = mpvAudio();
    if (const auto at = std::find(aids.begin(), aids.end(), mpv_.currentTrackId("aid")); at != aids.end())
      active = static_cast<int>(at - aids.begin());
  }
  if (playing)
    active = indexOf(tracks, *playing, -1);

  // What a file begins with: of its default tracks, or of all if it has none, the
  // one in the best of the user's languages. But an engine that passed over the
  // default ones had to, and equal ones change nothing.
  int initial = active;
  if (initial_audio_choice_ && active >= 0) {
    const auto languages = QLocale::system().uiLanguages();
    const auto rank = [&](const AudioTrackInfo &track) {
      return std::pair{!track.defaultFlag,
                       trackLanguageRank(QString::fromStdString(track.language), languages)};
    };
    const AudioTrackInfo &played = tracks[static_cast<std::size_t>(active)];
    const auto best = std::min_element(tracks.begin(), tracks.end(), [&](const auto &a, const auto &b) {
      return rank(a) < rank(b);
    });
    if (best->defaultFlag == played.defaultFlag && rank(*best) < rank(played))
      initial = static_cast<int>(best - tracks.begin());
  }
  bool restored = false;
  if (pending_memory_ && pending_memory_->audio && !tracks.empty() && !loading() && (!native || playing)) {
    pending_memory_->audio = false;
    if (const int wanted = indexOf(tracks, pending_memory_->memory.audio_number, pending_memory_->memory.audio_track);
        wanted >= 0) {
      initial = wanted;
      restored = true;
    }
  }
  // The native route refused the switched-to track and handed the file to mpv.
  // Without an index it was an output device's re-open.
  if (auto *loaded = std::get_if<MediaLoaded>(&media_phase_);
      !native && !tracks.empty() && loaded && loaded->audio_switch) {
    const AudioSwitch wanted = *std::exchange(loaded->audio_switch, std::nullopt);
    clearTrackSwitchPicture();
    if (wanted.index >= 0 && active < 0)
      setLastNotice(QStringLiteral("Could not switch the audio track."));
    emit activeAudioTrackChanged();
  }
  // The route may have changed: audio delay follows it.
  if (const bool available = audioDelayAvailable(); available != audio_delay_available_) {
    audio_delay_available_ = available;
    if (!available)
      audio_delay_ = 0.0;
    emit audioDelayChanged();
  }
  if (!native)
    applyMpvAudioDelay();
  std::vector<AudioTrackEntry> next;
  for (std::size_t i = 0; i < tracks.size(); ++i) {
    const AudioTrackInfo &track = tracks[i];
    const QString language = QString::fromStdString(track.language);
    next.push_back({audioTrackLabel(static_cast<int>(i), language, QString::fromStdString(track.title),
                                    QString::fromStdString(track.codec), track.channels),
                    track.number, track.stream, track.program, native ? 0 : aids[i], captionLanguageFromTag(language)});
  }
  if (next != audio_tracks_) {
    audio_tracks_ = std::move(next);
    emit audioTracksChanged();
  }
  const bool choose = initial_audio_choice_ && !loading() && initial >= 0 && (active >= 0 || restored);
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
    if (entry.aid > 0 && mpv_.setTrackSelection("aid", entry.aid))
      active_audio_track_ = index;
    else
      setLastNotice(QStringLiteral("Could not switch to ") + entry.label + QLatin1Char('.'));
    return done();
  }
  if (!reopenNative(index, entry.number))
    setLastNotice(QStringLiteral("Could not switch to ") + entry.label + QLatin1Char('.'));
  done();
}

// The native pipeline admits one audio track (and one output device) per
// session: re-open this file where it is, in the state it is in. Same
// source, so subtitles, chapters, the A-B loop and the delays stay.
bool PlayerController::reopenNative(int index, std::uint64_t number) {
  const AudioSwitch wanted{index, number, position_, nativeIntendedPaused()};
  cancelScrollGesture();
  invalidateNativeSeekIntents();
  const double at = position_ > 0.0 ? exactNativeSeekTarget(position_) : 0.0;
  // The retiring display layer is removed before its successor can draw.
  // Cover that interval with the last admitted picture from this window.
  const auto capture = native_->captureVideoFrame(nullptr);
  const QImage picture = capture ? capture(nullptr) : QImage();
  if (!native_->open(source_, at, wanted.paused,
                     number != 0 ? std::optional(number) : std::nullopt))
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
      !reopenNative(active_audio_track_, audioTrackNumber(active_audio_track_)))
    setLastNotice(QStringLiteral("The new output device applies from the next file."));
}

// The re-open landed natively: did the session take the track?
void PlayerController::finishNativeAudioSwitch() {
  auto *loaded = std::get_if<MediaLoaded>(&media_phase_);
  if (!loaded || !loaded->audio_switch || !nativeRouteActive())
    return; // not ours, or mpv got the file (refreshAudioTracks finishes it)
  const AudioSwitch wanted = *std::exchange(loaded->audio_switch, std::nullopt);
  const auto descriptor = native_->mediaDescriptor();
  const bool taken = wanted.number == 0 || (descriptor && descriptor->selectedAudio &&
                                            *descriptor->selectedAudio == wanted.number);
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
  if (memory->audio_track >= 0 && memory->audio_number != 0)
    return memory->audio_number;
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
  // As an audio track: by the number, or else by the place.
  int place = 0;
  int match = SubtitleSources::kOffId;
  for (const SubtitleSources::Source &candidate : subtitles_->sources()) {
    if (memory.subtitle == Kind::File) {
      if (candidate.origin == SubtitleSources::Origin::External && candidate.filePath == file) {
        match = candidate.id;
        break;
      }
    } else if (candidate.origin == SubtitleSources::Origin::Embedded) {
      if (place++ == memory.subtitle_index)
        match = candidate.id;
      if (memory.subtitle_number != 0 && candidate.number == memory.subtitle_number) {
        match = candidate.id;
        break;
      }
    }
  }
  if (match != SubtitleSources::kOffId) {
    const int replaced = subtitles_->activeId();
    if (memory.subtitle == Kind::File && match == replaced)
      return;
    selectSubtitleTrack(match);
    if (memory.subtitle == Kind::File)
      replaced_subtitle_ = replaced; // Back to the default if it cannot be read.
    return;
  }
  // Gone (the sidecar was deleted, the file was re-muxed): the file's own
  // default stands, and the next change is what gets remembered.
  noteFileMemoryChange();
}

::wam::FileMemory PlayerController::fileMemory() const {
  ::wam::FileMemory memory;
  memory.audio_track = active_audio_track_;
  memory.audio_number = audioTrackNumber(active_audio_track_);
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
          memory.subtitle_number = candidate.number;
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
  if (!hasMedia() || loading() || audioTrackSwitching() || awaiting_tracks_ ||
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
