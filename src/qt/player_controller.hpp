#pragma once

#include "caption_service.hpp"
#include "file_work.hpp"
#include "media/subtitle_text.hpp"
#include "media/native_display_geometry.hpp"
#include "job_records.hpp"
#include "jobs.hpp"
#include "mpv_engine.hpp"
#include "native_engine.hpp"
#include "media/live_caption_feed.hpp"
#include "playback_policy.hpp"
#include "scroll_gesture.hpp"
#include "state_store.hpp"
#include "transport_math.hpp"

#include <QObject>
#include <QPointer>
#include <QSize>
#include <QSizeF>
#include "subtitle_sources.hpp"

#include <QString>
#include <QUrl>
#include <QVariantList>

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <variant>
#include <vector>

class QTimer;
struct mpv_event_end_file;

namespace wam::qt {

class AppSettings;
class MpvVideoItem;
class NativePlaybackOwner;
class PlayerCore;
#if defined(WAM_NATIVE_BENCHMARK_TELEMETRY) || defined(WAM_QT_TEST_SEAMS)
class PlayerControllerTestAccess;
class PlayerCoreTestAccess;
#endif
class ChapterList;
class AudioTrackList;

} // namespace wam::qt

namespace wam::playback::mpv {
class MpvRuntime;
}

namespace wam::media::native_playback {
struct CommitReady;
struct PreviewFailed;
struct PreviewPresented;
} // namespace wam::media::native_playback

namespace wam::qt {

// Latest snapshot mailbox: at most one queued notification and one pending
// snapshot, irrespective of backend speed. Its lifetime is independent of UI.
class CaptionLiveBridge final : public QObject {
  Q_OBJECT
public:
  struct Snapshot {
    std::shared_ptr<const std::vector<media::subtitles::Cue>> cues;
    bool committed = false;
    // What the track is called, the language it is in and where it is saved.
    QString label;
    QString language;
    std::filesystem::path path;
  };
  std::mutex mutex;
  std::shared_ptr<const Snapshot> latest;
  std::atomic<bool> queued{false};
  // GUI thread only: the generated track (by this key) was auto-selected once,
  // and the committed SRT replaced the live cues.
  quint64 key = 0;
  bool selected = false;
  bool committed = false;
  void publish(Snapshot value) {
    auto next = std::make_shared<const Snapshot>(std::move(value));
    { std::lock_guard lock(mutex); latest = std::move(next); }
    if (!queued.exchange(true)) emit available();
  }
signals:
  void available();
};

// QML-facing playback state and commands. All regular libmpv client calls are
// made on this object's (GUI) thread; video rendering remains isolated on Qt
// Quick's render thread in MpvVideoItem.
class PlayerController final : public QObject,
                               private NativeEngineHost,
                               private MpvEngineHost {
  Q_OBJECT

  Q_PROPERTY(bool available READ available NOTIFY availableChanged)
  Q_PROPERTY(bool hasMedia READ hasMedia NOTIFY hasMediaChanged)
  Q_PROPERTY(bool loading READ loading NOTIFY loadingChanged)
  Q_PROPERTY(QUrl source READ source WRITE setSource NOTIFY sourceChanged)
  Q_PROPERTY(QString mediaTitle READ mediaTitle NOTIFY mediaTitleChanged)
  Q_PROPERTY(bool playing READ playing NOTIFY playingChanged)
  Q_PROPERTY(bool paused READ paused NOTIFY pausedChanged)
  Q_PROPERTY(double position READ position WRITE seekTo NOTIFY positionChanged)
  Q_PROPERTY(double duration READ duration NOTIFY durationChanged)
  // The current video's facts, as stated by whichever engine actually
  // demuxed the container: the native route's Prepared event or mpv's
  // dwidth/dheight and video-params/gamma on the compatibility route. They are
  // the only source of video size and HDR in the app; AVFoundation cannot
  // demux Matroska, WebM or MPEG-TS, so no AVURLAsset probe can stand in.
  //
  // videoDisplaySize is the on-screen rectangle in square pixels (pixel
  // aspect, clean aperture and rotation applied), not the coded size. An
  // empty QSize means "not known": audio-only media, no media, or an open
  // that has not stated it yet. videoHdr is true for a PQ or HLG transfer.
  Q_PROPERTY(QSizeF videoDisplaySize READ videoDisplaySize NOTIFY
                 videoDisplaySizeChanged)
  Q_PROPERTY(bool videoHdr READ videoHdr NOTIFY videoDisplaySizeChanged)
  // Normalized level where 1.0 is 100%. The range runs to maximumVolume
  // below: above unity this is VLC-style amplification, which can clip by
  // design (the native gain stage saturates each sample to [-1, 1]; mpv is
  // given volume-max 400).
  Q_PROPERTY(double volume READ volume WRITE setVolume NOTIFY volumeChanged)
  Q_PROPERTY(bool muted READ muted WRITE setMuted NOTIFY mutedChanged)
  Q_PROPERTY(double rate READ rate WRITE setRate NOTIFY rateChanged)
  Q_PROPERTY(bool captionsVisible READ captionsVisible WRITE setCaptionsVisible
                 NOTIFY captionsVisibleChanged)
  // "Prefer closed captions and SDH" (System Settings > Accessibility >
  // Captions), bound by the window from appHost. When the file asserts no
  // default track, the open turns on one in the user's language, labelled
  // SDH / CC / for the hard of hearing if there is one
  // (SubtitleSources::accessiblePreferredId).
  Q_PROPERTY(bool preferAccessibleCaptions MEMBER prefer_accessible_captions_)
  // The one line of subtitle text that should be on screen right now, or an
  // empty string. Both engines feed this: the native route from cues this
  // process read out of the container, the compatibility route from mpv's
  // `sub-text` property (mpv keeps decoding and timing subtitles with its own
  // rendering switched off, which is what lets one overlay serve both).
  Q_PROPERTY(QString subtitleText READ subtitleText NOTIFY subtitleTextChanged)
  // The bitmap subtitle overlay (PGS, VobSub). `subtitleBitmapSource` is an
  // image:// URL resolved by SubtitleBitmapProvider; `subtitleBitmapRect` is
  // normalised 0..1 against the SUBTITLE CANVAS the track declares, which is
  // not necessarily the video's coded size, so the overlay maps it onto the
  // video rectangle itself. The three always change together and share a
  // signal.
  Q_PROPERTY(QString subtitleBitmapSource READ subtitleBitmapSource NOTIFY
                 subtitleBitmapChanged)
  // Four scalars rather than one QRectF, for the same reason the crop
  // rectangle is four: QML binds them individually and one signal covers the
  // whole change.
  Q_PROPERTY(double subtitleBitmapX READ subtitleBitmapX NOTIFY
                 subtitleBitmapChanged)
  Q_PROPERTY(double subtitleBitmapY READ subtitleBitmapY NOTIFY
                 subtitleBitmapChanged)
  Q_PROPERTY(double subtitleBitmapWidth READ subtitleBitmapWidth NOTIFY
                 subtitleBitmapChanged)
  Q_PROPERTY(double subtitleBitmapHeight READ subtitleBitmapHeight NOTIFY
                 subtitleBitmapChanged)
  Q_PROPERTY(bool subtitleBitmapVisible READ subtitleBitmapVisible NOTIFY
                 subtitleBitmapChanged)
  // Every selectable subtitle SOURCE for the current media, in menu order:
  // embedded text tracks, then generated captions, then loaded files. Each
  // entry is {id, label, language, origin, isDefault, isForced}; `id` is what
  // selectSubtitleTrack() takes and what activeSubtitleTrack reports.
  Q_PROPERTY(QVariantList subtitleTracks READ subtitleTracks NOTIFY
                 subtitleTracksChanged)
  // The selected source's id, or -1 for Off.
  Q_PROPERTY(int activeSubtitleTrack READ activeSubtitleTrack NOTIFY
                 activeSubtitleTrackChanged)
  // True from the first admitted wheel delta until the gesture settles. The
  // transport's own wheel block stands down while it is true, so a sweep that
  // started over the picture is not killed by the chrome revealing itself
  // under the pointer half way through.
  Q_PROPERTY(bool scrollGestureActive READ scrollGestureActive NOTIFY
                 scrollGestureActiveChanged)
  Q_PROPERTY(double trimIn READ trimIn WRITE setTrimIn NOTIFY trimInChanged)
  Q_PROPERTY(double trimOut READ trimOut WRITE setTrimOut NOTIFY trimOutChanged)
  // Retiming applied to the *exported* file, deliberately independent of the
  // viewing rate above: watching at 2x is a way to review, not an instruction
  // to ship a 2x cut. Both of these belong to the export, are reset per media
  // (see resetTimeline), and are not persisted.
  Q_PROPERTY(double exportSpeed READ exportSpeed WRITE setExportSpeed NOTIFY
                 exportSpeedChanged)
  Q_PROPERTY(bool exportPreservePitch READ exportPreservePitch WRITE
                 setExportPreservePitch NOTIFY exportPreservePitchChanged)
  // ::wam::ExportFormat as an int, because that is the whole of what a QML
  // enum round-trip can carry without registering the C++ type.
  Q_PROPERTY(int exportFormat READ exportFormat WRITE setExportFormat NOTIFY
                 exportFormatChanged)
  // Whether an export of an HDR source stays HDR. Only HEVC can: see
  // ::wam::EditOptions::keep_hdr.
  Q_PROPERTY(bool exportKeepHdr READ exportKeepHdr WRITE setExportKeepHdr
                 NOTIFY exportKeepHdrChanged)
  // True only when the CHOSEN format can be produced without re-encoding,
  // i.e. MKV at 1x with no crop. Drives the sheet's "fast copy" note.
  Q_PROPERTY(bool exportStreamCopies READ exportStreamCopies NOTIFY
                 exportStreamCopiesChanged)
  // Why the chosen format cannot take this picture, and which one can; empty
  // when it can.
  Q_PROPERTY(QString exportObstacle READ exportObstacle NOTIFY exportObstacleChanged)
  // The crop rectangle in normalized source coordinates. Four scalars rather
  // than one QRectF: QML binds them individually anyway, and this keeps the
  // change notifications as coarse as the edit actually is (one signal for
  // the whole rectangle).
  Q_PROPERTY(double cropX READ cropX NOTIFY cropChanged)
  Q_PROPERTY(double cropY READ cropY NOTIFY cropChanged)
  Q_PROPERTY(double cropWidth READ cropWidth NOTIFY cropChanged)
  Q_PROPERTY(double cropHeight READ cropHeight NOTIFY cropChanged)
  Q_PROPERTY(bool cropActive READ cropActive NOTIFY cropChanged)
  Q_PROPERTY(bool exporting READ exporting NOTIFY exportingChanged)
  Q_PROPERTY(QString exportStatus READ exportStatus NOTIFY exportStatusChanged)
  Q_PROPERTY(bool captioning READ captioning NOTIFY captioningChanged)
  Q_PROPERTY(
      QString captionStatus READ captionStatus NOTIFY captionStatusChanged)
  // The language spoken in the audio track that plays, as a code from
  // captionLanguages: the one chosen for it, else the track's own tag. Empty:
  // the captioner listens, and detectedCaptionLanguage is what it heard.
  Q_PROPERTY(QString captionLanguage READ captionLanguage WRITE setCaptionLanguage
                 NOTIFY captionLanguageChanged)
  Q_PROPERTY(QString detectedCaptionLanguage READ detectedCaptionLanguage
                 NOTIFY captionLanguageChanged)
  Q_PROPERTY(QVariantList captionLanguages READ captionLanguages CONSTANT)
  // What captions of that speech can be translated into ("" first: not at all),
  // the remembered choice where it is one of them, and why there are so few.
  Q_PROPERTY(QVariantList captionTranslations READ captionTranslations NOTIFY captionLanguageChanged)
  Q_PROPERTY(QString captionTranslation READ captionTranslation NOTIFY captionLanguageChanged)
  Q_PROPERTY(QString captionTranslationNote READ captionTranslationNote NOTIFY captionLanguageChanged)
  // Subtitles > Translate To: the languages, and why the track that is shown
  // cannot be translated ("" when it can).
  Q_PROPERTY(QVariantList translationLanguages READ translationLanguages CONSTANT)
  Q_PROPERTY(QString translationObstacle READ translationObstacle NOTIFY translationObstacleChanged)
  Q_PROPERTY(bool translatingSubtitles READ translatingSubtitles NOTIFY captioningChanged)
  Q_PROPERTY(QString lastError READ lastError NOTIFY lastErrorChanged)
  // The name of the file lastError kept from opening; empty for any other
  // error. The player no longer holds that file by the time it is shown.
  Q_PROPERTY(QString lastErrorFile READ lastErrorFile NOTIFY lastErrorChanged)
  // Informational playback notices (e.g. "using compatibility playback")
  // that never interrupt the user with a modal surface. Distinct from
  // lastError, which QML still presents as a blocking dialog for genuine
  // failures where playback did not continue.
  Q_PROPERTY(QString lastNotice READ lastNotice NOTIFY lastNoticeChanged)
  // What the notice offers to do about it, by the name Main.qml's
  // noticeActions knows it under ("startOver", "chooseSubtitle",
  // "showScreenshot"); empty for most notices.
  Q_PROPERTY(QString lastNoticeAction READ lastNoticeAction NOTIFY lastNoticeChanged)
  // The current media's chapters, [{start (seconds), title}], ascending, from
  // whichever route plays it (see ChapterList), and the index of the one the
  // playhead is in (-1 before the first chapter or with none).
  Q_PROPERTY(QVariantList chapters READ chapters NOTIFY chaptersChanged)
  Q_PROPERTY(int currentChapter READ currentChapter NOTIFY currentChapterChanged)
  // The A-B loop, in seconds; -1 while unset. Remembered per file, so a media
  // change puts back the new file's. See transport::abLoopShouldWrap for when
  // it wraps.
  Q_PROPERTY(double loopStart READ loopStart NOTIFY abLoopChanged)
  Q_PROPERTY(double loopEnd READ loopEnd NOTIFY abLoopChanged)
  // Seconds the subtitles are shifted by (positive: later), clamped to
  // +-transport::kMaximumSubtitleDelaySeconds. Per window, reset on every
  // media change. Native route: applied to the controller's own cue lookup;
  // compatibility route: mpv's sub-delay.
  Q_PROPERTY(double subtitleDelay READ subtitleDelay NOTIFY subtitleDelayChanged)
  // The current media's audio tracks, [{id, label}] in file order (id is the
  // index selectAudioTrack takes), from the engine that plays it: the native
  // route's file inventory (AudioTrackList) or mpv's track-list. The active
  // one is what the playing engine reports, -1 when there is none.
  Q_PROPERTY(QVariantList audioTracks READ audioTracks NOTIFY audioTracksChanged)
  Q_PROPERTY(int activeAudioTrack READ activeAudioTrack NOTIFY activeAudioTrackChanged)
  // True while a native re-open for an audio track switch is in flight.
  Q_PROPERTY(QString trackSwitchPicture READ trackSwitchPicture NOTIFY trackSwitchPictureChanged)
  Q_PROPERTY(bool audioTrackSwitching READ audioTrackSwitching NOTIFY activeAudioTrackChanged)
  // Seconds the audio is shifted by (positive: later), +-kMaximumAudioDelay,
  // per window, reset on every media change. Only the compatibility route
  // has a hook for it (mpv `audio-delay`): on the native route audio IS the
  // master clock, so audioDelayAvailable is false there (docs/FEATURE_GAPS.md
  // says what the engine would need).
  Q_PROPERTY(double audioDelay READ audioDelay NOTIFY audioDelayChanged)
  Q_PROPERTY(bool audioDelayAvailable READ audioDelayAvailable NOTIFY audioDelayChanged)
  // View > Rotate / Flip, per window, set anew by every open
  // (restoreRememberedTransform): the viewer's clockwise turn (0/90/180/270,
  // on top of the track's own) and mirrors. videoDisplaySize already shows a quarter turn transposed, so the
  // window's aspect lock and hug follow it. Native route: the display layer's
  // transform (MacWindowChrome::setVideoTransform); compatibility route:
  // mpv's video-rotate and an hflip/vflip vf chain.
  Q_PROPERTY(int videoRotation READ videoRotation NOTIFY videoTransformChanged)
  Q_PROPERTY(bool videoFlipHorizontal READ videoFlipHorizontal NOTIFY videoTransformChanged)
  Q_PROPERTY(bool videoFlipVertical READ videoFlipVertical NOTIFY videoTransformChanged)
  // Playback > Deinterlace: mpv's deinterlace on the compatibility route.
  // The native route has no deinterlacer (VideoToolbox does not), so QML
  // disables the command there with the reason.
  Q_PROPERTY(bool deinterlace READ deinterlace NOTIFY videoTransformChanged)
  // Whether the native route plays the current file (else mpv does, or
  // nothing is open).
  Q_PROPERTY(bool nativeRoute READ nativeRouteActive NOTIFY routeStateChanged)

public:
  // What one wheel event over the video surface was spent on. Returned as an
  // int through scrollGesture() so QML can reveal the matching chrome.
  enum ScrollGestureOutcome : int {
    ScrollGestureIgnored = 0,
    ScrollGestureVolume = 1,
    ScrollGestureSeek = 2,
  };
  Q_ENUM(ScrollGestureOutcome)

  explicit PlayerController(QObject *parent = nullptr);
  ~PlayerController() override;

  PlayerController(const PlayerController &) = delete;
  PlayerController &operator=(const PlayerController &) = delete;

  [[nodiscard]] bool available() const;
  [[nodiscard]] bool loading() const {
    return std::holds_alternative<MediaOpening>(media_phase_);
  }
  // Whether an open of `source` may land in this player: it holds nothing,
  // or it is already opening exactly that file. A player opening some other
  // file is taken.
  [[nodiscard]] bool claimableFor(const QUrl &source) const;
  [[nodiscard]] bool hasMedia() const { return !source_.isEmpty(); }
  [[nodiscard]] QUrl source() const override { return source_; }
  [[nodiscard]] QString mediaTitle() const { return media_title_; }
  [[nodiscard]] bool playing() const {
    return !paused_ && !idle_ && !eof_reached_;
  }
  [[nodiscard]] bool paused() const override { return paused_; }
  [[nodiscard]] double position() const override { return position_; }
  [[nodiscard]] double duration() const { return duration_; }
  [[nodiscard]] QSizeF videoDisplaySize() const { return video_display_size_; }
  [[nodiscard]] bool videoHdr() const { return video_hdr_; }
  [[nodiscard]] media::MediaDisplaySize exactVideoDisplaySize() const { return exact_video_display_size_; }
  // Normalized UI volume. mpv's 0..400 range maps to 0..4 here; 1.0 is 100%.
  [[nodiscard]] double volume() const { return volume_; }
  // The ceiling setVolume clamps to, applied from AppSettings::maximumVolume.
  [[nodiscard]] double maximumVolume() const { return maximum_volume_; }
  [[nodiscard]] bool scrollGestureActive() const {
    return !std::holds_alternative<ScrollIdle>(scroll_);
  }
  [[nodiscard]] bool muted() const { return muted_; }
  [[nodiscard]] double rate() const { return rate_; }
  [[nodiscard]] bool captionsVisible() const { return captions_visible_; }
  [[nodiscard]] QString subtitleText() const { return subtitle_text_; }
  [[nodiscard]] QString subtitleBitmapSource() const {
    return subtitle_bitmap_source_;
  }
  [[nodiscard]] double subtitleBitmapX() const { return subtitle_bitmap_x_; }
  [[nodiscard]] double subtitleBitmapY() const { return subtitle_bitmap_y_; }
  [[nodiscard]] double subtitleBitmapWidth() const {
    return subtitle_bitmap_width_;
  }
  [[nodiscard]] double subtitleBitmapHeight() const {
    return subtitle_bitmap_height_;
  }
  [[nodiscard]] bool subtitleBitmapVisible() const {
    return subtitle_bitmap_visible_;
  }
  [[nodiscard]] QVariantList subtitleTracks() const;
  [[nodiscard]] int activeSubtitleTrack() const;
  // The pitch mode the engines apply (AppSettings::preservePitch). Both
  // routes serve both modes mid-playback: native through the stretch stage's
  // pitch offset in cents, the compatibility engine through mpv's
  // audio-pitch-correction.
  [[nodiscard]] bool preservePitch() const { return preserve_pitch_; }
  [[nodiscard]] double trimIn() const { return trim_in_; }
  [[nodiscard]] double trimOut() const { return trim_out_; }
  [[nodiscard]] double exportSpeed() const { return export_speed_; }
  [[nodiscard]] int exportFormat() const;
  [[nodiscard]] bool exportKeepHdr() const { return export_keep_hdr_; }
  [[nodiscard]] QString exportObstacle() const;
  [[nodiscard]] bool exportStreamCopies() const;
  [[nodiscard]] double cropX() const { return crop_.x; }
  [[nodiscard]] double cropY() const { return crop_.y; }
  [[nodiscard]] double cropWidth() const { return crop_.width; }
  [[nodiscard]] double cropHeight() const { return crop_.height; }
  [[nodiscard]] bool cropActive() const { return crop_.active(); }
  [[nodiscard]] bool exportPreservePitch() const {
    return export_preserve_pitch_;
  }
  [[nodiscard]] bool exporting() const { return export_.has_value(); }
  [[nodiscard]] QString exportStatus() const { return export_status_; }
  [[nodiscard]] bool captionTranscribing() const {
    const auto status = caption_service_->tryStatus();
    return status && status->stage == ::wam::CaptionStage::Transcribing;
  }
  [[nodiscard]] bool captionTrackCommitted() const {
    return caption_live_bridge_ && caption_live_bridge_->committed;
  }
  [[nodiscard]] bool captioning() const { return caption_job_.has_value(); }
  [[nodiscard]] QString captionStatus() const { return caption_status_; }
  [[nodiscard]] QString captionLanguage() const;
  void setCaptionLanguage(const QString &code);
  [[nodiscard]] QString detectedCaptionLanguage() const {
    return detected_caption_language_.first == active_audio_track_ ? detected_caption_language_.second
                                                                   : QString();
  }
  [[nodiscard]] static QVariantList captionLanguages();
  [[nodiscard]] QVariantList captionTranslations() const;
  [[nodiscard]] QString captionTranslation() const;
  [[nodiscard]] QString captionTranslationNote() const;
  [[nodiscard]] static QVariantList translationLanguages();
  [[nodiscard]] QString translationObstacle() const;
  // Where the app's bundle has libwam-translation.
  [[nodiscard]] static std::filesystem::path translationLibrary();
  [[nodiscard]] bool translatingSubtitles() const { return caption_job_ && caption_job_->translates; }
  [[nodiscard]] QString lastError() const { return last_error_; }
  [[nodiscard]] QString lastErrorFile() const { return last_error_file_; }
  [[nodiscard]] QString lastNotice() const { return last_notice_; }
  [[nodiscard]] QString lastNoticeAction() const { return last_notice_action_; }
  [[nodiscard]] QVariantList chapters() const;
  [[nodiscard]] int currentChapter() const { return current_chapter_; }
  [[nodiscard]] double loopStart() const { return ab_loop_.a; }
  [[nodiscard]] double loopEnd() const { return ab_loop_.active() ? ab_loop_.b : -1.0; }
  [[nodiscard]] double subtitleDelay() const { return subtitle_delay_; }
  [[nodiscard]] QVariantList audioTracks() const;
  [[nodiscard]] int activeAudioTrack() const { return active_audio_track_; }
  [[nodiscard]] QString trackSwitchPicture() const { return track_switch_picture_; }
  [[nodiscard]] bool audioTrackSwitching() const;
  static constexpr double kMaximumAudioDelay = 10.0;
  [[nodiscard]] double audioDelay() const { return audio_delay_; }
  [[nodiscard]] bool audioDelayAvailable() const;
  // The native id of audio track `index` (AudioTrackInfo::nativeId), 0 when
  // none is known.
  [[nodiscard]] std::uint64_t audioTrackNativeId(int index) const;
  // The playing audio track for FFmpeg (AudioTrackInfo::stream).
  [[nodiscard]] std::string activeAudioStream() const;
  // The program_number of the transport stream's program that plays, or 0.
  [[nodiscard]] int playingProgram() const;
  // What the per-file memory keeps for the current file right now (the
  // window stores it on fileMemoryChanged).
  [[nodiscard]] ::wam::FileMemory fileMemory() const;

  void setSource(const QUrl &source);

  // Follows the app-level preferences from here on: the pitch mode and the
  // volume ceiling are applied to this window's engines, the seek step and
  // scroll gestures are read from them. Without it those features are off.
  void bindSettings(const AppSettings &settings);

  Q_INVOKABLE bool open(const QUrl &source);
  [[nodiscard]] quint64 transportRevision() const { return transport_revision_; }
  Q_INVOKABLE void play();
  Q_INVOKABLE void pause();
  Q_INVOKABLE void togglePlayPause();
  Q_INVOKABLE void stop();
  Q_INVOKABLE void beginScrub();
  Q_INVOKABLE void seekTo(double seconds) override;
  Q_INVOKABLE void previewSeekTo(double seconds);
  Q_INVOKABLE void endScrub(double seconds);
  Q_INVOKABLE void seekRelative(double seconds);
  Q_INVOKABLE void skipBackward();
  Q_INVOKABLE void skipForward();
  // One video frame later (direction > 0) or earlier (direction < 0). Pauses
  // first if the transport is running, which is the editor convention for
  // "." / ",". Exactness rules live in stepFrame's definition.
  Q_INVOKABLE void stepFrame(int direction);
  // Chapter navigation through seekTo, so it serves both routes. Each returns
  // the chapter it went to, or -1 when there was nowhere to go. Previous
  // restarts the current chapter when more than 2 s into it, else goes to
  // the one before (media::chapters::previousChapterIndex).
  Q_INVOKABLE int nextChapter();
  Q_INVOKABLE int previousChapter();
  Q_INVOKABLE int seekToChapter(int index);
  // Go to Time: seeks to `text` ("1:02:03.5", "2:03", "93", "93.25"; see
  // transport::parseTimecode), clamped to the duration. False, without
  // seeking, when there is no media or the text is not a time.
  Q_INVOKABLE bool goToTime(const QString &text);
  // "Set Loop Start/End": no loop -> A at the playhead; A -> B (a B before A
  // swaps); a loop -> cleared. Returns what it did: 0 cleared, 1 start set,
  // 2 loop set, 3 refused (B within transport::kMinimumLoopSeconds of A).
  Q_INVOKABLE int cycleAbLoop();
  // The same results, for a named end at a given time
  // (transport::setLoopPoint), and for both ends at once.
  Q_INVOKABLE int setLoopPoint(bool end, double seconds);
  Q_INVOKABLE int setLoop(double start, double end);
  // Loops the subtitle line on screen. 4: nothing says when it ends (live
  // closed captions).
  Q_INVOKABLE int loopSubtitleLine();
  Q_INVOKABLE void clearAbLoop();
  // The queue's Repeat One. Only mpv acts on it, and then never reports the
  // end; the native route does (endReached), and is asked to play again.
  void setRepeatsFile(bool repeats);
  // Says once that the file's remembered loop is on, when playback is where
  // it can run into it: not while the playhead is past its end. The window
  // asks as playback goes on, once a resume has put the playhead in place.
  void announceRestoredLoop();
  Q_INVOKABLE void setSubtitleDelay(double seconds);
  // Selects audio track `index` of audioTracks. mpv switches `aid`; the
  // native route, which admits one audio track at open, re-opens the file at
  // the current position and play state with that track preferred, then
  // reports (a notice, and the radio mark back on the playing track) when
  // the new session did not take it.
  Q_INVOKABLE void selectAudioTrack(int index);
  // The app's output device (AudioOutputModel): mpv's `audio-device` and
  // the native output's AudioDeviceID. A native session playing on another
  // device is re-opened where it is so the change is heard now.
  void setAudioOutput(const QString &mpvDevice, std::uint32_t nativeDevice);
  // What the next native session is prepared with. Not pinned, `device` is
  // the one System Default means now: when that moves, so does the session.
  [[nodiscard]] NativeEngine::OutputDevice nativeOutput() const { return native_output_; }
  // A notice about the output device (it left, it came back).
  void noteAudioOutput(const QString &notice) { setLastNotice(notice); }
  // A no-op (beyond resetting to 0) while audioDelayAvailable is false.
  Q_INVOKABLE void setAudioDelay(double seconds);
  Q_INVOKABLE void adjustAudioDelay(double delta) { setAudioDelay(audio_delay_ + delta); }
  // Several videos dropped with subtitle files (PlayQueueController): the
  // files matched to the entry just opened, attached like a single drop's.
  void setDroppedSubtitles(std::vector<std::filesystem::path> files) {
    pending_dropped_subtitles_ = std::move(files);
  }
  // A notice in the window's notice toast, from here or a collaborator (the
  // queue, the resume), with an optional action (lastNoticeAction).
  void announce(const QString &notice, const QString &action = {});
  [[nodiscard]] int videoRotation() const { return video_rotation_; }
  [[nodiscard]] bool videoFlipHorizontal() const { return video_flip_h_; }
  [[nodiscard]] bool videoFlipVertical() const { return video_flip_v_; }
  [[nodiscard]] bool deinterlace() const { return deinterlace_; }
  // quarterTurns clockwise (negative: counter-clockwise).
  Q_INVOKABLE void rotateVideo(int quarterTurns);
  Q_INVOKABLE void flipVideo(bool horizontal);
  Q_INVOKABLE void resetVideoTransform();
  Q_INVOKABLE void setDeinterlace(bool enabled);
  // What mpv holds for the transform (the seam's record); empty on native.
  [[nodiscard]] QVariantMap mpvVideoTransformState() const;
  Q_INVOKABLE void adjustSubtitleDelay(double delta) {
    setSubtitleDelay(subtitle_delay_ + delta);
  }
  Q_INVOKABLE void toggleMute();
  Q_INVOKABLE void setMuted(bool muted);
  Q_INVOKABLE void setVolume(double volume);
  // Lowering the ceiling below the current level clamps that level down at
  // once and emits volumeClamped() so the window can say so on screen.
  void setMaximumVolume(double maximum);

  // One wheel event over the video surface. The arguments are the QML
  // WheelEvent's own fields, passed through untouched so the normalization
  // (trackpad pixelDelta vs wheel angleDelta, the natural-scroll `inverted`
  // flag, the dominant-axis lock, the momentum tail) lives in one tested
  // place -- ScrollGestureModel -- rather than in QML.
  //
  // Returns what the gesture did, so the QML side knows which chrome to
  // reveal: 0 nothing, 1 volume, 2 timeline sweep. See ScrollGestureOutcome.
  Q_INVOKABLE int scrollGesture(double pixelDeltaX, double pixelDeltaY,
                                double angleDeltaX, double angleDeltaY,
                                bool inverted, int phase);
  // Ends any live sweep immediately (window closing, media replaced, the
  // preference switched off). Safe to call with no gesture in flight.
  Q_INVOKABLE void settleScrollGesture();
  // The magnetic 100% detent, exposed for the volume sliders so a drag and a
  // scroll snap on exactly the same arithmetic.
  Q_INVOKABLE double snapVolumeToDetent(double volume) const;

  Q_INVOKABLE void setRate(double rate);
  Q_INVOKABLE void toggleCaptions();
  Q_INVOKABLE void setCaptionsVisible(bool visible);
  // Selects a subtitle source by id, or -1 for Off. Idempotent.
  Q_INVOKABLE void selectSubtitleTrack(int id);
  // Adds a subtitle file as a source and selects it.
  Q_INVOKABLE bool loadSubtitleFile(const QUrl &file);
  // Files dropped on the window. Subtitle files (.srt .vtt .ass .ssa) are
  // split from the rest: the first other file is opened as media and the
  // subtitles attach to it once it is loaded; with no other file they attach
  // to the media already playing here.
  Q_INVOKABLE bool openDropped(const QList<QUrl> &files);
  void setPreservePitch(bool preserve);
  Q_INVOKABLE void setTrimIn(double seconds);
  Q_INVOKABLE void setTrimOut(double seconds);
  Q_INVOKABLE void setExportSpeed(double speed);
  Q_INVOKABLE void setExportPreservePitch(bool preserve);
  Q_INVOKABLE void setExportFormat(int format);
  Q_INVOKABLE void setExportKeepHdr(bool keep);
  // The filename extension the current preset will actually produce, dot
  // included (".mp4", ".webm", ...). The Save dialog needs it for its default
  // suffix, its filter and its suggested name, and getting it from here means
  // QML never keeps a second copy of the preset-to-container mapping.
  Q_INVOKABLE QString exportFileSuffix() const;
  // Normalized source coordinates; the rectangle is clamped into the frame
  // and to a workable minimum size on the way in.
  Q_INVOKABLE void setCrop(double x, double y, double width, double height);

  // Save Screenshot / Copy Screenshot: the video frame on screen, without
  // subtitles or controls, at the display size. Saved as "<title>
  // <hh-mm-ss.mmm>.png" on the Desktop (screenshot.hpp), never overwriting;
  // the outcome is a notice either way. Native route: the newest frame the
  // video output admitted (exact while paused). Compatibility route: mpv's
  // screenshot-to-file of its current frame.
  Q_INVOKABLE void saveScreenshot();
  Q_INVOKABLE void copyScreenshot();
  // The last screenshot written by Save Screenshot, empty until one is.
  Q_INVOKABLE QUrl lastScreenshot() const { return QUrl::fromLocalFile(last_screenshot_path_); }
  // Media Info: rows of {label, value} describing the file and how it is
  // playing, read from whichever engine plays it (media_info.hpp).
  Q_INVOKABLE QVariantList mediaInfo() const;

  // The live closed-caption tap this window's native session feeds.
  [[nodiscard]] const std::shared_ptr<media::captions::LiveCaptionFeed> &
  captionFeed() const noexcept {
    return caption_feed_;
  }
  Q_INVOKABLE void resetCrop();
  Q_INVOKABLE void exportSelection();
  Q_INVOKABLE void exportSelectionTo(const QUrl &destination);
  Q_INVOKABLE void cancelExport();
  Q_INVOKABLE void generateCaptions();
  Q_INVOKABLE void generateCaptionsTo(const QUrl &destination);
  Q_INVOKABLE void cancelCaptioning();
  // Adds the selected subtitles in another language as a track, for as long as
  // the file is open.
  Q_INVOKABLE void translateSubtitles(const QString &to);

  // Announces that this controller's window is being torn down, so nothing
  // that happens from here on is worth telling a user about.
  //
  // Closing a window destroys its QML scene, and destroying the scene destroys
  // the video item, which NativePlaybackOwner correctly treats as an emergency
  // surface loss and reports as "the native video surface was destroyed during
  // playback". That report is right in every other circumstance and useless in
  // this one: it names, as a failure, the deliberate act the user just
  // performed, on a window that is about to stop existing. After this call
  // setLastError is a no-op -- the teardown itself is unchanged, only the
  // announcement of it stops.
  void beginTeardown() noexcept { tearing_down_ = true; }

  void setCaptionStatus(const QString &status);

signals:
  void availableChanged();
  void hasMediaChanged();
  void loadingChanged();
  void sourceChanged();
  void mediaTitleChanged();
  void playingChanged();
  void pausedChanged();
  void positionChanged();
  // A seek, scrub or frame step was asked for (by the user or on their
  // behalf), before any engine acted on it.
  void seekRequested();
  void durationChanged();
  void videoDisplaySizeChanged();
  void volumeChanged();
  // The level was pulled down because the maximum-volume setting was lowered
  // under it -- not because anything asked for a new level. qml/Main.qml puts
  // the resulting value on screen in the volume OSD, so a boost silently
  // disappearing always has a visible cause.
  void volumeClamped();
  void scrollGestureActiveChanged();
  void mutedChanged();
  void rateChanged();
  void captionsVisibleChanged();
  void subtitleTextChanged();
  void subtitleBitmapChanged();
  void subtitleTracksChanged();
  void activeSubtitleTrackChanged();
  void trimInChanged();
  void trimOutChanged();
  void exportSpeedChanged();
  void exportPreservePitchChanged();
  void exportFormatChanged();
  void exportKeepHdrChanged();
  void exportStreamCopiesChanged();
  void exportObstacleChanged();
  void cropChanged();
  void exportingChanged();
  void exportStatusChanged();
  void captioningChanged();
  void captionStatusChanged();
  void captionLanguageChanged();
  void translationObstacleChanged();
  void lastErrorChanged();
  void lastNoticeChanged();
  void chaptersChanged();
  void currentChapterChanged();
  void abLoopChanged();
  // A loop remembered with the file is on (announceRestoredLoop).
  void loopRestored();
  void subtitleDelayChanged();
  void audioTracksChanged();
  void activeAudioTrackChanged();
  void trackSwitchPictureChanged();
  // Something the per-file memory keeps changed for a loaded local file,
  // and no remembered choice is still waiting to be restored.
  void fileMemoryChanged();
  void audioDelayChanged();
  void videoTransformChanged();
  void routeStateChanged();
  // `source` played to its end: the end arrived while the user's intent was
  // to play. Reaching the end by seeking there while paused does not count
  // (Play at the last frame restarts the file instead). Queued, so a handler
  // may open the next file without re-entering the engine that reported it.
  void endReached(const QUrl &source);

  // The QML shell owns platform dialogs/window state. These requests keep the
  // playback core independent of Qt Widgets and native-window assumptions.
  void exportSelectionRequested(double trim_in, double trim_out);
  void generateCaptionsRequested();

private:
  friend class PlayerCore;
  friend class MpvVideoItem;
#if defined(WAM_NATIVE_BENCHMARK_TELEMETRY) || defined(WAM_QT_TEST_SEAMS)
  // test_seams.cpp's `nativefail` verb reaches the native engine; the
  // controller and core tests reach the mpv core.
  friend class PlayerControllerTestAccess;
  friend class PlayerCoreTestAccess;
#endif

  using OpenAttempt = MpvEngine::OpenAttempt;
  using RoutedFallbackOpen = MpvEngine::RoutedFallbackOpen;
  using RenderRecoveryMode = MpvEngine::RenderRecoveryMode;
  using RenderRecovery = MpvEngine::RenderRecovery;
  using RenderRecoveryAttempt = MpvEngine::RenderRecoveryAttempt;
  using StartupPlaybackSync = MpvEngine::StartupPlaybackSync;
  using PlaylistEntryRange = MpvEngine::PlaylistEntryRange;

  // Controller-side ownership for a native pointer gesture. The handle tracks
  // every movement immediately, while native media work is demand-driven: one
  // exact request may be in flight and all later movement coalesces into the
  // single latest desired identity. A real terminal presentation releases the
  // in-flight slot and immediately dispatches that latest desire. Releasing
  // the pointer burns both identities and creates one fresh CommitSeek.
  struct NativeScrubIntent {
    std::uint64_t gesture = 0;
    double origin = 0.0;
    double target = 0.0;
    std::uint64_t latest_preview_request = 0;
    // The one preview request the session is working on; empty while the
    // slot is free.
    std::optional<std::uint64_t> in_flight_preview;
    // False when the native session refused the pointer-down preview handoff
    // for the whole binding -- an audio-only source has no thumbnail to show.
    // The gesture still tracks the drag in the time readout and still commits
    // one exact seek on release; it simply never demands a frame.
    bool preview_available = true;
  };

  struct NativePreviewIntent {
    std::uint64_t gesture = 0;
    std::uint64_t request = 0;
    double target = 0.0;
  };

  struct NativeSeekIntent {
    std::uint64_t gesture = 0;
    std::uint64_t request = 0;
    double target = 0.0;
    double rollback_position = 0.0;
    bool intended_paused = true;
  };

  // The native transport gesture, which owns the logical pause intent until
  // it ends. Scrubbing may still have the previous commit converging under
  // it (a new drag that began before the last release landed); its pause
  // intent is the scrub's. Committing's is the commit's own.
  struct NativeGestureIdle {};
  struct NativeScrubbing {
    NativeScrubIntent scrub;
    std::optional<NativeSeekIntent> converging;
    bool intended_paused = true;
  };
  struct NativeCommitting {
    NativeSeekIntent commit;
  };
  using NativeGesture =
      std::variant<NativeGestureIdle, NativeScrubbing, NativeCommitting>;

  // Frame geometry of the picture on screen, as last proved by a draw.
  struct NativeFrameUnknown {};
  struct NativeAudioOnly {};
  struct NativeFrame {
    double start = 0.0;
    double duration = 0.0;
  };
  using NativeFrameGeometry =
      std::variant<NativeFrameUnknown, NativeAudioOnly, NativeFrame>;

  // A frame step pressed before the frame on screen was proved: the direction
  // to step once THIS settling commit lands. Bound to the commit's identity,
  // so a refused, failed or superseded settle cannot fire it later.
  struct PendingFrameStep {
    std::uint64_t gesture = 0;
    std::uint64_t request = 0;
    int direction = 0;
  };

  enum class NativeSeekTerminal : std::uint8_t {
    None,
    Ready,
    Failed,
  };

  struct NativeSeekSubmissionState {
    std::uint64_t gesture = 0;
    std::uint64_t request = 0;
    double target = 0.0;
    NativeSeekTerminal terminal{NativeSeekTerminal::None};
    NativeSeekSubmissionState *previous = nullptr;
  };

  enum class NativeSeekSubmission : std::uint8_t {
    Accepted,
    Rejected,
    Compatibility,
  };

  enum class NativeSeekDispatch : std::uint8_t {
    Consumed,
    Compatibility,
  };

  enum class NativePreviewSubmission : std::uint8_t {
    Accepted,
    Replaced,
    Stale,
    Rejected,
  };

  using NativeSeekSubmitter = NativeSeekSubmission (*)(
      void *context, const NativeSeekIntent &intent) noexcept;
  using NativePreviewSubmitter = NativePreviewSubmission (*)(
      void *context, const NativePreviewIntent &intent) noexcept;
  using NativePreviewDemandObserver = void (*)(
      void *context, const NativePreviewIntent &intent) noexcept;


  void requestVideoUpdate() override;
  [[nodiscard]] static std::optional<std::uint64_t>
  reserveNativeSeekIdentity(std::uint64_t &high_water) noexcept;
  [[nodiscard]] double boundedSeekTarget(double seconds) const noexcept;
  // The bound every native target is held strictly below. See the definition.
  [[nodiscard]] double nativeSeekLimit() const noexcept;
  // boundedSeekTarget restated for the native route, which admits only a
  // target that is both exactly representable as a rational media time and
  // strictly inside the duration. See the definition for the exactness rule.
  [[nodiscard]] double exactNativeSeekTarget(double seconds) const noexcept;
  // Frame stepping needs a FINER dyadic rung than exactNativeSeekTarget's
  // 1/64 s scrubber grid: one 1/64 step is 15.6 ms, which is coarser than a
  // frame above 64 fps and -- fatally for a forward step -- flooring
  // `frameStart + frameDuration` back onto that grid lands inside the frame
  // you were already on, so the step would do nothing. The preflight rule is
  // not the 1/64 grid; media::exactNonnegativeMediaTime admits any k/2^n with
  // n <= 30, so a 2^-12 s (0.244 ms) grid is equally representable and is
  // exact for anything up to 4096 fps. `round_up` picks the ceiling (forward
  // step, which must reach the NEXT frame's interval) or the floor (backward
  // step, which must fall strictly short of the current frame's start).
  [[nodiscard]] double frameStepSeekTarget(double seconds,
                                           bool round_up) const noexcept;
  // makeNativeSeekIntent restated for a target the caller has already snapped
  // onto its own admissible grid. Reusing makeNativeSeekIntent would re-floor
  // a frame-step target onto the coarse 1/64 scrubber grid and undo it.
  [[nodiscard]] std::optional<NativeSeekIntent>
  makeNativeExactSeekIntent(double exact_target);
  // Closes a live timeline sweep with exactly one commit. A no-op when no
  // sweep is open.
  void commitScrollSweep();
  [[nodiscard]] bool beginNativeScrubIntent();
  [[nodiscard]] std::optional<NativePreviewIntent>
  makeNativePreviewIntent(double seconds);
  [[nodiscard]] std::optional<NativePreviewIntent>
  makeObservedNativePreviewIntent(double seconds, void *context,
                                  NativePreviewDemandObserver observer);
  void dispatchNativePreviewIntent(const NativePreviewIntent &intent,
                                   void *context,
                                   NativePreviewSubmitter submitter);
  [[nodiscard]] std::optional<NativeSeekIntent>
  finishNativeScrubIntent(double seconds);
  [[nodiscard]] std::optional<NativeSeekIntent>
  makeNativeSeekIntent(double seconds);
  [[nodiscard]] NativeSeekDispatch
  dispatchNativeSeekIntent(const NativeSeekIntent &intent, void *context,
                           NativeSeekSubmitter submitter);
  // The production NativePreviewSubmitter: `context` is the NativeEngine
  // and the mapping from its PreviewDisposition to NativePreviewSubmission is
  // stated here once, for the demand, presented and failed entry points alike.
  [[nodiscard]] static NativePreviewSubmission
  submitNativePreviewFrame(void *context,
                           const NativePreviewIntent &intent) noexcept;
  void dispatchNativePreviewIntent(const NativePreviewIntent &intent);
  void nativePreviewPresented(
      const ::wam::media::native_playback::PreviewPresented &presented) override;
  void nativePreviewFailed(
      const ::wam::media::native_playback::PreviewFailed &failed) override;
  [[nodiscard]] NativeSeekDispatch
  dispatchNativeSeekIntent(const NativeSeekIntent &intent);
  void
  nativeCommitReady(const ::wam::media::native_playback::CommitReady &ready) override;
  [[nodiscard]] bool completeNativePreviewPresented(
      std::uint64_t gesture, std::uint64_t request,
      double actual_presentation_time, void *context,
      NativePreviewSubmitter submitter);
  [[nodiscard]] bool completeNativePreviewFailed(
      std::uint64_t gesture, std::uint64_t request, void *context,
      NativePreviewSubmitter submitter);
  [[nodiscard]] bool acceptNativeCommitReady(std::uint64_t gesture,
                                             std::uint64_t request,
                                             double target);
  void nativeCommitFailed(std::uint64_t gesture,
                          std::uint64_t request) noexcept override;
  void setNativeScrubPauseIntent(bool paused);
  [[nodiscard]] NativeScrubIntent *nativeScrub() noexcept;
  [[nodiscard]] const NativeSeekIntent *nativeCommit() const noexcept;
  // The logical pause intent: the gesture's while one is live, else the
  // transport's.
  [[nodiscard]] bool nativeIntendedPaused() const noexcept;
  // The latest requested run state, falling back to the confirmed one.
  [[nodiscard]] bool requestedPaused() const noexcept;
  // An accepted commit becomes the live one (under a scrub, the converging
  // one). Ready or Failed for that identity retires it.
  void adoptNativeCommit(const NativeSeekIntent &intent);
  [[nodiscard]] bool retireNativeCommit(std::uint64_t gesture,
                                        std::uint64_t request,
                                        const double *target) noexcept;
  // True when (gesture, request) is the preview occupying the slot.
  [[nodiscard]] bool ownsNativePreview(std::uint64_t gesture,
                                       std::uint64_t request) noexcept;
  // Frees the slot after a terminal preview and spends it once on the newest
  // desire if that is not the request that just finished.
  void releaseNativePreviewSlot(std::uint64_t request, void *context,
                                NativePreviewSubmitter submitter);
  [[nodiscard]] static NativeSeekSubmission
  submitNativeCommit(void *context, const NativeSeekIntent &intent) noexcept;
  void stepNativeFrame(bool forward, void *context,
                       NativeSeekSubmitter submitter);
  // How long the picture on screen goes on after the playhead. Its length says
  // nothing about the end: the last one lasts through all sound after it.
  [[nodiscard]] double nativePictureLeft() const noexcept;
  // A native scrub or seek owns the logical pause intent until it commits.
  // Play at the end, or within one frame of it (never less than 50 ms),
  // replays from the start. `frame_duration` is the playing engine's own
  // frame duration, 0 when it knows none.
  [[nodiscard]] bool atEndForReplay(double frame_duration) const noexcept override;
  [[nodiscard]] double replayPosition() const noexcept override;
  [[nodiscard]] bool nativeSeekInFlight() const noexcept override {
    return !std::holds_alternative<NativeGestureIdle>(native_gesture_);
  }
  void invalidateNativeScrubIntent() noexcept;
  void invalidateNativeSeekIntents() noexcept;
  void publishNativeMainPosition(double position) override;
  // The exact geometry of the frame currently on screen, as proved by the
  // native route's VideoDrawProof (every drawn frame, and every commit's
  // embedded draw proof). This is the ONLY per-sample timing the GUI layer
  // ever sees -- no frame rate exists anywhere in the contract -- and it is
  // what makes frame stepping exact under VFR: the next frame's PTS is this
  // frame's start plus this frame's own duration, never a nominal interval.
  void publishNativeFrameGeometry(double start_seconds,
                                  double duration_seconds) override;
  void updatePosition(double position) override;
  // --- subtitles -------------------------------------------------------
  // Rebuilds the source list for the current media from whichever engine owns
  // it. Idempotent and cheap to call again; it does nothing when the route and
  // the media have not changed since the last successful build.
  void refreshSubtitleSources() override;
  void applySubtitleTrack(int id);
  void refreshEngineChapters() override;
  void updateCurrentChapter();
  int adoptLoop(transport::AbLoop next);
  void checkAbLoop();
  void applyMpvRepeat();
  // At the end of the file, or at its last frame: playback goes on from the
  // loop's start. It ends with the file (checkAbLoop leaves the last frame to
  // the end-of-file report), or later than the file turned out to.
  [[nodiscard]] bool loopWrapsAtEnd() const noexcept;
  [[nodiscard]] bool loopEndsWithFile() const noexcept;
  void buildMpvSubtitleSources();
  // The rest of refreshSubtitleSources, once the engine's own tracks are at
  // hand: `build` puts them in the list. `chosen`: the user selected something
  // while they were being read, which stands against every default.
  void listSubtitleSources(bool native, bool chosen, const std::function<void()> &build);
  void applySubtitleDefaultPolicy();
  void publishSubtitleText(const QString &text);
  void awaitPausedSubtitle(quint64 selection, bool reading, int look = 1, int last = 70);
  // Re-evaluates the on-screen line for the current position. Only the native
  // route needs this; on the compatibility route mpv pushes the text instead.
  void updateSubtitleForPosition();
  void updateSubtitleBitmapForPosition();
  void resetSubtitlesForMediaChange();
  // The one statement of "the native engine owns this window's transport
  // right now", null check included. Route admission (whether an open MAY go
  // native) is a different question and lives in nativeRouteAdmissionAllowed.
  [[nodiscard]] bool nativeRouteActive() const;
  // Adds a sidecar subtitle file on whichever route is live and selects it.
  bool attachSubtitleSource(const std::filesystem::path &path, int origin,
                            const QString &label, bool select = true);
  // Once per media, on the first subtitle-list build: same-folder sidecars
  // (SubtitleSources::findSidecars) are attached and the exact-stem one is
  // selected.
  void attachSidecarSubtitles(bool chosen = false);
  // Attaches the files dropped with the media, selecting the last one.
  bool loadSubtitlePath(const std::filesystem::path &path, bool select);
  void attachDroppedSubtitles(bool select);
  QUrl sidecars_attached_for_;
  bool discovering_sidecars_ = false;
  // The native list waits for this read of the container's own tracks.
  LatestFileRead subtitle_read_;
  bool reading_subtitles_ = false;
  quint64 subtitle_selection_revision_ = 0;
  // The selection a just-attached subtitle file took over from, until the
  // next selection: it comes back if the file cannot be read.
  std::optional<int> replaced_subtitle_;
  // Subtitle files dropped together with the media being opened; attached
  // with the sidecars once its subtitle list is first built.
  std::vector<std::filesystem::path> pending_dropped_subtitles_;
  [[nodiscard]] bool engineReady() const override;
  [[nodiscard]] std::uint64_t requestSerial() const override {
    return request_serial_;
  }
  [[nodiscard]] QUrl requestedSource() const override {
    return requested_source_;
  }
  [[nodiscard]] bool eofReached() const override { return eof_reached_; }
  [[nodiscard]] MpvTransportChange
  assignTransport(const MpvTransport &transport) override;
  void publishTransport(const MpvTransportChange &change) override;
  void applyObservedVolume(double volume) override;
  void applyObservedMute(bool muted) override;
  void applyObservedRate(double rate) override;
  void applyObservedPreservePitch(bool preserve) override { preserve_pitch_ = preserve; }
  void applyObservedSubtitleText(const QString &text) override;
  void mpvScreenshotFinished(std::uint64_t id, int error) override;
  void captureScreenshot(bool copy);
  // Converts, encodes and places a captured frame on a worker, then says how
  // it went. `asIs`: the staged PNG already is the picture.
  struct PendingScreenshot;
  void deliverScreenshot(const PendingScreenshot &shot,
                         std::function<QImage(QString *why)> picture, bool asIs);
  void setRequestedSource(const QUrl &source) override {
    requested_source_ = source;
  }
  [[nodiscard]] NativeEngine *nativeEngine() const override { return native_.get(); }
  [[nodiscard]] MpvEngine &mpvEngine() noexcept override { return mpv_; }
  [[nodiscard]] bool needsRenderContext() const;
  bool initializePlaybackEngine() override;
  void applyMpvPlaybackSettings();
  void applyVolume(double volume);
  void prepareRoutedOpenIntent(const QUrl &source) override;
  [[nodiscard]] bool nativeRouteAdmissionAllowed() const noexcept override;
  [[nodiscard]] bool
  beginRoutedFallbackOpen(const QUrl &source, std::uint64_t attempt,
                          std::uint64_t serial, std::uint64_t source_key,
                          bool paused, PlaybackSourceClass source_class) override;
  [[nodiscard]] bool resetRoutedFallbackCoreAfterRelease(
      const std::shared_ptr<PlayerCore> &expected_core) override;
  void finishStopUi(bool stop_compatibility_engine) override;
  void attachVideoItem(MpvVideoItem *item);
  void detachVideoItem(MpvVideoItem *item);
  [[nodiscard]] std::shared_ptr<PlayerCore> coreForRendering() const;

  void updatePause(bool paused) override;
  void updateIdle(bool idle) override;
  void updateLoading(bool loading) override;
  void updateEof(bool eof_reached) override;
  void noteEofEdge(bool was_reached);
  void updateDuration(double duration) override;
  // The native route's presentable ceiling (NativeMediaSession::
  // seekCeilingSeconds); 0 while no native session is prepared. Read only by
  // the native target snap, never shown: the timeline keeps the real duration.
  void updateNativeSeekCeiling(double seconds) override;
  // Publishes the video facts from whichever engine demuxed the container.
  // Both callers -- NativePlaybackOwner's Prepared arm and the mpv
  // observation -- go through here so the dedupe and the "an empty size never
  // overwrites a known one" rule are stated once. A backend with no picture
  // states nothing, HDR included. resetTimeline() is the one place the facts
  // are deliberately forgotten.
  void updateVideoFacts(media::MediaRational width, media::MediaRational height,
                        bool hdr) override;
  void updateSource(const QUrl &source) override;
  void updateMediaTitle(const QString &title) override;
  void resetTimeline() override;
  // The engines' error report. During Opening an error IS the open failing
  // (failOpen); otherwise it is only shown.
  void setLastError(const QString &error) override;
  // Empties the player after its open failed, then shows why.
  void failOpen(const QString &error) override;
  // An error about a user action (a subtitle file, an export). Never changes
  // what the player holds.
  void showError(const QString &error, const QString &unopened_file = {});
  // Burns the previous media's gesture and timeline and stamps a
  // new request serial for `source` (empty on stop).
  void beginMediaTransaction(const QUrl &source);
  void reattachSubtitlesToMpv();
  // Non-blocking counterpart to setLastError: fallback-continuation notices
  // (native playback degraded to compatibility playback, or a seek could not
  // be served natively) where playback kept going and a modal dialog would
  // be pure interruption. QML surfaces this as a transient toast.
  void setLastNotice(const QString &notice) override { announce(notice); }
  void setExportStatus(const QString &status);
  // Shows an error and returns true when In and Out select nothing, or the
  // chosen format cannot take the picture.
  bool refuseUnexportable();
  // The export's edits, as the sheet has them. No paths.
  [[nodiscard]] ::wam::EditOptions exportEdits() const;
  // What a save dialog asks about, taken when it opens: the player can go on
  // to the next file while it waits for an answer.
  struct ExportSubject {
    QUrl source;
    ::wam::EditOptions edits;
  };
  std::optional<ExportSubject> requested_export_;
  struct CaptionSubject {
    QUrl source;
    double duration = 0.0;
    int audio_track = 0;
    std::string audio_stream;
    QString language;
    QString translation;
  };
  std::optional<CaptionSubject> requested_captions_;
  [[nodiscard]] CaptionSubject captionSubject() const;
  void beginExportJob(std::filesystem::path output,
                      std::filesystem::path staging,
                      std::optional<std::filesystem::file_time_type> replaces);
  // Ends the export job, removing its staging file unless it was committed.
  void endExportJob() noexcept;
  // A live generated track of `media`, fed by the bridge from any thread.
  std::shared_ptr<CaptionLiveBridge> addLiveTrack(const QUrl &media);
  void beginCaptionJob(std::filesystem::path input, const QUrl &source, int audio_track);
  void endCaptionJob();
  void startWorkPolling();
  void pollBackgroundWork();

  MpvEngine mpv_;
  // Null when this build has no native engine.
  std::unique_ptr<NativeEngine> native_;
  QPointer<MpvVideoItem> video_item_;
  const AppSettings *settings_ = nullptr;
  QTimer *work_timer_ = nullptr;
  // Pointer-scroll gestures. The model owns the axis lock and the detent; the
  // timer owns "the gesture has settled", which is what both releases the
  // axis lock and commits a timeline sweep. A wheel stream has no release
  // event a scrub could hang off -- momentum keeps arriving after the fingers
  // have left and a real wheel has no phases at all -- so settling is the
  // only honest gesture boundary.
  QTimer *scroll_settle_timer_ = nullptr;
  ScrollGestureModel scroll_model_;
  // The scroll gesture: idle, active until it settles, or a live timeline
  // sweep (one open scrub gesture and the latest target swept to).
  struct ScrollIdle {};
  struct ScrollActive {};
  struct ScrollSweep {
    double target = 0.0;
  };
  std::variant<ScrollIdle, ScrollActive, ScrollSweep> scroll_;
  // Ends the gesture without committing a sweep: the media it was sweeping
  // is going away.
  void cancelScrollGesture();
  void setScrollState(std::variant<ScrollIdle, ScrollActive, ScrollSweep> state);

  ::wam::BackgroundJob export_job_;
  std::shared_ptr<::wam::CaptionService> caption_service_ = std::make_shared<::wam::CaptionService>();
  // The live generated track of the latest caption request. It outlives the
  // job on success, so the committed cues keep arriving after it ends.
  std::shared_ptr<CaptionLiveBridge> caption_live_bridge_;
  // --- translation (player_controller_translation.cpp) ---------------------
  // Null where the system has none.
  [[nodiscard]] static std::shared_ptr<::wam::Translator> systemTranslator();
  std::shared_ptr<::wam::Translator> translator_ = systemTranslator();
  std::shared_ptr<CaptionLiveBridge> translation_bridge_;
  // The position, for a worker that translates what is on screen first.
  std::shared_ptr<std::atomic<double>> playhead_ = std::make_shared<std::atomic<double>>(0.0);
  // The translations made for this file, so each is made once.
  struct Translation {
    SubtitleSources::Source from;
    QString to;
    quint64 key = 0;
  };
  std::vector<Translation> translations_;
  void bindTranslation(::wam::CaptionRequest &request, const QUrl &media);
  void settleTranslation(const std::optional<SubtitleSources::Source> &from);
  void askForLanguagePack(const std::string &from, const std::string &to);
  std::unique_ptr<SubtitleSources> subtitles_;
  std::unique_ptr<ChapterList> chapters_;
  // --- audio tracks (player_controller_audio.cpp) -------------------------
  struct AudioTrackEntry {
    QString label;
    std::int64_t mpvAid = 0;
    std::uint64_t nativeId = 0;
    std::string stream;  // AudioTrackInfo's, as is program
    int program = 0;
    QString language;  // captionLanguageFromTag
    bool operator==(const AudioTrackEntry &) const = default;
  };
  std::unique_ptr<AudioTrackList> audio_list_;
  std::vector<AudioTrackEntry> audio_tracks_;
  int active_audio_track_ = -1;
  // The track mpv is to go on with: its place in the list before, and
  // AudioTrackInfo::stream, as in mpv's own list it can have another place.
  struct HandedOverAudio {
    int index;
    std::string stream;
  };
  std::optional<HandedOverAudio> handed_over_audio_;
  struct MpvAudioTrack {
    std::int64_t row, aid;  // in mpv's track-list, and its number there
    std::array<std::string, 3> names;  // what FFmpeg calls it: by index, number and place
  };
  std::vector<MpvAudioTrack> mpvAudioTracks() const;
  static int placeOf(const std::string &stream, const std::vector<MpvAudioTrack> &tracks);
  QString mpvTrackField(std::int64_t row, const char *name) const;
  void selectHandedOverAudio() override;
  // A native audio-track re-open in flight: what was asked for, and where
  // and how the file was playing.
  struct AudioSwitch {
    int index = -1;
    std::uint64_t nativeId = 0;
    double position = 0.0;
    bool paused = false;
  };
  void clearTrackSwitchPicture();
  QString track_switch_picture_;
  quint64 track_switch_serial_ = 0;
  bool initial_audio_choice_ = true;
  double audio_delay_ = 0.0;
  bool audio_delay_available_ = false;
  void applyMpvAudioDelay();
  void resetAudioTracksForMediaChange();
  void refreshAudioTracks();
  void finishNativeAudioSwitch();
  // Re-opens the native session at the current position and play state,
  // preferring audio track `index` (nativeId 0: no preference, no check).
  bool reopenNative(int index, std::uint64_t nativeId);
  QString mpv_audio_device_ = QStringLiteral("auto");
  NativeEngine::OutputDevice native_output_;
  // --- per-file memory (player_controller_audio.cpp) ----------------------
  // The memory read at open(), and which parts still wait for the file's
  // lists (the audio tracks, the subtitle sources and their sidecars).
  struct PendingMemory {
    std::string key;
    ::wam::FileMemory memory;
    bool audio = false;
    bool subtitle = false;
    // Restored, but the stream has not shown its first caption yet.
    bool closed_captions = false;
  };
  std::optional<PendingMemory> pending_memory_;
  // Reads the memory for `source`, applies volume/speed (when their
  // preferences are on) and returns the native audio preference.
  std::optional<std::uint64_t> beginMemoryRestore(const QUrl &source);
  void restoreRememberedDelay();
  void restoreRememberedLoop();
  // For every open the user makes, of the open file too: the turn and mirrors
  // remembered for the file (behind their preference), or the picture as the
  // file says. A re-open of WAM's own does not come here and keeps them.
  void restoreRememberedTransform();
  void setVideoTransform(int rotation, bool flip_h, bool flip_v);
  // The subtitle file waiting to be restored to this source, or empty.
  [[nodiscard]] std::filesystem::path rememberedSubtitleFile() const;
  void restoreRememberedSubtitle();
  void noteFileMemoryChange();
  int current_chapter_ = -1;
  transport::AbLoop ab_loop_;
  double ab_previous_position_ = 0.0;
  bool repeats_file_ = false;
  bool loop_restored_ = false;  // Not announced yet.
  double subtitle_delay_ = 0.0;
  void applyMpvSubtitleDelay();
  int video_rotation_ = 0;
  bool video_flip_h_ = false;
  bool video_flip_v_ = false;
  bool deinterlace_ = false;
  bool published_native_route_ = false;
  // The display size the engine stated, before the viewer's turn.
  media::MediaDisplaySize engine_video_display_size_{};
  void publishVideoDisplaySize();
  void applyMpvVideoTransform();
  void publishRouteState();
  // The live closed-caption tap the native video consumer feeds for this
  // window. Owned here so it outlives any one session; handed to the session
  // at creation.
  std::shared_ptr<media::captions::LiveCaptionFeed> caption_feed_;
  QString subtitle_text_;
  QString mpv_subtitle_text_; // What mpv last reported, shown or not.
  QString subtitle_bitmap_source_;
  double subtitle_bitmap_x_{0.0};
  double subtitle_bitmap_y_{0.0};
  double subtitle_bitmap_width_{0.0};
  double subtitle_bitmap_height_{0.0};
  bool subtitle_bitmap_visible_{false};
  // The source the subtitle list was last built for, and under which engine;
  // empty until built for this media. A route flip (native admission refused
  // mid-open) must rebuild the list from the engine that actually ended up
  // playing.
  struct SubtitleListStamp {
    QUrl source;
    bool native = false;
  };
  std::optional<SubtitleListStamp> subtitle_list_built_;

  // What the player holds. Empty <=> source_ is empty. Opening is the
  // native route's open in flight, carrying the URL the user asked for (the
  // compatibility route goes straight from Empty to Loaded when mpv reports
  // the path). An audio switch lives in the open that carries it out, so no
  // other open can inherit it; mpv names its tracks only some time after it has
  // loaded, and the switch waits in Loaded for that.
  struct MediaEmpty {};
  struct MediaOpening {
    QUrl requested;
    std::optional<AudioSwitch> audio_switch{};
  };
  struct MediaLoaded {
    std::optional<AudioSwitch> audio_switch{};
  };
  using MediaPhase = std::variant<MediaEmpty, MediaOpening, MediaLoaded>;
  MediaPhase media_phase_;
  void setMediaPhase(MediaPhase phase);
  QUrl source_;
  // requested_source_ is the authoritative GUI intent. source_ mirrors mpv's
  // observed path and can briefly clear during asynchronous replacement.
  QUrl requested_source_;
  QString media_title_;
  QString last_error_;
  QString last_error_file_;
  QString last_notice_;
  QString last_notice_action_;
  QString export_status_;
  QString caption_status_;
  // What the user chose and what listening found, each about one audio track of
  // the current file.
  std::optional<std::pair<int, QString>> chosen_caption_language_;
  std::pair<int, QString> detected_caption_language_;
  quint64 generated_tracks_ = 0;

  bool paused_ = true;
  // The run state last requested of the native engine and not yet reported
  // back. paused_ is the engine's confirmed state and lags a play() or pause()
  // by a worker round trip, so any command built after the request (a seek's
  // committed run state, a scrub's intent) must read this first.
  std::optional<bool> requested_paused_;
  bool idle_ = true;
  bool eof_reached_ = false;
  // The user's last transport intent: true after open/play, false after
  // pause. Engines report paused at the end on both routes, so this, not
  // paused_, says whether an end was a play-through (endReached).
  quint64 transport_revision_ = 0;
  bool play_intent_ = true;
  bool muted_ = false;
  bool captions_visible_ = true;
  bool prefer_accessible_captions_ = false;
  bool preserve_pitch_ = true;
  double position_ = 0.0;
  double duration_ = 0.0;
  double native_seek_ceiling_ = 0.0;
  QSizeF video_display_size_;
  media::MediaDisplaySize exact_video_display_size_;
  bool video_hdr_ = false;
  double volume_ = 1.0;
  double maximum_volume_ = 2.0;
  double rate_ = 1.0;
  double trim_in_ = 0.0;
  double trim_out_ = 0.0;
  double export_speed_ = 1.0;
  bool export_preserve_pitch_ = true;
  ::wam::ExportFormat export_format_ = ::wam::ExportFormat::Mp4H264;
  bool export_keep_hdr_ = true;
  // Per window, and reset on every media change: a rectangle drawn over one
  // shot means nothing over the next file's framing.
  ::wam::CropRect crop_{};
  // A running export: where it lands, the reserved staging file it encodes
  // into, the file it may replace (saveStagedFile), and whether the user
  // cancelled it.
  struct ExportJob {
    std::filesystem::path output;
    std::filesystem::path staging;
    std::optional<std::filesystem::file_time_type> replaces;
    std::shared_ptr<const ::wam::JobRecord> record;
    bool cancel_requested = false;
  };
  std::optional<ExportJob> export_;
  // A running caption request: its input, which the player may have moved on
  // from, and whether its download prompt was already shown.
  struct CaptionJob {
    std::filesystem::path input;
    // Whether `source` is that input: compared once per source, not on every
    // poll, because the files may be on a slow drive.
    QUrl source;
    int audio_track = 0;
    bool current = true;
    bool download_prompted = false;
    bool pack_prompted = false;
    // Set when the job translates these subtitles and captions nothing.
    std::optional<SubtitleSources::Source> translates = {};
  };
  std::optional<CaptionJob> caption_job_;
  // A compatibility-route screenshot mpv is writing to `staging`.
  struct PendingScreenshot {
    std::uint64_t id = 0;
    QString staging;
    bool copy = false;
    QString title;
    double position = 0.0;
    // How to present the frame: clockwise degrees, and its HDR transfer.
    int turn = 0;
    bool hdr = false;
    bool hlg = false;
  };
  std::optional<PendingScreenshot> pending_screenshot_;
  int screenshots_in_flight_ = 0;
  std::uint64_t screenshot_serial_ = 0;
  QString last_screenshot_path_;
  // See beginTeardown(): silences user-facing errors once this controller's
  // window is on its way out.
  bool tearing_down_ = false;
  std::uint64_t request_serial_ = 0;
  std::uint64_t next_native_seek_gesture_id_ = 0;
  std::uint64_t next_native_seek_request_id_ = 0;
  // The subset of MpvEngine's attached subtitle files this player GENERATED,
  // so the Subtitles menu can name them honestly. A file the user loaded is
  // not a generated caption.
  std::vector<std::filesystem::path> generated_caption_files_;
  NativeGesture native_gesture_;
  // The overlay of synchronous commitSeek calls currently on the C++ stack
  // (innermost first). A terminal observation drained during submission is
  // recorded here because the commit is not live yet.
  NativeSeekSubmissionState *native_seek_submission_ = nullptr;
  std::uint64_t latest_native_seek_submission_request_ = 0;
  NativeFrameGeometry native_frame_;
  std::optional<PendingFrameStep> pending_frame_step_;
#if defined(WAM_QT_TEST_SEAMS)
  // The controller-only test target deliberately excludes the platform owner.
  // This seam lets it exercise the public previewSeekTo boundary while keeping
  // production object layout and dispatch unchanged.
  void *native_preview_test_submit_context_ = nullptr;
  NativePreviewSubmitter native_preview_test_submitter_ = nullptr;
  void *native_preview_test_demand_context_ = nullptr;
  NativePreviewDemandObserver native_preview_test_demand_observer_ = nullptr;
#endif
};

} // namespace wam::qt
