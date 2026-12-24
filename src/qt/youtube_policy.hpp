#pragma once

// The pure half of WAM's YouTube support: which URLs are YouTube videos, which
// of yt-dlp's formats to stream, how separate video and audio reach mpv, and
// which cached downloads to evict. No process, no filesystem access, no GUI --
// so tests/youtube_policy_test.cpp proves all of it from fixtures.
// The QProcess/cache/settings half lives in youtube_service.*.

#include "state_store.hpp"
#include "media/chapters.hpp"

#include <QByteArray>
#include <QIODevice>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <vector>

namespace wam::qt::youtube {

// A recognised YouTube video link. `startSeconds` is the `t=`/`start=` offset
// (0 when absent).
struct Link {
  QString videoId;
  double startSeconds = 0.0;
};

// youtube.com/watch?v=ID, youtu.be/ID, /shorts/ID, /live/ID, /embed/ID on
// youtube.com, www., m., music. and youtube-nocookie.com. Anything else --
// including a playlist page with no video id -- is not a YouTube video.
[[nodiscard]] std::optional<Link> parseLink(const QUrl &url);

// Pasted text as the URL it plainly is: text that already starts with http://
// or https://, or a YouTube video link written without its scheme. Empty for
// anything else: QUrl::fromUserInput would make a host name of any word, and
// opening that sends the clipboard out as a lookup.
[[nodiscard]] QUrl pastedUrl(const QString &text);

// The one key recents/resume state is stored under: never a stream URL, which
// expires within hours.
[[nodiscard]] QString canonicalUrl(const QString &videoId);

// The canonical-URL prefix StateStore admits as a persistable resume key.
inline constexpr const char *kCanonicalPrefix = ::wam::kYouTubeWatchPrefix;

// "90", "90s", "1m30s", "1h2m3s" -> seconds; nullopt when malformed.
[[nodiscard]] std::optional<double> parseTimestamp(const QString &text);

struct Selection {
  QString videoId;
  QString title;
  double durationSeconds = 0.0;
  bool live = false;
  std::vector<media::chapters::Chapter> chapters;
  // The stream mpv opens: a video-only format (with `audio*` below), a
  // combined format, or for audio-only content an audio format.
  QString primaryFormatId;
  QUrl primaryUrl;
  int primaryHeight = 0;
  // Empty when `primary` already carries audio.
  QString audioFormatId;
  QUrl audioUrl;
  // Best combined (pre-merged) format within the height cap, or empty. The
  // cache uses it when no FFmpeg is available to merge separate streams.
  QString combinedFormatId;
  // "video+audio" for the background download: the best H.264/HEVC video
  // within the cap plus AAC in the same language, so the cached MP4 replays
  // on the native engine -- even when the stream itself is taller VP9/AV1.
  // Empty when YouTube offers no such pair.
  QString nativeCacheFormat;

  [[nodiscard]] bool separateAudio() const { return !audioFormatId.isEmpty(); }
};

// Picks formats from `yt-dlp -J` output. Video: the tallest stream no taller
// than `maxHeight` (or the shortest above it when none fits), then higher fps,
// then -- the quality being equal -- H.264 over HEVC over VP9 over AV1, then
// bitrate. Only http(s) format URLs are considered, and the output must carry
// a valid 11-character video id (it names cache files). Audio: the original-language track, then, among tracks within 25%
// of the best bitrate, AAC first. A combined format wins when it is as tall as
// the separate video would be (or nothing separate exists).
[[nodiscard]] std::optional<Selection>
selectFormats(const QByteArray &json, int maxHeight, QString *error = nullptr);

// An mpv EDL document muxing `video` and `audio` (empty for a single stream)
// into one timeline. Each URL is length-prefixed (%N%) because googlevideo
// URLs contain raw commas, which are EDL field separators.
[[nodiscard]] QByteArray edlDocument(const QUrl &video, const QUrl &audio);

// --- yt-dlp command lines ----------------------------------------------------
//
// Both start with --ignore-config (a personal yt-dlp config must not change
// what WAM parses or where it writes), then --cookies-from-browser <name> when
// `cookiesBrowser` is on ::wam::kYouTubeCookieBrowsers (any other value,
// including "", is off), then --js-runtimes deno:<denoPath> when an absolute
// Deno path is given: YouTube's JavaScript challenges need a runtime, and a
// LaunchServices launch has no Homebrew directory on its PATH to find one.
// Off and without Deno, the command line is exactly as without either.

// `yt-dlp -J` for one video.
[[nodiscard]] QStringList resolveArguments(const QString &cookiesBrowser,
                                           const QString &videoId,
                                           const QString &denoPath = {});
// The background download from the resolve's own info JSON into
// `outputTemplate`, merged by `ffmpeg` when given (empty = none).
[[nodiscard]] QStringList downloadArguments(const QString &cookiesBrowser,
                                            const QString &infoJson,
                                            const QString &format,
                                            const QString &outputTemplate,
                                            const QString &ffmpeg,
                                            const QString &denoPath = {});
// yt-dlp's stderr says YouTube wants the viewer signed in ("Sign in to
// confirm you're not a bot"), which browser cookies answer.
[[nodiscard]] bool isBotCheck(const QByteArray &stderrBytes);
// A failure a newer yt-dlp may fix (YouTube changed its pages or player): an
// "ERROR: [youtube]" line that is not the bot check and not about the video
// itself (unavailable, private, members-only, removed, age-gated). A
// keyword heuristic; its ceiling is a message yt-dlp words differently.
[[nodiscard]] bool isExtractorError(const QByteArray &stderrBytes);

// --- the yt-dlp and Deno WAM uses ------------------------------------------

enum class ToolSource { Preferences, Environment, Managed, System };

struct ToolChoice {
  ToolSource source = ToolSource::System;
  QString path;
};

// The first usable of: the Preferences path, the WAM_YT_DLP override, WAM's
// own managed copy, then `system` (Homebrew/MacPorts prefixes, PATH) unless
// `systemAllowed` is false. Empty entries are skipped; nullopt when none is
// usable.
[[nodiscard]] std::optional<ToolChoice>
chooseTool(const QString &preferences, const QString &environment,
           const QString &managed, const QStringList &system, bool systemAllowed,
           const std::function<bool(const QString &)> &usable);

// Only WAM's own copy is ever updated (never a Preferences path, an override
// or a package manager's copy): when it has never been checked, when the last
// check is `interval` old, or right after an extractor error.
[[nodiscard]] bool updateDue(ToolSource source,
                             std::optional<std::chrono::system_clock::time_point> lastCheck,
                             std::chrono::system_clock::time_point now,
                             bool afterExtractorError,
                             std::chrono::seconds interval = std::chrono::hours(72));

// The Deno release zip for a CPU (QSysInfo::currentCpuArchitecture()):
// Deno ships one per architecture, "aarch64" for arm64 and "x86_64" for
// everything else. (yt-dlp_macos is one universal file.)
[[nodiscard]] QString denoAssetName(const QString &cpuArchitecture);

// The lowercase SHA-256 a `sha256sum`-format file ("<64 hex>  <name>", or
// "*<name>" for binary mode) gives for `fileName`; nullopt when absent or
// malformed.
[[nodiscard]] std::optional<QByteArray> sha256For(const QByteArray &sums,
                                                  const QString &fileName);
// Whether everything `device` (open for reading) holds hashes to
// `expectedHex`, a 64-digit hex SHA-256 (case-insensitive).
[[nodiscard]] bool sha256Matches(QIODevice &device, const QByteArray &expectedHex);

// --- cache eviction ---------------------------------------------------------

struct CacheEntry {
  std::filesystem::path path;
  std::uintmax_t size = 0;
  std::chrono::system_clock::time_point lastAccess;
  bool inUse = false;  // open in a window or being written: never evicted
};

struct CacheLimits {
  std::chrono::seconds maxAge{0};
  std::uintmax_t maxBytes = 0;
};

// The size yt-dlp's `-J` output states for the download `format` names
// ("video+audio" or one id): `filesize`, else `filesize_approx`, a format with
// neither counting as 0.
[[nodiscard]] std::uintmax_t downloadBytes(const QByteArray &json, const QString &format);

// Files to delete: everything not in use whose last access is older than
// `maxAge` or that is larger than `maxBytes` by itself, then the least recently used of the rest until the total (in-use
// files included) is within `maxBytes`. Ties break on path so the answer is
// deterministic.
[[nodiscard]] std::vector<std::filesystem::path>
chooseEvictions(std::vector<CacheEntry> entries, const CacheLimits &limits,
                std::chrono::system_clock::time_point now);

} // namespace wam::qt::youtube
