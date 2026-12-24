#include "youtube_policy.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QUrlQuery>

#include <algorithm>
#include <cmath>

namespace wam::qt::youtube {
namespace {

bool validVideoId(const QString &id) {
  static const QRegularExpression pattern(
      QStringLiteral("^[A-Za-z0-9_-]{11}$"));
  return pattern.match(id).hasMatch();
}

// The registrable YouTube host with its www./m./music. prefix removed, or
// empty when the host is not YouTube's.
QString youtubeHost(QString host) {
  host = host.toLower();
  if (host.endsWith(QLatin1Char('.')))
    host.chop(1);
  for (const auto prefix : {QLatin1String("www."), QLatin1String("m."),
                            QLatin1String("music.")}) {
    if (host.startsWith(prefix)) {
      host = host.sliced(prefix.size());
      break;
    }
  }
  if (host == QLatin1String("youtube.com") ||
      host == QLatin1String("youtu.be") ||
      host == QLatin1String("youtube-nocookie.com"))
    return host;
  return {};
}

struct Format {
  QString id;
  QUrl url;
  QString vcodec;
  QString acodec;
  int height = 0;
  double fps = 0.0;
  double tbr = 0.0;
  double abr = 0.0;
  int languagePreference = -1;
  bool hasVideo = false;
  bool hasAudio = false;
  bool progressive = false;  // one HTTP file rather than an HLS playlist
};

int videoCodecRank(const QString &codec) {
  if (codec.startsWith(QLatin1String("avc1")) ||
      codec.startsWith(QLatin1String("h264")))
    return 0;
  if (codec.startsWith(QLatin1String("hev1")) ||
      codec.startsWith(QLatin1String("hvc1")) ||
      codec.startsWith(QLatin1String("h265")))
    return 1;
  if (codec.startsWith(QLatin1String("vp09")) ||
      codec.startsWith(QLatin1String("vp9")))
    return 2;
  if (codec.startsWith(QLatin1String("av01")))
    return 3;
  return 4;
}

bool isAac(const QString &codec) {
  return codec.startsWith(QLatin1String("mp4a")) ||
         codec == QLatin1String("aac");
}

// True when `a` is the better video stream under a height cap.
bool betterVideo(const Format &a, const Format &b, int cap) {
  const bool fitsA = a.height <= cap;
  const bool fitsB = b.height <= cap;
  if (fitsA != fitsB)
    return fitsA;
  if (a.height != b.height)
    return fitsA ? a.height > b.height : a.height < b.height;
  const long fpsA = std::lround(a.fps);
  const long fpsB = std::lround(b.fps);
  if (fpsA != fpsB)
    return fpsA > fpsB;
  const int rankA = videoCodecRank(a.vcodec);
  const int rankB = videoCodecRank(b.vcodec);
  if (rankA != rankB)
    return rankA < rankB;
  // The same picture over plain HTTPS is one seekable file; over HLS it is a
  // playlist of segments mpv must walk.
  if (a.progressive != b.progressive)
    return a.progressive;
  return a.tbr > b.tbr;
}

const Format *bestVideo(const std::vector<Format> &formats, int cap) {
  const Format *best = nullptr;
  for (const Format &format : formats) {
    if (best == nullptr || betterVideo(format, *best, cap))
      best = &format;
  }
  return best;
}

const Format *bestAudio(const std::vector<Format> &formats) {
  if (formats.empty())
    return nullptr;
  int language = formats.front().languagePreference;
  for (const Format &format : formats)
    language = std::max(language, format.languagePreference);
  std::vector<const Format *> pool;
  for (const Format &format : formats) {
    if (format.languagePreference == language)
      pool.push_back(&format);
  }
  // Dynamic-range-compressed variants are a fallback, never a preference.
  const bool anyPlain = std::any_of(pool.begin(), pool.end(), [](auto *f) {
    return !f->id.contains(QLatin1String("drc"));
  });
  if (anyPlain) {
    std::erase_if(pool, [](auto *f) {
      return f->id.contains(QLatin1String("drc"));
    });
  }
  double best_abr = 0.0;
  for (const Format *format : pool)
    best_abr = std::max(best_abr, format->abr);
  const Format *best = nullptr;
  for (const Format *format : pool) {
    if (best == nullptr) {
      best = format;
      continue;
    }
    // "Equal quality" for audio is a band, not an exact match: Opus 251 at
    // ~130 kb/s and AAC 140 at 128 kb/s are the same tier, and AAC lets a
    // cached copy play on the native engine.
    const bool equalA = format->abr >= 0.75 * best_abr;
    const bool equalB = best->abr >= 0.75 * best_abr;
    if (equalA != equalB) {
      if (equalA)
        best = format;
      continue;
    }
    const bool aacA = isAac(format->acodec);
    const bool aacB = isAac(best->acodec);
    if (aacA != aacB) {
      if (aacA)
        best = format;
      continue;
    }
    if (format->abr > best->abr)
      best = format;
  }
  return best;
}

double numberOr(const QJsonValue &value, double fallback) {
  return value.isDouble() ? value.toDouble() : fallback;
}

QByteArray escapedEdlEntry(const QUrl &url) {
  const QByteArray encoded = url.toEncoded();
  return '%' + QByteArray::number(encoded.size()) + '%' + encoded;
}

} // namespace

std::optional<Link> parseLink(const QUrl &url) {
  if (!url.isValid())
    return std::nullopt;
  const QString scheme = url.scheme().toLower();
  if (scheme != QLatin1String("https") && scheme != QLatin1String("http"))
    return std::nullopt;
  const QString host = youtubeHost(url.host());
  if (host.isEmpty())
    return std::nullopt;

  const QStringList segments =
      url.path().split(QLatin1Char('/'), Qt::SkipEmptyParts);
  const QUrlQuery query(url);
  QString id;
  if (host == QLatin1String("youtu.be")) {
    if (!segments.isEmpty())
      id = segments.front();
  } else if (segments.size() == 1 &&
             segments.front() == QLatin1String("watch")) {
    id = query.queryItemValue(QStringLiteral("v"));
  } else if (segments.size() >= 2 &&
             (segments.front() == QLatin1String("shorts") ||
              segments.front() == QLatin1String("live") ||
              segments.front() == QLatin1String("embed") ||
              segments.front() == QLatin1String("v"))) {
    id = segments.at(1);
  }
  if (!validVideoId(id))
    return std::nullopt;

  Link link{id, 0.0};
  QString start = query.queryItemValue(QStringLiteral("t"));
  if (start.isEmpty())
    start = query.queryItemValue(QStringLiteral("start"));
  if (start.isEmpty() && url.fragment().startsWith(QLatin1String("t=")))
    start = url.fragment().sliced(2);
  if (const auto seconds = parseTimestamp(start))
    link.startSeconds = *seconds;
  return link;
}

QUrl pastedUrl(const QString &text) {
  static const QRegularExpression space(QStringLiteral("\\s"));
  static const QRegularExpression web(QStringLiteral("^https?://"),
                                      QRegularExpression::CaseInsensitiveOption);
  const QString link = text.trimmed();
  if (link.contains(space))
    return {};
  if (link.contains(web)) {
    const QUrl url(link);
    return url.host().isEmpty() ? QUrl() : url;
  }
  const QUrl url(QStringLiteral("https://") + link);
  return parseLink(url) ? url : QUrl();
}

namespace {

QStringList leadingArguments(const QString &cookiesBrowser, const QString &denoPath) {
  QStringList arguments{QStringLiteral("--ignore-config")};
  if (::wam::isYouTubeCookieBrowser(cookiesBrowser.toStdString()))
    arguments << QStringLiteral("--cookies-from-browser") << cookiesBrowser;
  if (!denoPath.isEmpty() && QDir::isAbsolutePath(denoPath))
    arguments << QStringLiteral("--js-runtimes") << QStringLiteral("deno:") + denoPath;
  return arguments;
}

} // namespace

QStringList resolveArguments(const QString &cookiesBrowser,
                             const QString &videoId, const QString &denoPath) {
  return leadingArguments(cookiesBrowser, denoPath)
         << QStringLiteral("-J") << QStringLiteral("--no-playlist")
         << QStringLiteral("--no-warnings") << canonicalUrl(videoId);
}

QStringList downloadArguments(const QString &cookiesBrowser,
                              const QString &infoJson, const QString &format,
                              const QString &outputTemplate,
                              const QString &ffmpeg, const QString &denoPath) {
  QStringList arguments = leadingArguments(cookiesBrowser, denoPath);
  arguments << QStringLiteral("--load-info-json") << infoJson
            << QStringLiteral("-f") << format
            // The cache's "last access" is the file's mtime; yt-dlp would
            // otherwise backdate it to the upload date and the age limit
            // would evict it at once.
            << QStringLiteral("--no-mtime") << QStringLiteral("--no-playlist")
            << QStringLiteral("--no-progress") << QStringLiteral("--no-warnings")
            << QStringLiteral("-o") << outputTemplate
            << QStringLiteral("--print") << QStringLiteral("after_move:filepath");
  if (!ffmpeg.isEmpty()) {
    // MP4 whenever the codecs allow (AVFoundation then plays the copy on
    // the native engine), Matroska otherwise.
    arguments << QStringLiteral("--embed-chapters") << QStringLiteral("--ffmpeg-location") << ffmpeg
              << QStringLiteral("--merge-output-format") << QStringLiteral("mp4/mkv");
  }
  return arguments;
}

bool isBotCheck(const QByteArray &stderrBytes) {
  const QString text = QString::fromUtf8(stderrBytes);
  return text.contains(QStringLiteral("Sign in to confirm")) ||
         text.contains(QStringLiteral("confirm you\u2019re not a bot")) ||
         text.contains(QStringLiteral("confirm you're not a bot"));
}

bool isExtractorError(const QByteArray &stderrBytes) {
  if (isBotCheck(stderrBytes))
    return false;
  static const QRegularExpression about_the_video(
      QStringLiteral("unavailable|private video|members-only|has been removed|"
                     "confirm your age|age-restricted|not available in your country"),
      QRegularExpression::CaseInsensitiveOption);
  for (const QString &line : QString::fromUtf8(stderrBytes).split(QLatin1Char('\n'))) {
    if (line.startsWith(QLatin1String("ERROR: [youtube]")) && !about_the_video.match(line).hasMatch())
      return true;
  }
  return false;
}

std::optional<ToolChoice>
chooseTool(const QString &preferences, const QString &environment,
           const QString &managed, const QStringList &system, bool systemAllowed,
           const std::function<bool(const QString &)> &usable) {
  const std::pair<ToolSource, QString> first[] = {
      {ToolSource::Preferences, preferences},
      {ToolSource::Environment, environment},
      {ToolSource::Managed, managed}};
  for (const auto &[source, path] : first) {
    if (!path.isEmpty() && usable(path))
      return ToolChoice{source, path};
  }
  if (systemAllowed) {
    for (const QString &path : system) {
      if (!path.isEmpty() && usable(path))
        return ToolChoice{ToolSource::System, path};
    }
  }
  return std::nullopt;
}

bool updateDue(ToolSource source,
               std::optional<std::chrono::system_clock::time_point> lastCheck,
               std::chrono::system_clock::time_point now, bool afterExtractorError,
               std::chrono::seconds interval) {
  if (source != ToolSource::Managed)
    return false;
  return afterExtractorError || !lastCheck || now - *lastCheck >= interval;
}

QString denoAssetName(const QString &cpuArchitecture) {
  return QStringLiteral("deno-%1-apple-darwin.zip")
      .arg(cpuArchitecture == QLatin1String("arm64") ? QStringLiteral("aarch64")
                                                     : QStringLiteral("x86_64"));
}

std::optional<QByteArray> sha256For(const QByteArray &sums, const QString &fileName) {
  static const QRegularExpression line_pattern(
      QStringLiteral("^([0-9A-Fa-f]{64}) [ *](.+)$"));
  for (const QByteArray &raw : sums.split('\n')) {
    const auto match = line_pattern.match(QString::fromUtf8(raw).trimmed());
    if (match.hasMatch() && match.captured(2) == fileName)
      return match.captured(1).toLower().toLatin1();
  }
  return std::nullopt;
}

bool sha256Matches(QIODevice &device, const QByteArray &expectedHex) {
  if (expectedHex.size() != 64)
    return false;
  QCryptographicHash hash(QCryptographicHash::Sha256);
  return hash.addData(&device) && hash.result().toHex() == expectedHex.toLower();
}

QString canonicalUrl(const QString &videoId) {
  return QString::fromLatin1(kCanonicalPrefix) + videoId;
}

std::optional<double> parseTimestamp(const QString &text) {
  if (text.isEmpty())
    return std::nullopt;
  static const QRegularExpression plain(QStringLiteral("^(\\d+(?:\\.\\d+)?)s?$"));
  if (const auto match = plain.match(text); match.hasMatch())
    return match.captured(1).toDouble();
  static const QRegularExpression units(
      QStringLiteral("^(?:(\\d+)h)?(?:(\\d+)m)?(?:(\\d+)s)?$"));
  const auto match = units.match(text);
  if (!match.hasMatch())
    return std::nullopt;
  return match.captured(1).toDouble() * 3600.0 +
         match.captured(2).toDouble() * 60.0 + match.captured(3).toDouble();
}

std::optional<Selection> selectFormats(const QByteArray &json, int maxHeight,
                                       QString *error) {
  const auto fail = [error](const QString &message) {
    if (error != nullptr)
      *error = message;
    return std::optional<Selection>{};
  };
  QJsonParseError parse_error{};
  const QJsonDocument document = QJsonDocument::fromJson(json, &parse_error);
  if (!document.isObject())
    return fail(QStringLiteral("yt-dlp returned unreadable output (%1).")
                    .arg(parse_error.errorString()));
  const QJsonObject root = document.object();
  const int cap = std::max(1, maxHeight);

  std::vector<Format> combined;
  std::vector<Format> video_only;
  std::vector<Format> audio_only;
  for (const QJsonValue &value : root.value(QStringLiteral("formats")).toArray()) {
    const QJsonObject object = value.toObject();
    const QString protocol = object.value(QStringLiteral("protocol")).toString();
    if (protocol != QLatin1String("https") && protocol != QLatin1String("http") &&
        protocol != QLatin1String("m3u8_native") &&
        protocol != QLatin1String("m3u8"))
      continue;  // storyboards (mhtml), fragmented DASH, etc.
    if (object.value(QStringLiteral("has_drm")).toBool())
      continue;
    Format format;
    format.id = object.value(QStringLiteral("format_id")).toString();
    format.url = QUrl::fromEncoded(
        object.value(QStringLiteral("url")).toString().toUtf8(),
        QUrl::StrictMode);
    // Only web URLs reach mpv's EDL: yt-dlp's output is YouTube's answer,
    // and a file:, edl: or other mpv protocol in it is not a YouTube stream.
    const QString url_scheme = format.url.scheme().toLower();
    if (format.id.isEmpty() || !format.url.isValid() ||
        (url_scheme != QLatin1String("https") && url_scheme != QLatin1String("http")))
      continue;
    format.progressive = protocol.startsWith(QLatin1String("http"));
    format.vcodec = object.value(QStringLiteral("vcodec")).toString();
    format.acodec = object.value(QStringLiteral("acodec")).toString();
    format.height = object.value(QStringLiteral("height")).toInt();
    format.fps = numberOr(object.value(QStringLiteral("fps")), 0.0);
    format.tbr = numberOr(object.value(QStringLiteral("tbr")), 0.0);
    format.abr = numberOr(object.value(QStringLiteral("abr")), format.tbr);
    format.languagePreference =
        object.value(QStringLiteral("language_preference")).toInt(-1);
    // yt-dlp spells absence "none"; a missing field means unknown, decided
    // from the other facts it did report.
    format.hasVideo = format.vcodec.isEmpty() ? format.height > 0
                                              : format.vcodec != QLatin1String("none");
    format.hasAudio = format.acodec.isEmpty()
                          ? object.value(QStringLiteral("audio_channels")).toInt() > 0
                          : format.acodec != QLatin1String("none");
    if (format.hasVideo && format.hasAudio)
      combined.push_back(format);
    else if (format.hasVideo)
      video_only.push_back(format);
    else if (format.hasAudio)
      audio_only.push_back(format);
  }

  Selection selection;
  selection.videoId = root.value(QStringLiteral("id")).toString();
  // The id names cache files and work directories; only a real video id may.
  if (!validVideoId(selection.videoId))
    return fail(QStringLiteral("yt-dlp returned no valid video id."));
  selection.title = root.value(QStringLiteral("title")).toString();
  selection.durationSeconds = numberOr(root.value(QStringLiteral("duration")), 0.0);
  selection.live = root.value(QStringLiteral("is_live")).toBool();

  if (!selection.live) {
    for (const auto &entry : root.value(QStringLiteral("chapters")).toArray()) {
      const auto chapter = entry.toObject();
      const double start = chapter.value(QStringLiteral("start_time")).toDouble(-1);
      if (!(start >= 0.0 && start < 1.0e9)) continue;
      selection.chapters.push_back({static_cast<std::int64_t>(start * 1.0e9),
          media::chapters::sanitizeTitle(chapter.value(QStringLiteral("title")).toString().toStdString())});
      if (selection.chapters.size() == media::chapters::kMaximumChapters) break;
    }
    media::chapters::finalizeChapters(&selection.chapters);
  }

  const Format *best_combined = bestVideo(combined, cap);
  const Format *best_video = bestVideo(video_only, cap);
  const Format *best_audio = bestAudio(audio_only);
  if (best_combined != nullptr && best_combined->height <= cap)
    selection.combinedFormatId = best_combined->id;

  std::vector<Format> native_video;
  for (const Format &format : video_only) {
    if (videoCodecRank(format.vcodec) <= 1 && format.progressive)
      native_video.push_back(format);
  }
  std::vector<Format> native_audio;
  for (const Format &format : audio_only) {
    if (isAac(format.acodec) && format.progressive &&
        (best_audio == nullptr ||
         format.languagePreference == best_audio->languagePreference))
      native_audio.push_back(format);
  }
  const Format *cache_video = bestVideo(native_video, cap);
  const Format *cache_audio = bestAudio(native_audio);
  if (cache_video != nullptr && cache_audio != nullptr)
    selection.nativeCacheFormat = cache_video->id + QLatin1Char('+') + cache_audio->id;

  // A combined stream is "good enough" when separate streams would not be
  // taller -- one connection, and no muxing at all.
  const bool use_combined =
      best_combined != nullptr &&
      (best_video == nullptr || best_audio == nullptr ||
       !betterVideo(*best_video, *best_combined, cap) ||
       best_video->height == best_combined->height);
  if (use_combined) {
    selection.primaryFormatId = best_combined->id;
    selection.primaryUrl = best_combined->url;
    selection.primaryHeight = best_combined->height;
  } else if (best_video != nullptr && best_audio != nullptr) {
    selection.primaryFormatId = best_video->id;
    selection.primaryUrl = best_video->url;
    selection.primaryHeight = best_video->height;
    selection.audioFormatId = best_audio->id;
    selection.audioUrl = best_audio->url;
  } else if (best_audio != nullptr) {
    selection.primaryFormatId = best_audio->id;
    selection.primaryUrl = best_audio->url;
  } else if (best_video != nullptr) {
    selection.primaryFormatId = best_video->id;
    selection.primaryUrl = best_video->url;
    selection.primaryHeight = best_video->height;
  } else {
    return fail(QStringLiteral("yt-dlp found no playable format for this video."));
  }
  return selection;
}

QByteArray edlDocument(const QUrl &video, const QUrl &audio) {
  // !new_stream muxes each stream as its own track set; !no_clip keeps the
  // whole source rather than clipping to a segment (mpv's own ytdl_hook
  // builds the same shape). Supported by mpv 0.30 and later, so by both the
  // bundled 0.36 fallback and current releases.
  QByteArray document = QByteArrayLiteral("# mpv EDL v0\n");
  for (const QUrl &url : {video, audio}) {
    if (url.isEmpty())
      continue;
    document += QByteArrayLiteral("!new_stream\n!no_clip\n");
    document += escapedEdlEntry(url) + '\n';
  }
  return document;
}

std::uintmax_t downloadBytes(const QByteArray &json, const QString &format) {
  const QStringList ids = format.split(QLatin1Char('+'));
  double bytes = 0.0;
  const QJsonObject root = QJsonDocument::fromJson(json).object();
  for (const QJsonValue &value : root.value(QStringLiteral("formats")).toArray()) {
    const QJsonObject object = value.toObject();
    if (ids.contains(object.value(QStringLiteral("format_id")).toString()))
      bytes += std::max(0.0, object.value(QStringLiteral("filesize"))
                                 .toDouble(object.value(QStringLiteral("filesize_approx")).toDouble()));
  }
  return static_cast<std::uintmax_t>(bytes);
}

std::vector<std::filesystem::path>
chooseEvictions(std::vector<CacheEntry> entries, const CacheLimits &limits,
                std::chrono::system_clock::time_point now) {
  std::sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) {
    return a.lastAccess != b.lastAccess ? a.lastAccess < b.lastAccess
                                        : a.path < b.path;
  });
  std::vector<std::filesystem::path> evicted;
  std::uintmax_t total = 0;
  std::vector<const CacheEntry *> survivors;
  for (const CacheEntry &entry : entries) {
    if (!entry.inUse &&
        (now - entry.lastAccess > limits.maxAge || entry.size > limits.maxBytes)) {
      evicted.push_back(entry.path);
      continue;
    }
    total += entry.size;
    survivors.push_back(&entry);
  }
  // Oldest first, so this walk is least-recently-used order.
  for (const CacheEntry *entry : survivors) {
    if (total <= limits.maxBytes)
      break;
    if (entry->inUse)
      continue;
    evicted.push_back(entry->path);
    total -= entry->size;
  }
  return evicted;
}

} // namespace wam::qt::youtube
