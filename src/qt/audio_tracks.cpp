#include "qt/audio_tracks.hpp"

#include "caption_languages.hpp"
#include "media/chapters.hpp"
#include "qt/media_info.hpp"

#include <QLocale>
#include <QMetaObject>

#include <thread>
#include <utility>

namespace wam::qt {

QString audioCodecName(const QString &codec) {
  QString c = codec.trimmed().toLower();
  if (c.startsWith(QLatin1String("a_")))
    c = c.mid(2);
  struct Row {
    const char *prefix;
    const char *name;
  };
  // First match wins, so the longer prefixes come first (eac3 before ac3,
  // pcm_ before the fourcc rows).
  static constexpr Row kRows[] = {
      {"eac3", "E-AC-3"},   {"ec-3", "E-AC-3"},       {"e-ac-3", "E-AC-3"},
      {"ac3", "AC-3"},      {"ac-3", "AC-3"},         {"aac", "AAC"},
      {"mp4a", "AAC"},      {"mpeg/l3", "MP3"},       {"mp3", "MP3"},
      {".mp3", "MP3"},      {"mpeg/l2", "MP2"},       {"mp2", "MP2"},
      {"opus", "Opus"},     {"flac", "FLAC"},         {"vorbis", "Vorbis"},
      {"alac", "Apple Lossless"}, {"truehd", "Dolby TrueHD"}, {"mlp", "MLP"},
      {"dts", "DTS"},       {"pcm", "PCM"},           {"lpcm", "PCM"},
      {"sowt", "PCM"},      {"twos", "PCM"},          {"wmav", "WMA"},
      {"wma", "WMA"},       {"adpcm", "ADPCM"},
  };
  for (const Row &row : kRows)
    if (c.startsWith(QLatin1String(row.prefix)))
      return QString::fromLatin1(row.name);
  return {};
}

namespace {

QString clean(const QString &text) {
  return QString::fromStdString(
      media::chapters::sanitizeTitle(text.toStdString()));
}

// "English" for "eng"/"en"; the code itself when Qt does not know it; empty
// for "und" and blanks.
QString languageName(const QString &code) {
  const QString c = clean(code).toLower();
  if (c.isEmpty() || c == QLatin1String("und") || c == QLatin1String("mis") ||
      c == QLatin1String("zxx") || c.size() > 16)
    return {};
  const QLocale::Language language = QLocale::codeToLanguage(c);
  if (language == QLocale::AnyLanguage || language == QLocale::C)
    return c;
  return QLocale::languageToString(language);
}

} // namespace

int trackLanguageRank(const QString &language, const QStringList &uiLanguages) {
  const auto code = language.section(QLatin1Char('-'), 0, 0);
  const auto wanted = QLocale::codeToLanguage(code);
  if (wanted != QLocale::AnyLanguage && wanted != QLocale::C)
    for (qsizetype i = 0; i < uiLanguages.size(); ++i)
      if (QLocale(uiLanguages[i]).language() == wanted)
        return static_cast<int>(i);
  return static_cast<int>(uiLanguages.size());
}

QString captionLanguageFromTag(const QString &tag) {
  const auto language =
      QLocale::codeToLanguage(tag.section(QLatin1Char('-'), 0, 0).toLower());
  if (language == QLocale::AnyLanguage || language == QLocale::C)
    return {};
  const QString code = QLocale::languageToCode(language);
  // The four Whisper names its own way.
  for (const auto &[qt, whisper] : {std::pair{"nb", "no"}, std::pair{"jv", "jw"}, std::pair{"fil", "tl"},
                                    std::pair{"iw", "he"}})
    if (code == QLatin1StringView(qt))
      return QLatin1StringView(whisper);
  return ::wam::findLanguage(std::begin(::wam::kCaptionLanguages), std::end(::wam::kCaptionLanguages),
                             code.toStdString())
             ? code
             : QString();
}

QString audioTrackLabel(int ordinal, const QString &language,
                        const QString &title, const QString &codec,
                        unsigned channels) {
  QString label = QStringLiteral("Track %1").arg(ordinal + 1);
  const QString name = clean(title);
  const QString tongue = languageName(language);
  if (!name.isEmpty() && !tongue.isEmpty() && name.compare(tongue, Qt::CaseInsensitive) != 0)
    label += QStringLiteral(": ") + name + QStringLiteral(" (") + tongue + QLatin1Char(')');
  else if (!name.isEmpty())
    label += QStringLiteral(": ") + name;
  else if (!tongue.isEmpty())
    label += QStringLiteral(": ") + tongue;
  QString format = audioCodecName(codec);
  // Mono/Stereo/5.1 without the "(6 channels)" Media Info spells out.
  QString layout = channels > 32 ? QString() : media_info::channelLayout(channels);
  if (const qsizetype open = layout.indexOf(QLatin1String(" (")); open > 0)
    layout.truncate(open);
  if (!layout.isEmpty())
    format += (format.isEmpty() ? QString() : QStringLiteral(" ")) + layout;
  if (!format.isEmpty())
    label += QStringLiteral(" — ") + format;
  return label;
}

AudioTrackList::AudioTrackList(QObject *parent) : QObject(parent) {}

AudioTrackList::~AudioTrackList() { cancelLoad(); }

void AudioTrackList::cancelLoad() {
  read_.cancel();
  if (cancel_)
    cancel_->store(true, std::memory_order_relaxed);
  cancel_.reset();
}

void AudioTrackList::reset(const std::optional<std::filesystem::path> &file,
                           AudioTrackProbe probe) {
  cancelLoad();
  const bool had = !tracks_.empty() || ready_;
  tracks_.clear();
  ready_ = !file || probe == nullptr;
  if (had || ready_)
    emit changed();
  if (ready_)
    return;
  cancel_ = std::make_shared<std::atomic<bool>>(false);
  const media::CancellationToken token{
      cancel_.get(), [](const void *context) noexcept {
        return static_cast<const std::atomic<bool> *>(context)->load(
            std::memory_order_relaxed);
      }};
  read_.start(this, [path = *file, token, probe, keep = cancel_] {
    std::vector<AudioTrackInfo> tracks;
    try {
      tracks = probe(path, token);
    } catch (...) {
      tracks.clear();
    }
    if (tracks.size() > kMaximumAudioTracks)
      tracks.resize(kMaximumAudioTracks);
    return tracks;
  }, [this](auto tracks) {
    tracks_ = std::move(tracks);
    ready_ = true;
    emit changed();
  });
}

} // namespace wam::qt
