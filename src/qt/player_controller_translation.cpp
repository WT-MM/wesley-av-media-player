#include "player_controller.hpp"

#include "app_settings.hpp"
#include "audio_tracks.hpp"
#include "caption_languages.hpp"
#include "media_url.hpp"
#include "mpv_video_item.hpp"
#include "subtitle_sources.hpp"
#include "test_seams.hpp"
#include "translation/apple_translator.hpp"

#include <QCoreApplication>
#include <QQuickWindow>

#include <stdexcept>

// Translating captions as they are made, and subtitles that exist already.
// Both are caption jobs (src/caption_service.hpp); what is here chooses the
// languages and turns the result into a track.

namespace wam::qt {
namespace {

QVariantMap languageEntry(const char *code, const char *name) {
  return {{QStringLiteral("code"), QLatin1StringView(code)}, {QStringLiteral("name"), QLatin1StringView(name)}};
}

QString nameOf(const std::string &code) {
  return QString::fromStdString(::wam::captionLanguageName(code));
}

// "English, translated from Spanish".
QString translationLabel(const ::wam::CaptionTranslation &translation) {
  return nameOf(translation.to) + QStringLiteral(", translated from ") + nameOf(translation.from);
}

// The language a subtitle track says it is in: its tag, or the one in its
// file's name ("movie.es.srt"). Empty when neither does.
std::string subtitleLanguage(const SubtitleSources::Source &source) {
  QString tag = source.language;
  if (tag.isEmpty() || tag == QLatin1String("und"))
    tag = QString::fromStdString(source.filePath.stem().extension().string()).mid(1);
  if (tag.startsWith(QLatin1String("zh-Hant"), Qt::CaseInsensitive) ||
      tag.compare(QLatin1String("zh-TW"), Qt::CaseInsensitive) == 0)
    return "zh-TW";
  return SubtitleSources::isSidecarTag(tag) ? captionLanguageFromTag(tag).toStdString() : std::string();
}

} // namespace

std::filesystem::path PlayerController::translationLibrary() {
  return std::filesystem::path(QCoreApplication::applicationDirPath().toStdString()) /
         "../Frameworks/libwam-translation.dylib";
}

std::shared_ptr<::wam::Translator> PlayerController::systemTranslator() {
  if (testSeams() != nullptr && testSeams()->translator)
    return testSeams()->translator;
  static const auto system = [] {
    const auto library = translationLibrary();
    return ::wam::appleTranslationExists(library) ? ::wam::appleTranslator(library) : nullptr;
  }();
  return system;
}

QVariantList PlayerController::translationLanguages() {
  QVariantList list;
  for (const auto &language : ::wam::kTranslationLanguages)
    list.append(languageEntry(language.code, language.name));
  return list;
}

QVariantList PlayerController::captionTranslations() const {
  const QString chosen = captionLanguage();
  const std::string spoken = (chosen.isEmpty() ? detectedCaptionLanguage() : chosen).toStdString();
  const bool text = translator_ && (spoken.empty() || ::wam::appleTranslates(spoken));
  QVariantList list{languageEntry("", "Off")};
  for (const auto &language : ::wam::kTranslationLanguages)
    if ((text || std::string_view(language.code) == "en") && ::wam::baseLanguage(language.code) != spoken)
      list.append(languageEntry(language.code, language.name));
  return list;
}

QString PlayerController::captionTranslationNote() const {
  const QString chosen = captionLanguage();
  const std::string spoken = (chosen.isEmpty() ? detectedCaptionLanguage() : chosen).toStdString();
  if (!translator_) {
#ifdef Q_OS_MACOS
    const auto reason = ::wam::systemHasAppleTranslation()
                            ? QStringLiteral("because part of this copy of WAM is missing")
                            : QStringLiteral("before macOS 26");
#else
    const auto reason = QStringLiteral("on this system");
#endif
    return (spoken == "en" ? QStringLiteral("English speech cannot be translated %1.")
                           : QStringLiteral("Only a rough English translation is possible %1."))
        .arg(reason);
  }
  if (!spoken.empty() && !::wam::appleTranslates(spoken))
    return QStringLiteral("Only a rough English translation is possible for %1.").arg(nameOf(spoken));
  return {};
}

QString PlayerController::captionTranslation() const {
  const QString wanted = settings_ ? settings_->captionTranslation() : QString();
  for (const QVariant &each : captionTranslations())
    if (each.toMap().value(QStringLiteral("code")) == wanted)
      return wanted;
  return {};
}

QString PlayerController::translationObstacle() const {
  if (!translator_)
#ifdef Q_OS_MACOS
    return ::wam::systemHasAppleTranslation()
               ? QStringLiteral("The part of WAM that translates is missing. Installing WAM again adds it")
               : QStringLiteral("Translating subtitles needs macOS 26 or later");
#else
    return QStringLiteral("Translating subtitles needs a Mac with macOS 26 or later");
#endif
  const auto *source = subtitles_ ? subtitles_->find(subtitles_->activeId()) : nullptr;
  if (!source)
    return QStringLiteral("Turn on the subtitles to translate first");
  if (source->isBitmap())
    return QStringLiteral("These subtitles are pictures, not text, so they cannot be translated");
  if (source->closedCaptions)
    return QStringLiteral("Closed captions arrive as they are shown, so they cannot be translated");
  if (captioning())
    return translatingSubtitles() ? QStringLiteral("Subtitles are being translated now")
                                  : QStringLiteral("Captions are being generated now");
  return {};
}

void PlayerController::bindTranslation(::wam::CaptionRequest &request, const QUrl &media) {
  const auto bridge = translation_bridge_ = addLiveTrack(media);
  request.translator = translator_;
  request.playhead = [playhead = playhead_] { return playhead->load(std::memory_order_relaxed); };
  request.translated = [bridge](std::vector<media::subtitles::Cue> cues,
                                const ::wam::CaptionTranslation &translation) {
    bridge->publish({std::make_shared<const std::vector<media::subtitles::Cue>>(std::move(cues)),
                     translation.complete, translationLabel(translation),
                     QString::fromStdString(translation.to), translation.saved});
  };
}

void PlayerController::translateSubtitles(const QString &to) {
  if (const QString obstacle = translationObstacle(); !obstacle.isEmpty()) {
    setLastNotice(obstacle + QLatin1Char('.'));
    return;
  }
  const SubtitleSources::Source source = *subtitles_->find(subtitles_->activeId());
  // Made before, for this track: it only has to be shown.
  for (const Translation &made : translations_)
    if (made.to == to && made.from.matches(source))
      if (const int id = subtitles_->idForGenerated(made.key); id != SubtitleSources::kOffId)
        return selectSubtitleTrack(id);

  ::wam::CaptionRequest request;
  request.options.language = subtitleLanguage(source);
  request.translate_to = to.toStdString();
  if (request.options.language == request.translate_to) {
    setLastNotice(QStringLiteral("These subtitles are already in %1.").arg(nameOf(request.options.language)));
    return;
  }
  if (source.mpvSid > 0 && source.origin == SubtitleSources::Origin::Embedded && !source.generatedCues) {
    // mpv keeps the text to itself. FFmpeg numbers the same streams in the
    // same order.
    const auto input = localPath(source_);
    if (!input) {
      setLastNotice(QStringLiteral("Save this video on this computer first, then translate its subtitles."));
      return;
    }
    int stream = 0;
    for (const auto &each : subtitles_->sources()) {
      if (each.id == source.id)
        break;
      stream += each.origin == SubtitleSources::Origin::Embedded;
    }
    request.subtitles = [input = *input, stream](const ::wam::detail::CancellationFlag &cancellation) {
      auto parsed = media::subtitles::parseSubRip(::wam::readSubtitleStream(input, stream, cancellation));
      media::subtitles::finalizeCues(&parsed.cues, false);
      return std::move(parsed.cues);
    };
  } else {
    request.subtitles = [source](const ::wam::detail::CancellationFlag &cancellation)
        -> std::vector<media::subtitles::Cue> {
      if (source.generatedCues)
        return *source.generatedCues;
      auto load = SubtitleSources::readCues(source, {&cancellation, [](const void *flag) noexcept {
        return static_cast<const ::wam::detail::CancellationFlag *>(flag)->requested();
      }});
      if (!load.ok && !load.cancelled)
        throw std::runtime_error(load.error.empty() ? "The subtitle track could not be read." : load.error);
      return std::move(load.cues);
    };
  }
  bindTranslation(request, source_);
  if (!caption_service_->start(std::move(request))) {
    translation_bridge_.reset();
    showError(QStringLiteral("Another caption task is already running."));
    return;
  }
  translations_.push_back({source, to, translation_bridge_->key});
  showError({});
  setCaptionStatus(QStringLiteral("Reading the subtitles…"));
  caption_job_ = CaptionJob{localPath(source_).value_or(std::filesystem::path()), source_, active_audio_track_};
  caption_job_->translates = source;
  emit captioningChanged();
  startWorkPolling();
}

// What a translation leaves when its job has ended: the whole track, or none.
void PlayerController::settleTranslation(const std::optional<SubtitleSources::Source> &from) {
  if (!translation_bridge_ || !subtitles_)
    return;
  bool complete = false;
  {
    std::lock_guard lock(translation_bridge_->mutex);
    complete = translation_bridge_->latest && translation_bridge_->latest->committed;
  }
  if (complete)
    return;
  const int id = subtitles_->idForGenerated(translation_bridge_->key);
  const bool shown = id != SubtitleSources::kOffId && subtitles_->activeId() == id;
  translation_bridge_.reset();
  if (id == SubtitleSources::kOffId)
    return;
  subtitles_->removeSource(id);
  if (shown)
    selectSubtitleTrack(from ? subtitles_->remap(*from)
                             : caption_live_bridge_ ? subtitles_->idForGenerated(caption_live_bridge_->key)
                                                    : SubtitleSources::kOffId);
  emit subtitleTracksChanged();
}

void PlayerController::askForLanguagePack(const std::string &from, const std::string &to) {
  // Apple's own question goes on the window that is translating. Nobody
  // answers it in a scripted launch.
  QQuickWindow *const window = video_item_ ? video_item_->window() : nullptr;
  if (testSeams() == nullptr && window == nullptr)
    return; // It waits for its window.
  caption_job_->pack_prompted = true;
  if (testSeams() != nullptr)
    return caption_service_->respondToDownload(false);
  ::wam::showTranslationDownload(translationLibrary(), window->winId(), from, to,
                                 [controller = QPointer<PlayerController>(this)] {
                                   if (controller)
                                     controller->caption_service_->respondToDownload(true);
                                 });
}

} // namespace wam::qt
