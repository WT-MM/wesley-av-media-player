#pragma once

#include "qt/file_work.hpp"
#include "media/live_caption_feed.hpp"
#include "media/matroska_subtitles.hpp"
#include "media/mp4_subtitles.hpp"
#include "media/subtitle_text.hpp"

#include <QImage>
#include <QObject>
#include <QString>
#include <QVariantList>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

namespace wam::qt {

// The set of subtitle SOURCES one window can show, and the cue lane that feeds
// the overlay on the native route.
//
// A "source" is anything that can put a line of text over the picture: an
// embedded text track, the whisper-generated caption file, or a file the user
// loaded. They share one id space so the menu, the transport button and the
// test seam can all name a selection with a single integer, whichever engine
// is playing:
//
//     kOffId (-1)   nothing selected
//     1..N          a source, in menu order
//
// The two engines feed the same overlay from opposite ends. On the mpv route
// every source is an mpv track and the text arrives from mpv's `sub-text`
// property, so this object only models the list and the selection. On the
// native route there is no mpv, so this object also OWNS the cues: it loads
// them on a worker thread and answers "what should be on screen at time t".
class SubtitleSources final : public QObject {
  Q_OBJECT

public:
  static constexpr int kOffId = -1;

  enum class Origin : std::uint8_t {
    // A text track inside the media file.
    Embedded,
    // The whisper caption file this player produced for this media.
    Generated,
    // A subtitle file the user loaded.
    External,
  };

  struct Source {
    int id{kOffId};
    QString label;
    QString language;
    QString format;
    Origin origin{Origin::Embedded};
    bool defaultFlag{false};
    bool forcedFlag{false};
    // mpv route: the `sid` to write. Zero when this source is not an mpv track.
    std::int64_t mpvSid{0};
    // A track of the media file: its number there, the same whichever engine
    // lists it (media::AudioTrackInfo::number). Zero for what is no such track.
    std::uint64_t number{0};
    // FFmpeg's name for it, behind "0:". Only mpv's list says it.
    std::string stream;
    // Whose reader the cues of a numbered track come from: MP4's (tx3g,
    // "mov_text"), or else Matroska's.
    bool timedText{false};
    media::subtitles::TextCodec codec{media::subtitles::TextCodec::Unknown};
    // Set instead of `codec` for an embedded PGS or VobSub track. A source is
    // a text source or a bitmap source; the two never both hold.
    media::subtitles::BitmapCodec bitmapCodec{
        media::subtitles::BitmapCodec::Unknown};
    // The closed captions read live out of the H.264 stream (CEA-608 in
    // A/53 SEI). Not a track and not a file: the cues come from the live
    // caption feed as the pictures are presented.
    bool closedCaptions{false};
    // A track this player made (captions, a translation): its complete cues so
    // far, and the number updateGenerated knows it by.
    std::shared_ptr<const std::vector<media::subtitles::Cue>> generatedCues;
    quint64 generatedKey{0};
    std::filesystem::path filePath;

    [[nodiscard]] bool isBitmap() const noexcept {
      return media::subtitles::isBitmapCodec(bitmapCodec);
    }

    // Same source, whatever id it currently holds and whichever engine lists
    // it. Ids are positional and are reassigned on every rebuild; identity is
    // not.
    [[nodiscard]] bool matches(const Source &other) const noexcept;
  };

  explicit SubtitleSources(QObject *parent = nullptr);
  ~SubtitleSources() override;

  // Forgets every source, cue and selection. Called when the media changes.
  void clear();

  // Replaces the embedded-track part of the list, keeping any generated or
  // external sources already added for this media (they outlive a route flip).
  void setEmbeddedTracks(std::vector<Source> tracks);

  // Adds a sidecar source and returns its id, or kOffId when it could not be
  // added. `mpvSid` is 0 on the native route.
  int addFileSource(const std::filesystem::path &path, Origin origin,
                    const QString &label, std::int64_t mpvSid);

  // Adds the generated track `key`, or replaces its cues. `path` is the file it
  // was saved to, which then lists once; empty while there is none.
  int updateGenerated(quint64 key, const std::filesystem::path &path,
                      const QString &label, const QString &language,
                      std::shared_ptr<const std::vector<media::subtitles::Cue>> cues);
  [[nodiscard]] int idForGenerated(quint64 key) const noexcept;
  void removeSource(int id);
  // A source's own cues, read where it is called: a worker.
  [[nodiscard]] static media::matroska::SubtitleTrackLoad readCues(const Source &source,
                                                                  media::CancellationToken token);
  bool activeIsGenerated() const noexcept {
    const auto* source = find(active_id_);
    return source && bool(source->generatedCues);
  }

  // The live feed the "Closed Captions" source reads from. Set once by the
  // owning controller; the source itself is added only once the feed has
  // seen a caption byte, so a stream without captions lists nothing.
  void setLiveCaptionFeed(
      std::shared_ptr<media::captions::LiveCaptionFeed> feed) noexcept {
    caption_feed_ = std::move(feed);
  }
  [[nodiscard]] int closedCaptionsId() const noexcept;
  [[nodiscard]] bool hasClosedCaptionsSource() const noexcept {
    return closedCaptionsId() != kOffId;
  }
  // Appends the source (an embedded one, so a rebuild of the embedded list
  // drops it and the controller re-adds it while captions are still seen).
  void addClosedCaptionsSource();

  [[nodiscard]] const std::vector<Source> &sources() const noexcept {
    return sources_;
  }
  [[nodiscard]] QVariantList toVariantList() const;
  [[nodiscard]] const Source *find(int id) const noexcept;
  // The mpv `sid` currently selected maps back to an id, so an externally
  // driven selection (mpv's own auto-select, a `sub-add … select`) is mirrored
  // rather than fought.
  [[nodiscard]] int idForMpvSid(std::int64_t sid) const noexcept;
  // The id `previous` now has after a rebuild, or kOffId if it is gone.
  [[nodiscard]] int remap(const Source &previous) const noexcept;

  // The container's own opinion, as VLC reads it: a forced track first, then a
  // default track, then nothing. Returns kOffId when the container asserts
  // neither -- which is the common case and is why subtitles start off.
  [[nodiscard]] int containerPreferredId() const noexcept;
  // For "Prefer closed captions and SDH": the track in the best of the user's
  // `languages`, one for the hard of hearing before a plain one; failing that
  // an SDH/CC track that does not say its language. Never a foreign track,
  // and never a forced one. kOffId when there is nothing.
  [[nodiscard]] int accessiblePreferredId(const QStringList &languages) const;

  [[nodiscard]] int activeId() const noexcept { return active_id_; }
  // Selects without loading; the caller decides whether cues are needed.
  void setActiveId(int id) noexcept { active_id_ = id; }

  // Last non-Off selection, so the transport button can restore it.
  [[nodiscard]] int lastSelectedId() const noexcept { return last_selected_id_; }
  void noteSelected(int id) noexcept {
    if (id != kOffId)
      last_selected_id_ = id;
  }

  // ---------------------------------------------------------------------
  // Native cue lane. Nothing here touches the playback graph: the load runs
  // on its own thread against its own descriptor, and the lookup is a search
  // in memory driven by the position the transport already publishes.
  // ---------------------------------------------------------------------

  // Starts (or replaces) the background load for `id`. Any load in flight is
  // cancelled first. Only the newest selection can publish cues. A Matroska
  // track publishes several times, with the captions around `seconds` first.
  void beginNativeLoad(int id, double seconds = 0.0);
  void cancelNativeLoad();
  void discardLoadedCues();
  [[nodiscard]] bool loading() const noexcept {
    return bool(cancel_);
  }

  // Text for a media time in seconds, or an empty string. Cheap: the previous
  // index is used as a hint, so steady playback costs two comparisons.
  [[nodiscard]] QString textAt(double seconds) noexcept;
  // When the line (or picture) on screen at `seconds` starts and ends.
  // std::nullopt with none there, and for the live caption feed, whose line
  // has no end until the next one comes.
  [[nodiscard]] std::optional<std::pair<double, double>> rangeAt(double seconds) const;
  // Drops the cue lookup hint, so the next lookup is a fresh search. Called on
  // a seek; not required for correctness (a wrong hint is always safe) but it
  // keeps the backwards case off the slow path.
  void resetLookupHint() noexcept {
    hint_ = -1;
    cached_text_.clear();
  }
  // True when there is something to look up: loaded cues, the live caption
  // feed behind a selected Closed Captions source, or a selected generated
  // caption source.
  [[nodiscard]] bool hasCues() const noexcept {
    return !cues_.empty() || activeIsClosedCaptions() || activeIsGenerated();
  }

  // ---------------------------------------------------------------------
  // Bitmap cue lane (PGS, VobSub). The load finds out where the captions are;
  // each is read and drawn on a worker shortly before it is due, and the last,
  // the current and the next two are kept. Never touches playback.
  // ---------------------------------------------------------------------

  // What the overlay should draw at a media time. `image` is everything on the
  // screen composited into one picture, and the rectangle is normalised (0..1)
  // against the subtitle canvas the track declares -- NOT against the video,
  // which the overlay resolves for itself.
  struct BitmapFrame {
    bool visible{false};
    QImage image;
    double x{0.0};
    double y{0.0};
    double width{0.0};
    double height{0.0};
    // Bumped whenever `image` changes, so the view can bust its image cache.
    quint64 serial{0};
  };

  // Steady playback costs a lookup and a comparison. A caption that is not drawn
  // yet, after a seek, is announced by cuesChanged() when it is.
  [[nodiscard]] const BitmapFrame &bitmapFrameAt(double seconds);

  // findSidecars() on a worker, plus `remembered` (a file from anywhere, or
  // empty) when it is still there.
  void discoverSidecars(const std::filesystem::path &media,
                        const std::filesystem::path &remembered,
                        std::function<void(std::vector<std::filesystem::path>)> ready);

  // A sidecar subtitle file by name: .srt, .vtt, .ass or .ssa (any case).
  [[nodiscard]] static bool isSubtitleFileName(const std::filesystem::path &path);
  // Same file stem, ignoring case (APFS and HFS+ are case-insensitive).
  [[nodiscard]] static bool sameStem(const std::filesystem::path &a,
                                     const std::filesystem::path &b);
  // A sidecar's middle tag: a language code (2-3 letters, optionally
  // -REGION: "en", "pt-BR", "fre") or a flag (forced, sdh, cc, hi, default).
  [[nodiscard]] static bool isSidecarTag(const QString &tag);
  // Subtitle files next to `media` named "<stem>.<ext>" or
  // "<stem>.<tag>.<ext>" (isSidecarTag; so "movie.part2.srt" is not one),
  // the exact-stem one first, the rest by name; at most kMaximumSidecars, and the directory scan
  // itself is bounded (kMaximumSidecarScanEntries) so a huge folder costs a
  // fixed amount.
  static constexpr std::size_t kMaximumSidecars{8};
  static constexpr std::size_t kMaximumSidecarScanEntries{4096};
  [[nodiscard]] static std::vector<std::filesystem::path>
  findSidecars(const std::filesystem::path &media);
  // The naming rule findSidecars applies, wherever the two files are: 1 the
  // exact stem, 2 "<stem>.<tag>", 0 not a sidecar of `media`. Several
  // dropped videos use it to share out dropped subtitle files.
  [[nodiscard]] static int sidecarMatch(const std::filesystem::path &subtitle,
                                        const std::filesystem::path &media);

signals:
  // The cue set changed (a load finished, or was cleared), or the picture that
  // is due was drawn. The controller re-evaluates the current line on this.
  void cuesChanged();
  void loadingChanged();
  void loadFailed(const QString &reason);
  // The track loaded, with something the user should know about it.
  void loadNotice(const QString &notice);

private:
  void readMatroska(std::shared_ptr<media::matroska::SubtitleTrackReader> track,
                    media::subtitles::BitmapCodec bitmapCodec, std::chrono::milliseconds budget);
  void applyLoad(media::matroska::SubtitleTrackLoad load);
  void applyBitmapLoad(media::matroska::BitmapSubtitleTrackLoad load);
  void clearBitmapCues();
  void drawBitmaps();
  void showBitmap(const BitmapFrame &frame);
  void endLoad();

  std::vector<Source> sources_;
  int active_id_{kOffId};
  int last_selected_id_{kOffId};
  int next_id_{1};

  [[nodiscard]] bool activeIsClosedCaptions() const noexcept;

  std::vector<media::subtitles::Cue> cues_;
  std::shared_ptr<media::captions::LiveCaptionFeed> caption_feed_;
  // Index of the cue last resolved, and its text. The pair is the whole
  // steady-state cost of the lane: a hit is one integer compare and an
  // implicitly-shared QString copy, with no allocation and no UTF-8 decode.
  std::ptrdiff_t hint_{-1};
  QString cached_text_;

  // One Block of the track, drawn. Nothing is visible where it clears the
  // screen.
  struct DrawnBitmap {
    std::size_t block{0};
    std::int64_t start{0};
    std::int64_t end{0};
    BitmapFrame frame;
    bool failed{false};
  };
  static DrawnBitmap drawBitmap(media::matroska::BitmapTrack &track, std::size_t block);

  std::shared_ptr<media::matroska::BitmapTrack> bitmap_;
  // The Blocks around the one that is due, which is the last to begin by the
  // playhead.
  std::vector<DrawnBitmap> drawn_;
  std::optional<std::size_t> due_;
  bool drawing_{false};
  bool draw_failed_{false};
  // What is on the screen, and when it begins and ends.
  BitmapFrame bitmap_frame_;
  std::int64_t shown_start_{0};
  std::int64_t shown_end_{0};
  quint64 bitmap_serial_{0};

  LatestFileRead discovery_;
  LatestFileRead cue_read_;
  LatestFileRead picture_read_;
  std::shared_ptr<std::atomic<bool>> cancel_;

};

// The name of a file's own track in the Subtitles menu. VLC-shaped: what the
// container says the track IS, and its place from 1 only when it says nothing.
[[nodiscard]] QString subtitleTrackLabel(const QString &title, const QString &language,
                                         std::int64_t place);
// "SRT", "PGS"...; empty when neither is known.
[[nodiscard]] QString subtitleFormatName(media::subtitles::TextCodec codec,
                                         media::subtitles::BitmapCodec bitmapCodec);

}  // namespace wam::qt
