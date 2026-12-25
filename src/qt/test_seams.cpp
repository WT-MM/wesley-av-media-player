#include "test_seams.hpp"

#include "audio_output.hpp"
#include "editor_controller.hpp"
#include "macos_window_chrome.hpp"
#include "mpv_video_item.hpp"
#include "native_benchmark_telemetry.hpp"
#include "qt/native_playback_owner.hpp"
#include "platform/macos/native_embedding_support.hpp"
#include "now_playing.hpp"
#include "play_queue_controller.hpp"
#include "player_controller.hpp"
#include "window_manager.hpp"

#include <QAccessible>
#include <QAbstractItemModel>
#include <mach/mach.h>
#include <sys/resource.h>
#include <chrono>
#include <mutex>
#include <QCoreApplication>
#include <QMetaEnum>
#include <QDebug>
#include <QElapsedTimer>
#include <QFont>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QKeyEvent>
#include <QNativeGestureEvent>
#include <QPointingDevice>
#include <QKeySequence>
#include <QQmlListReference>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickWindow>
#include <QProcess>
#include <QRegularExpression>
#include <QSettings>
#include <QStyleHints>
#include <QScreen>
#include <QTimer>
#include <QVariantMap>
#include <QWheelEvent>
#include <qpa/qwindowsysteminterface.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <vector>
#include <utility>

namespace wam::qt {

// Fault injection through the real owner/router notification and recovery
// boundaries (the `nativefail` verb).
struct NativePlaybackOwnerTestAccess {
  static bool hasDrawnAt(NativePlaybackOwner &owner, double seconds) {
    const auto frame = owner.nativeMetrics();
    return frame.videoValid && frame.drawnFrames && frame.clockValid && std::abs(frame.mediaSeconds - seconds) < 0.04;
  }
  static double audioPosition(NativePlaybackOwner &owner) {
    const auto sample = owner.nativeMetrics();
    return sample.clockValid && sample.audioValid ? sample.mediaSeconds : -1000.0;
  }
  static void fail(NativePlaybackOwner &owner) {
    const auto snapshot = owner.routeSnapshot();
    owner.consumeLifecycle(native_protocol::Failed{
        {snapshot.attempt, snapshot.serial}, native_protocol::FailureReason::Protocol}, false);
  }
};
class PlayerControllerTestAccess {
public:
  static bool previewPending(PlayerController &player) {
    const auto *scrub = player.nativeScrub();
    return scrub != nullptr && scrub->in_flight_preview.has_value();
  }

  static bool hasPausedFrameAt(PlayerController &player, double seconds) {
    if (!player.paused() || player.loading()) return false;
    if (player.playingNatively())
      return NativePlaybackOwnerTestAccess::hasDrawnAt(static_cast<NativePlaybackOwner &>(*player.native_), seconds);
    const auto frame = player.mpvEngine().metrics();
    return frame.drawnFrames && frame.hasClock && std::abs(frame.mediaSeconds - seconds) < 0.04;
  }

  static void failNative(PlayerController &player) {
    if (player.native_)
      NativePlaybackOwnerTestAccess::fail(static_cast<NativePlaybackOwner &>(*player.native_));
  }
  // What mpv itself holds for a property (-1000 when it has none), so a
  // round proves the value reached the engine, not just the controller.
  static double mpvDouble(const PlayerController &player, const char *name) {
    return player.mpv_.doubleProperty(name).value_or(-1000.0);
  }
  static double avSync(const PlayerController &player) {
    if (!player.nativeRouteActive()) return mpvDouble(player, "avsync");
    const auto *frame = std::get_if<PlayerController::NativeFrame>(&player.native_frame_);
    const auto clock = NativePlaybackOwnerTestAccess::audioPosition(
        static_cast<NativePlaybackOwner &>(*player.native_));
    return frame ? clock - frame->start : -1000.0;
  }
  static QString mpvString(const PlayerController &player, const char *name) {
    return player.mpv_.stringProperty(name).value_or(QString());
  }
};

namespace {

// One report line in two renderings: the `WAM_TEST_<TAG> key=value ...` text
// line existing harnesses parse, then the same fields as one JSON record
// ({"record":"test_<tag>", ...}) for tests/support/wam_launch.py.
class Report {
public:
  explicit Report(QLatin1StringView tag) : tag_(tag) {}
  Report(const Report &) = delete;
  Report &operator=(const Report &) = delete;
  ~Report() {
    QString line = QStringLiteral("WAM_TEST_") + tag_;
    QJsonObject record{{QStringLiteral("record"), QStringLiteral("test_") + QString(tag_).toLower()}};
    for (const auto &[key, text, json] : fields_) {
      line += QLatin1Char(' ') + key + QLatin1Char('=') + text;
      record.insert(key, json);
    }
    qInfo().noquote() << line;
    qInfo().noquote() << QJsonDocument(record).toJson(QJsonDocument::Compact);
  }

  Report &add(const char *key, const QString &text, const QJsonValue &json) {
    fields_.push_back({QString::fromLatin1(key), text, json});
    return *this;
  }
  Report &add(const char *key, const QString &value) { return add(key, value, value); }
  Report &add(const char *key, int value) { return add(key, QString::number(value), value); }
  Report &add(const char *key, qint64 value) { return add(key, QString::number(value), value); }
  Report &add(const char *key, bool value) { return add(key, value ? 1 : 0); }
  // QString::arg's default rendering, which the text format has always used.
  Report &add(const char *key, double value) { return add(key, QStringLiteral("%1").arg(value), value); }
  Report &add(const char *key, double value, int decimals) {
    return add(key, QString::number(value, 'f', decimals), value);
  }

private:
  struct Field {
    QString key;
    QString text;
    QJsonValue json;
  };
  QLatin1StringView tag_;
  std::vector<Field> fields_;
};

// QML state read by name. -1 when the window, object or property is missing.
int rootFlag(const PlayerWindow *window, const char *name) {
  const QObject *root = window != nullptr ? window->qmlRoot() : nullptr;
  if (root == nullptr)
    return -1;
  const QVariant value = root->property(name);
  return value.isValid() ? (value.toBool() ? 1 : 0) : -1;
}

int childFlag(const PlayerWindow *window, const char *child, const char *name) {
  const QObject *root = window != nullptr ? window->qmlRoot() : nullptr;
  const QObject *item = root != nullptr ? root->findChild<QObject *>(QString::fromLatin1(child)) : nullptr;
  if (item == nullptr)
    return -1;
  const QVariant value = item->property(name);
  return value.isValid() ? (value.toBool() ? 1 : 0) : -1;
}

// The exact display size the controller holds, as its own line.
void reportExactGeometry(const PlayerController &player) {
  const auto exact = player.exactVideoDisplaySize();
  if (exact.empty())
    return;
  const auto aspect = media::displayAspect(exact);
  const auto ratio = [](auto numerator, auto denominator) {
    return QStringLiteral("%1/%2").arg(numerator).arg(denominator);
  };
  const QString width = ratio(exact.width.numerator, exact.width.denominator);
  const QString height = ratio(exact.height.numerator, exact.height.denominator);
  const QString aspectText = ratio(aspect.numerator, aspect.denominator);
  const QString physical = QStringLiteral("%1x%2")
                               .arg(media::displayPhysicalPixels(exact.width))
                               .arg(media::displayPhysicalPixels(exact.height));
  Report(QLatin1StringView("EXACT_GEOMETRY"))
      .add("width", width).add("height", height).add("aspect", aspectText)
      .add("actual_physical", physical);
}

// The video size the window's geometry works from, read off the QML root, so
// a round can prove the number reached the aspect lock even while QML
// suppresses the aspect snap (windowChrome.benchmarkMode).
QString videoNaturalSize(const PlayerWindow *window) {
  const QObject *root = window != nullptr ? window->qmlRoot() : nullptr;
  const QVariant value = root != nullptr ? root->property("videoNaturalSize") : QVariant();
  if (!value.isValid())
    return QStringLiteral("?");
  const QSizeF size = value.toSizeF();
  return QStringLiteral("%1x%2").arg(size.width(), 0, 'f', 0).arg(size.height(), 0, 'f', 0);
}

// Qt.labs.platform exposes `menus` and `items` only as QQmlListProperty, so
// the walk goes through QQmlListReference.
// Look up a visible native menu command, including items in submenus.
// A nonempty `only` limits the match to the submenu of that title.
QObject *menuItemWithLabel(QObject *menu, const QString &label, const QString &only = {}) {
  const QQmlListReference items(menu, "items");
  for (qsizetype i = 0; i < items.count(); ++i) {
    QObject *item = items.at(i);
    if (!item || !item->property("visible").toBool()) continue;
    if (QObject *child = item->property("subMenu").value<QObject *>()) {
      const bool inside = only.isEmpty() || child->property("title").toString() == only;
      if (QObject *match = menuItemWithLabel(child, label, inside ? QString() : only)) return match;
    } else if (only.isEmpty() && item->property("text").toString().startsWith(label)) {
      return item;
    }
  }
  return nullptr;
}

void reportMenus(const WindowManager &windows) {
  QObject *bar = windows.menuBarObject();
  if (bar == nullptr) {
    qInfo().noquote() << QStringLiteral("WAM_TEST_MENU none");
    return;
  }
  const QQmlListReference menus(bar, "menus");
  if (!menus.isValid()) {
    qInfo().noquote() << QStringLiteral("WAM_TEST_MENU unreadable");
    return;
  }
  // A submenu is its own MENU line, titled "Parent > Child", after its parent.
  std::vector<std::pair<QObject *, QString>> pending;
  for (qsizetype menuIndex = 0; menuIndex < menus.count(); ++menuIndex)
    pending.emplace_back(menus.at(menuIndex), QString());
  for (std::size_t next = 0; next < pending.size(); ++next) {
    QObject *menu = pending[next].first;
    if (menu == nullptr || !menu->property("visible").toBool())
      continue;
    const QString title = pending[next].second.isEmpty()
                              ? menu->property("title").toString()
                              : pending[next].second;
    QStringList items;
    const QQmlListReference entries(menu, "items");
    for (qsizetype itemIndex = 0; entries.isValid() && itemIndex < entries.count(); ++itemIndex) {
      QObject *item = entries.at(itemIndex);
      if (item == nullptr)
        continue;
      const QVariant text = item->property("text");
      if (!text.isValid() || !item->property("visible").toBool())
        continue;
      QString label = text.toString();
      if (label.isEmpty())
        label = QStringLiteral("-");
      if (item->property("checkable").toBool())
        label = (item->property("checked").toBool() ? QStringLiteral("[x] ") : QStringLiteral("[ ] ")) + label;
      if (!item->property("enabled").toBool())
        label += QStringLiteral(" (disabled)");
      items.append(label);
      if (QObject *sub = item->property("subMenu").value<QObject *>())
        pending.emplace_back(sub, title + QStringLiteral(" > ") + sub->property("title").toString());
    }
    Report(QLatin1StringView("MENU"))
        .add("title", title)
        .add("enabled", menu->property("enabled").toBool())
        .add("items", QLatin1Char('[') + items.join(QStringLiteral(" | ")) + QLatin1Char(']'),
             QJsonArray::fromStringList(items));
  }
}

void reportWindows(const WindowManager &windows) {
  const auto workers = macos::NativeEmbeddingSupport::softwareWorkers();
  Report(QLatin1StringView("SOFTWARE_WORKERS"))
      .add("active", qint64(workers.active)).add("pending", qint64(workers.pending))
      .add("peak", qint64(workers.peak)).add("bytes", qint64(workers.bytes));
  const QList<PlayerWindow *> &open = windows.windows();
  Report(QLatin1StringView("WINDOWS")).add("count", int(open.size()));
  for (qsizetype position = 0; position < open.size(); ++position) {
    const PlayerWindow *window = open.at(position);
    const PlayerController *player = window->controller();
    if (player == nullptr)
      continue;
    const int index = int(position);
    QQuickWindow *quick = window->window();
    const QRect frame = quick != nullptr ? quick->geometry() : QRect();
    reportExactGeometry(*player);
    const auto *osd = window->qmlRoot()->findChild<QObject *>(QStringLiteral("volumeOsd"));
    // vivid/theater are what QML believes; vboost and dims are what AppKit
    // and CoreAnimation hold. A disagreement between them is the defect a
    // round has to see: vboost reads the display layer's attached filter (0 =
    // no display layer, i.e. the libmpv route), dims counts the overlay
    // windows on screen. `source` stays last: it is free text.
    Report(QLatin1StringView("WINDOW"))
        .add("idx", index)
        .add("media", player->hasMedia())
        .add("paused", player->paused())
        .add("playing", player->playing())
        .add("rate", player->rate())
        .add("step", windows.settings().seekStepSeconds())
        .add("hugs", windows.settings().windowHugsVideo())
        .add("pitch", player->preservePitch())
        .add("windowId", quick ? qint64(quick->winId()) : 0)
        .add("native", player->property("nativeRoute").toBool())
        .add("avsync", PlayerControllerTestAccess::avSync(*player), 4)
        .add("holdingPicture", childFlag(window, "trackSwitchPicture", "visible"))
        .add("osdText", osd ? osd->property("text").toString() : QString())
        .add("geom", QStringLiteral("%1x%2+%3+%4").arg(frame.width()).arg(frame.height())
                         .arg(frame.x()).arg(frame.y()))
        .add("volume", player->volume(), 4)
        .add("muted", player->muted())
        .add("gestures", windows.settings().scrollGesturesEnabled())
        .add("pos", player->position(), 4)
        .add("dur", player->duration(), 4)
        .add("chrome", rootFlag(window, "controlsRevealed"))
        .add("vfeedback", childFlag(window, "transport", "volumeFeedback"))
        .add("vnat", videoNaturalSize(window))
        .add("vmax", player->maximumVolume(), 4)
        .add("padded", rootFlag(window, "fillScreenPadded"))
        .add("fullscreen", quick != nullptr ? (quick->visibility() == QWindow::FullScreen ? 1 : 0) : -1)
        .add("osd", childFlag(window, "volumeOsd", "shown"))
        .add("tlalpha", quick != nullptr ? macos_window_chrome::titlebarControlsAlpha(quick) : -1.0, 3)
        .add("nsfs", quick != nullptr ? (macos_window_chrome::nativeFullScreen(quick) ? 1 : 0) : -1)
        .add("vivid", rootFlag(window, "vividActive"))
        .add("vboost", quick != nullptr ? macos_window_chrome::appliedVividBoost(quick) : -1.0, 3)
        .add("hdr", rootFlag(window, "sourceIsHdr"))
        .add("edr", quick != nullptr ? macos_window_chrome::screenEdrHeadroom(quick) : -1.0, 3)
        .add("theater", rootFlag(window, "theaterDimEnabled"))
        .add("dims", macos_window_chrome::theaterDimOverlayCount())
        .add("float", rootFlag(window, "floatOnTop"))
        .add("level", quick != nullptr ? macos_window_chrome::windowLevel(quick) : -1)
        .add("source", QFileInfo(player->source().toLocalFile()).fileName());

    Report(QLatin1StringView("DIALOG"))
        .add("idx", index).add("visible", rootFlag(window, "nativeDialogVisible"));

    // The window's play queue: entry file names, the playing index, repeat
    // mode (0 off, 1 one, 2 all), whether it is an explicit (dropped) queue
    // and whether its folder listing is still running.
    if (const PlayQueueController *queue = window->queue()) {
      QStringList names;
      for (int entry = 0; entry < queue->count(); ++entry)
        names.append(queue->titleAt(entry));
      Report(QLatin1StringView("QUEUE"))
          .add("idx", index)
          .add("count", queue->count())
          .add("current", queue->currentIndex())
          .add("repeat", queue->repeatMode())
          .add("explicit", queue->isExplicit())
          .add("scanning", queue->scanning())
          .add("autoadvance", windows.settings().autoAdvance())
          .add("entries", QLatin1Char('[') + names.join(QLatin1Char('|')) + QLatin1Char(']'),
               QJsonArray::fromStringList(names));
    }

    // Subtitles get their own line: track labels are free text. `text` is the
    // line on screen, read from the property the overlay binds.
    QStringList trackSummary;
    QJsonArray trackRecords;
    const QVariantList tracks = player->subtitleTracks();
    for (const QVariant &entry : tracks) {
      const QVariantMap track = entry.toMap();
      const int id = track.value(QStringLiteral("id")).toInt();
      const QString origin = track.value(QStringLiteral("origin")).toString();
      const QString label = track.value(QStringLiteral("label")).toString();
      trackSummary.append(QStringLiteral("%1:%2:%3").arg(id).arg(origin, label));
      trackRecords.append(QJsonObject{{QStringLiteral("id"), id},
                                      {QStringLiteral("origin"), origin},
                                      {QStringLiteral("label"), label}});
    }
    QString text = player->subtitleText();
    const QString escaped = QString(text).replace(QLatin1Char('\n'), QStringLiteral("\\n"));
    Report(QLatin1StringView("SUBTITLES"))
        .add("idx", index)
        .add("active", player->activeSubtitleTrack())
        .add("visible", player->captionsVisible())
        .add("count", int(tracks.size()))
        .add("text", QLatin1Char('[') + escaped + QLatin1Char(']'), text)
        .add("tracks", QLatin1Char('[') + trackSummary.join(QLatin1Char('|')) + QLatin1Char(']'), trackRecords)
        .add("mpvbitmap", PlayerControllerTestAccess::mpvString(*player, "sub-visibility") == QStringLiteral("yes"))
        .add("bitmap", player->subtitleBitmapVisible())
        .add("bitmaprect",
             QStringLiteral("%1,%2,%3,%4")
                 .arg(player->subtitleBitmapX(), 0, 'f', 4).arg(player->subtitleBitmapY(), 0, 'f', 4)
                 .arg(player->subtitleBitmapWidth(), 0, 'f', 4).arg(player->subtitleBitmapHeight(), 0, 'f', 4),
             QJsonArray{player->subtitleBitmapX(), player->subtitleBitmapY(),
                        player->subtitleBitmapWidth(), player->subtitleBitmapHeight()})
        .add("delay", player->subtitleDelay(), 3);

    // Audio tracks: the Audio menu's labels, the playing one, each track's
    // native id (0 when unknown) and whether a native switch is in flight.
    QStringList audioLabels;
    QJsonArray audioIds;
    const QVariantList audio = player->audioTracks();
    for (int track = 0; track < int(audio.size()); ++track) {
      audioLabels.append(audio.at(track).toMap().value(QStringLiteral("label")).toString());
      audioIds.append(qint64(player->audioTrackNativeId(track)));
    }
    Report(QLatin1StringView("AUDIO"))
        .add("idx", index)
        .add("active", player->activeAudioTrack())
        .add("systemLanguage", QLocale::languageToCode(
            QLocale(QLocale::system().uiLanguages().value(0)).language(), QLocale::ISO639Part2T))
        .add("count", int(audio.size()))
        .add("switching", player->audioTrackSwitching())
        .add("delay", player->audioDelay(), 3)
        .add("delayok", player->audioDelayAvailable())
        .add("mpvdelay", PlayerControllerTestAccess::mpvDouble(*player, "audio-delay"), 3)
        .add("ids", QString::fromUtf8(QJsonDocument(audioIds).toJson(QJsonDocument::Compact)), audioIds)
        .add("labels", QLatin1Char('[') + audioLabels.join(QLatin1Char('|')) + QLatin1Char(']'),
             QJsonArray::fromStringList(audioLabels));

    // Chapters: the list the menu and scrubber show, and the current one.
    QJsonArray chapterStarts;
    QJsonArray chapterTitles;
    for (const QVariant &entry : player->chapters()) {
      const QVariantMap chapter = entry.toMap();
      chapterStarts.append(chapter.value(QStringLiteral("start")).toDouble());
      chapterTitles.append(chapter.value(QStringLiteral("title")).toString());
    }
    Report(QLatin1StringView("ABLOOP"))
        .add("idx", index)
        .add("a", player->loopStart(), 3)
        .add("b", player->loopEnd(), 3)
        .add("wraps", player->abLoopWraps())
        .add("pos", player->position(), 4);
    Report(QLatin1StringView("CHAPTERS"))
        .add("idx", index)
        .add("count", int(chapterStarts.size()))
        .add("current", player->currentChapter())
        .add("pos", player->position(), 4)
        .add("starts", QString::fromUtf8(QJsonDocument(chapterStarts).toJson(QJsonDocument::Compact)),
             chapterStarts)
        .add("titles", QString::fromUtf8(QJsonDocument(chapterTitles).toJson(QJsonDocument::Compact)),
             chapterTitles);
  }
}

// One synthetic wheel event per count through Qt's ordinary delivery, in the
// shape Qt's cocoa plugin delivers for a trackpad (angleDelta = 2 x
// pixelDelta; see src/qt/scroll_gesture.hpp).
void deliverWheel(QQuickWindow *window, QPointF fraction, QPoint pixelDelta, bool inverted,
                  Qt::ScrollPhase phase, int count) {
  if (window == nullptr || count <= 0)
    return;
  const QPointF local(window->width() * fraction.x(), window->height() * fraction.y());
  const QPointF global = window->position() + local;
  for (int emitted = 0; emitted < count; ++emitted) {
    // A real gesture carries ScrollBegin once and ScrollUpdate after it.
    const Qt::ScrollPhase step = (phase == Qt::ScrollBegin && emitted > 0) ? Qt::ScrollUpdate : phase;
    QWheelEvent event(local, global, pixelDelta, pixelDelta * 2, Qt::NoButton, Qt::NoModifier, step,
                      inverted, Qt::MouseEventSynthesizedByApplication);
    QCoreApplication::sendEvent(window, &event);
  }
}

void captureEditor(QQuickWindow *window, const QString &path, bool nativeLayers) {
  if (nativeLayers) {
    Report(QLatin1StringView("EDITOR_VIDEOGRAB"))
        .add("saved", macos_window_chrome::captureWindowToFile(window, path)).add("path", path);
  } else {
    const QImage image = window->grabWindow();
    Report(QLatin1StringView("EDITOR_GRAB"))
        .add("size", QStringLiteral("%1x%2").arg(image.width()).arg(image.height()))
        .add("saved", !image.isNull() && image.save(path)).add("path", path);
  }
}

struct VerbContext {
  WindowManager &windows;
  UrlResolver resolve;
  const QStringList &fields;

  [[nodiscard]] PlayerWindow *window() const {
    const QList<PlayerWindow *> &open = windows.windows();
    const int index = fields.size() > 1 ? fields.at(1).toInt() : 0;
    return index >= 0 && index < open.size() ? open.at(index) : nullptr;
  }
  [[nodiscard]] int index() const { return fields.size() > 1 ? fields.at(1).toInt() : 0; }
  // Everything after the first `skip` fields, rejoined so a path keeps its ':'.
  [[nodiscard]] QString tail(qsizetype skip) const { return fields.mid(skip).join(QLatin1Char(':')); }
  [[nodiscard]] double number(qsizetype field) const { return fields.value(field).toDouble(); }
};

void triggerAction(const VerbContext &c, const QString &name) {
  PlayerWindow *window = c.window();
  QVariant taken;
  if (window == nullptr ||
      !QMetaObject::invokeMethod(window->qmlRoot(), "triggerAction", Q_RETURN_ARG(QVariant, taken),
                                 Q_ARG(QVariant, name)) ||
      !taken.toBool())
    qCritical().noquote() << "WAM_TEST_WINDOW_SCRIPT: command not taken:" << name;
}

// An item by objectName anywhere under `root` in the visual tree (Repeater
// delegates are visual children only, so findChild misses them).
QQuickItem *findItem(QQuickItem *root, const QString &name) {
  if (root == nullptr) return nullptr;
  if (root->objectName() == name) return root;
  for (QQuickItem *child : root->childItems())
    if (QQuickItem *found = findItem(child, name)) return found;
  return nullptr;
}

int countClipDelegates(QQuickItem *root) {
  if (!root) return 0;
  if (root->objectName() == QLatin1String("editorTimelineClip")) return 1;
  int total = 0;
  for (auto *item : root->childItems()) total += countClipDelegates(item);
  return total;
}

// The editor verbs need the editor; a script that drives one before `editor`
// gets a named error, not a crash.
EditorController *editorOf(const VerbContext &c) {
  EditorController *editor = c.windows.editor();
  if (editor == nullptr)
    qCritical().noquote() << "WAM_TEST_WINDOW_SCRIPT: no editor for" << c.fields.join(QLatin1Char(':'));
  return editor;
}

// The editor's model as one line: every clip (seconds), the transport and
// what its viewer is showing.
void reportEditor(const EditorController &editor) {
  QJsonArray tracks;
  QStringList summary;
  for (const QVariant &track : editor.tracks()) {
    const QVariantMap map = track.toMap();
    QJsonArray clips;
    QStringList names;
    for (const QVariant &clip : map.value(QStringLiteral("clips")).toList()) {
      const QVariantMap c = clip.toMap();
      QJsonObject json = QJsonObject::fromVariantMap(c);
      json.insert("media", c.value("mediaId").toInt());
      json.insert("dur", c.value("duration").toDouble());
      json.insert("in", c.value("inPoint").toDouble());
      json.insert("out", c.value("outPoint").toDouble());
      clips.append(json);
      names.append(QStringLiteral("%1@%2+%3").arg(c.value("id").toInt()).arg(c.value("start").toDouble())
                       .arg(c.value("duration").toDouble()));
    }
    tracks.append(clips);
    QString switches;
    for (const char *flag : {"locked", "muted", "solo", "hidden"})
      if (map.value(QLatin1String(flag)).toBool())
        switches += QLatin1Char(flag[0]);
    summary.append(map.value(QStringLiteral("name")).toString() + switches + QLatin1Char('[') +
                   names.join(QLatin1Char(' ')) + QLatin1Char(']'));
  }
  const PlayerController *player = editor.previewPlayer();
  Report(QLatin1StringView("EDITOR"))
      .add("duration", editor.duration(), 4)
      .add("playhead", editor.playhead(), 4)
      .add("selected", editor.selectedClip())
      .add("undo", editor.canUndo())
      .add("redo", editor.canRedo())
      .add("dirty", editor.dirty())
      .add("media", int(editor.media().size()))
      .add("exporting", editor.exporting())
      .add("playing", editor.playing())
      .add("vsource", player != nullptr ? QFileInfo(player->source().toLocalFile()).fileName() : QString())
      .add("vpos", player != nullptr ? player->position() : -1.0, 4)
      .add("vpaused", player != nullptr ? player->paused() : true)
      .add("asource", editor.audioPlayer() != nullptr ? QFileInfo(editor.audioPlayer()->source().toLocalFile()).fileName() : QString())
      .add("apos", editor.audioPlayer() != nullptr ? editor.audioPlayer()->position() : -1.0, 3)
      .add("aplaying", editor.audioPlayer() != nullptr && editor.audioPlayer()->playing())
      .add("amedia", editor.audioPlayer() != nullptr && editor.audioPlayer()->hasMedia())
      .add("adur", editor.audioPlayer() != nullptr ? editor.audioPlayer()->duration() : -1.0, 3)
      .add("anative", editor.audioPlayer() != nullptr && editor.audioPlayer()->playingNatively())
      .add("tracks", summary.join(QLatin1Char(' ')), tracks)
      .add("selection", QString::number(editor.selection().size()), QJsonArray::fromVariantList(editor.selection()))
      .add("lanes", int(editor.audioPlayers().size()))
      .add("meter", editor.meterDb(), 1)
      .add("titles", int(editor.titleOverlays().size()))
      .add("composite", editor.composite().value(QStringLiteral("active")).toBool()
                            ? QStringLiteral("%1@%2").arg(editor.composite().value(QStringLiteral("top")).toInt())
                                  .arg(editor.composite().value(QStringLiteral("opacity")).toDouble(), 0, 'f', 3)
                            : QString())
      .add("active", editor.activePreview())
      .add("queue", [&editor] {
        QStringList states;
        for (const QVariant &job : editor.exportQueue())
          states.append(job.toMap().value(QStringLiteral("state")).toString());
        return states.join(QLatin1Char(','));
      }())
      .add("missing", int(editor.missingMedia().size()))
      .add("recovery", editor.recoveryAvailable())
      .add("markers", int(editor.markers().size()))
      .add("markin", editor.markIn(), 4)
      .add("markout", editor.markOut(), 4)
      .add("source", editor.sourceMedia())
      .add("sourceactive", editor.sourceActive())
      .add("spos", editor.sourcePosition(), 4)
      .add("sin", editor.sourceIn(), 4)
      .add("sout", editor.sourceOut(), 4)
      .add("ssource", editor.sourcePlayer() != nullptr ? QFileInfo(editor.sourcePlayer()->source().toLocalFile()).fileName() : QString())
      .add("smedia", editor.sourcePlayer() != nullptr && editor.sourcePlayer()->hasMedia())
      .add("dropped", int(editor.interchangeDropped().size()))
      .add("status", editor.status());
}

// The editor window's accessibility tree as an assistive client reaches it,
// in the record shape of feat/accessibility's `axtree` verb (role, name,
// container, checkable, value, valueText, actions...), so the same
// window_problems rules run over it (docs/ACCESSIBILITY.md, "Checking a new
// window"). Like the Cocoa bridge it prunes invisible/offscreen subtrees and
// flattens container roles. Named apart so the two branches can meet.
bool editorAxFlattens(QAccessible::Role role) {
  return role == QAccessible::NoRole || role == QAccessible::Client || role == QAccessible::Pane ||
         role == QAccessible::Border || role == QAccessible::ToolBar || role == QAccessible::Application ||
         role == QAccessible::Window;
}

void editorAxCollect(QAccessibleInterface *iface, const QString &container, QJsonArray &nodes) {
  for (int i = 0; i < iface->childCount(); ++i) {
    QAccessibleInterface *child = iface->child(i);
    if (child == nullptr || !child->isValid() || child->state().invisible || child->state().offscreen)
      continue;
    if (editorAxFlattens(child->role())) {
      editorAxCollect(child, container, nodes);
      continue;
    }
    const QAccessible::State state = child->state();
    const char *role = QMetaEnum::fromType<QAccessible::Role>().valueToKey(child->role());
    QJsonObject node{{"role", role != nullptr ? QString::fromLatin1(role) : QString::number(int(child->role()))},
                     {"name", child->text(QAccessible::Name)},
                     {"description", child->text(QAccessible::Description)},
                     {"container", container},
                     {"focusable", bool(state.focusable)},
                     {"disabled", bool(state.disabled)},
                     {"checkable", bool(state.checkable)},
                     {"checked", bool(state.checked)}};
    if (QObject *object = child->object()) {
      node.insert("type", QString::fromLatin1(object->metaObject()->className()));
      if (!object->objectName().isEmpty())
        node.insert("objectName", object->objectName());
      if (object->property("accessibleValueText").isValid())
        node.insert("valueText", object->property("accessibleValueText").toString());
    }
    if (QAccessibleValueInterface *value = child->valueInterface())
      node.insert("value", QJsonValue::fromVariant(value->currentValue()));
    if (QAccessibleActionInterface *actions = child->actionInterface())
      node.insert("actions", QJsonArray::fromStringList(actions->actionNames()));
    nodes.append(node);
    const QString name = child->text(QAccessible::Name);
    editorAxCollect(child, name.isEmpty() ? container : container + QLatin1Char('/') + name, nodes);
  }
}

struct Verb {
  QLatin1StringView name;
  void (*run)(const VerbContext &);
};

// WAM_TEST_WINDOW_SCRIPT verbs. `<i>` is a window's position in creation
// order. They drive the public WindowManager / controller / QML boundaries
// from inside the process, because driving them from outside means System
// Events and an accessibility grant, which steal focus and reset HIDIdleTime.
constexpr Verb kVerbs[] = {
    // new: create an empty window.
    {QLatin1StringView("new"), [](const VerbContext &c) { static_cast<void>(c.windows.createWindow()); }},
    // open:<path>: WindowManager::openUrl (claims an empty window or makes one).
    {QLatin1StringView("open"), [](const VerbContext &c) {
       const QUrl target = c.resolve(c.tail(1));
       if (target.isValid()) static_cast<void>(c.windows.openUrl(target));
     }},
    // load:<i>:<path>: the drag-and-drop gesture into that window.
    {QLatin1StringView("load"), [](const VerbContext &c) {
       if (PlayerWindow *window = c.window()) {
         const QUrl target = c.resolve(c.tail(2));
         if (target.isValid()) static_cast<void>(window->controller()->open(target));
       }
     }},
    // drop:<i>:<path>[;<path>...]: what the window's DropArea does with the
    // dropped files, in drop order.
    {QLatin1StringView("drop"), [](const VerbContext &c) {
       PlayerWindow *window = c.window();
       if (window == nullptr) return;
       // Paths separated by ';' or '|', through Main.qml's acceptDrop.
       QVariantList urls;
       for (const QString &path : c.tail(2).split(QRegularExpression(QStringLiteral("[;|]")), Qt::SkipEmptyParts))
         if (const QUrl target = c.resolve(path); target.isValid()) urls.append(QVariant::fromValue(target));
       QVariant taken;
       QMetaObject::invokeMethod(window->qmlRoot(), "acceptDrop", Q_RETURN_ARG(QVariant, taken),
                                 Q_ARG(QVariant, QVariant(urls)));
     }},
    // openseek:<i>:<seconds>:<path>: open, pause in the same turn, and seek to
    // <seconds> once the open has landed (duration known, not loading, has
    // media): the public-API sequence where the pause made during the open was
    // lost and the open's own start run state raced the seek. Reports
    // WAM_TEST_OPENSEEK when the seek is issued.
    {QLatin1StringView("openseek"), [](const VerbContext &c) {
       PlayerWindow *window = c.window();
       const QUrl target = c.resolve(c.tail(3));
       if (window == nullptr || !target.isValid()) return;
       PlayerController *player = window->controller();
       const double seconds = c.number(2);
       auto issued = std::make_shared<bool>(false);
       auto connections = std::make_shared<std::vector<QMetaObject::Connection>>();
       const auto attempt = [player, seconds, issued, connections] {
         if (*issued || player->duration() <= 0.0 || player->loading() || !player->hasMedia()) return;
         *issued = true;
         for (const auto &connection : *connections) QObject::disconnect(connection);
         player->pause();
         player->seekTo(seconds);
         Report(QLatin1StringView("OPENSEEK")).add("seconds", seconds);
       };
       connections->push_back(QObject::connect(player, &PlayerController::durationChanged, player, attempt));
       connections->push_back(QObject::connect(player, &PlayerController::loadingChanged, player, attempt));
       connections->push_back(QObject::connect(player, &PlayerController::hasMediaChanged, player, attempt));
       static_cast<void>(player->open(target));
       player->pause();
     }},
    // close:<i>: the user close path, including playback teardown.
    {QLatin1StringView("close"), [](const VerbContext &c) {
       if (PlayerWindow *window = c.window())
         if (QQuickWindow *quick = window->window()) quick->close();
     }},
    // nativefail:<i>: inject a current Protocol refusal through the owner.
    {QLatin1StringView("nativefail"), [](const VerbContext &c) {
       if (PlayerWindow *window = c.window()) PlayerControllerTestAccess::failNative(*window->controller());
     }},
    // action:<i>:<name>: trigger that window's PlayerActions command (qml/PlayerActions.qml).
    {QLatin1StringView("action"), [](const VerbContext &c) { triggerAction(c, c.fields.value(2)); }},
    // Resolve a player shortcut through the stage's actual command registry.
    // No focus change or synthesized input event is needed.
    {QLatin1StringView("stagekey"), [](const VerbContext &c) {
       auto *window = c.window();
       const QString key = c.fields.value(2);
       if (!window || key.size() != 1) return;
       auto *actions = window->qmlRoot()->property("actions").value<QObject *>();
       const double before = window->controller()->position();
       QVariant taken;
       if (actions && QMetaObject::invokeMethod(actions, "triggerStageKey", Q_RETURN_ARG(QVariant, taken),
                                                 Q_ARG(QVariant, int(key[0].unicode()))))
         Report(QLatin1StringView("STAGEKEY")).add("key", key).add("taken", taken.toBool())
             .add("before", before, 4).add("after", window->controller()->position(), 4);
     }},
    // edit:<i>: the Quick Edit command, without activating the window.
    {QLatin1StringView("edit"), [](const VerbContext &c) { triggerAction(c, QStringLiteral("quickEdit")); }},
    // controls:<i>:<0|1>: set chrome visibility, modelling the foreground
    // chrome without activating the window.
    {QLatin1StringView("controls"), [](const VerbContext &c) {
       if (PlayerWindow *window = c.window()) {
         QMetaObject::invokeMethod(window->qmlRoot(), "setChromeState",
                                   Q_ARG(QVariant, c.fields.value(2).toInt() != 0 ? QStringLiteral("held")
                                                                                  : QStringLiteral("hidden")));
         if (auto *bar = window->qmlRoot()->findChild<QQuickItem *>(QStringLiteral("transport")))
           bar->setProperty("suppressed", false);
       }
     }},
    // key:<i>:<K>: deliver a bare key to the QML stage.
    {QLatin1StringView("key"), [](const VerbContext &c) {
       if (PlayerWindow *window = c.window())
         if (auto *stage = window->qmlRoot()->findChild<QQuickItem *>(QStringLiteral("videoStage"))) {
           QKeyEvent event(QEvent::KeyPress, c.fields.value(2).at(0).unicode(), Qt::NoModifier);
           QCoreApplication::sendEvent(stage, &event);
         }
     }},
    // windowkey:<i>:<Key>: a key through the window's shortcut map, the way
    // the Cocoa plugin delivers one (e.g. windowkey:0:Space). The window gets
    // Qt's focus only; the app is never activated.
    {QLatin1StringView("windowkey"), [](const VerbContext &c) {
       PlayerWindow *window = c.window();
       const QKeyCombination key = QKeySequence::fromString(c.fields.value(2))[0];
       if (window == nullptr || window->window() == nullptr) return;
       QWindowSystemInterface::handleFocusWindowChanged<QWindowSystemInterface::SynchronousDelivery>(window->window());
       const QString text = key.key() == Qt::Key_Space ? QStringLiteral(" ") : c.fields.value(2);
       if (!QWindowSystemInterface::handleShortcutEvent(window->window(), 0, key.key(), key.keyboardModifiers(),
                                                        0, 0, 0, text))
         qCritical().noquote() << "WAM_TEST_WINDOW_SCRIPT: no shortcut took" << c.fields.value(2);
     }},
    // focus:<i>:<0|1>: give the window Qt's focus (so `active` turns true) or
    // take it away; the app is never activated.
    {QLatin1StringView("focus"), [](const VerbContext &c) {
       if (PlayerWindow *window = c.window())
         QWindowSystemInterface::handleFocusWindowChanged<QWindowSystemInterface::SynchronousDelivery>(
             c.fields.value(2).toInt() != 0 ? window->window() : nullptr);
     }},
    // layout:<i>: report named overlay/control geometry and the loading title.
    {QLatin1StringView("layout"), [](const VerbContext &c) {
       PlayerWindow *window = c.window();
       if (window == nullptr) return;
       for (const char *name : {"subtitleLayer", "transport", "playCluster", "utilityCluster", "volumeOsd", "loadingLabel", "trackSwitchPicture"}) {
         if (auto *item = window->qmlRoot()->findChild<QQuickItem *>(QString::fromLatin1(name))) {
           const QPointF origin = item->mapToScene(QPointF());
           Report(QLatin1StringView("LAYOUT"))
               .add("name", QString::fromLatin1(name)).add("x", origin.x()).add("y", origin.y())
               .add("w", item->width()).add("h", item->height()).add("visible", item->isVisible())
               .add("opacity", item->opacity());
         }
       }
       const PlayerController *player = window->controller();
       qInfo().noquote() << "WAM_TEST_LOADING" << player->loading() << player->mediaTitle();
       qInfo().noquote() << QJsonDocument(QJsonObject{{QStringLiteral("record"), QStringLiteral("test_loading")},
                                                      {QStringLiteral("loading"), player->loading()},
                                                      {QStringLiteral("title"), player->mediaTitle()}})
                                .toJson(QJsonDocument::Compact);
     }},
    // pause:<i> / play:<i> / rate:<i>:<value>.
    {QLatin1StringView("pause"), [](const VerbContext &c) { if (PlayerWindow *w = c.window()) w->controller()->pause(); }},
    {QLatin1StringView("play"), [](const VerbContext &c) { if (PlayerWindow *w = c.window()) w->controller()->play(); }},
    {QLatin1StringView("rate"), [](const VerbContext &c) { if (PlayerWindow *w = c.window()) w->controller()->setRate(c.number(2)); }},
    // seekstep:<value>: set the app-level seek step every window follows.
    {QLatin1StringView("seekstep"), [](const VerbContext &c) {
       c.windows.settings().setSeekStepSeconds(static_cast<int>(std::lround(c.number(1))));
     }},
    // skip:<i>:<seconds>: the keyboard skip path (seekRelative), as opposed
    // to WAM_TEST_SEEK_SCRIPT's scrubber gestures.
    {QLatin1StringView("skip"), [](const VerbContext &c) { if (PlayerWindow *w = c.window()) w->controller()->seekRelative(c.number(2)); }},
    // volume:<i>:<v>: normalized volume (0..maximum).
    {QLatin1StringView("volume"), [](const VerbContext &c) { if (PlayerWindow *w = c.window()) w->controller()->setVolume(c.number(2)); }},
    // grab:<i>:<path>: the window's QML SCENE to a PNG. A screen capture is
    // spoiled by anything the live user raises; this is what WAM drew. On the
    // layer route the video is composited below Qt's view and is not in it.
    {QLatin1StringView("grab"), [](const VerbContext &c) {
       PlayerWindow *window = c.window();
       QQuickWindow *quick = window != nullptr ? window->window() : nullptr;
       if (quick == nullptr) return;
       const QImage image = quick->grabWindow();
       const QString path = c.tail(2);
       Report(QLatin1StringView("GRAB"))
           .add("idx", c.index()).add("size", QStringLiteral("%1x%2").arg(image.width()).arg(image.height()))
           .add("saved", !image.isNull() && image.save(path)).add("path", path);
     }},
    // videograb:<i>:<path>: the window AS COMPOSITED, video included, read
    // back from the window server. Needs Screen Recording.
    {QLatin1StringView("videograb"), [](const VerbContext &c) {
       PlayerWindow *window = c.window();
       QQuickWindow *quick = window != nullptr ? window->window() : nullptr;
       if (quick == nullptr) return;
       const QString path = c.tail(2);
       const bool saved = macos_window_chrome::captureWindowToFile(quick, path);
       Report(QLatin1StringView("VIDEOGRAB")).add("idx", c.index()).add("saved", saved).add("path", path);
     }},
    // mute:<i>: the Mute command.
    {QLatin1StringView("mute"), [](const VerbContext &c) { triggerAction(c, QStringLiteral("mute")); }},
    // scroll:<i>:<dx>:<dy>:<count>[:<phase>[:<inverted>[:<fx>:<fy>]]]: <count>
    // wheel events with PIXEL deltas; phase 0..4 = Qt::ScrollPhase; fx/fy are
    // fractions of the window, default (0.5, 0.35): over the picture, clear of
    // the transport.
    {QLatin1StringView("scroll"), [](const VerbContext &c) {
       PlayerWindow *window = c.window();
       if (window == nullptr) return;
       const int phaseField = c.fields.value(5).toInt();
       bool fxOk = false;
       bool fyOk = false;
       const double fx = c.fields.value(7).toDouble(&fxOk);
       const double fy = c.fields.value(8).toDouble(&fyOk);
       deliverWheel(window->window(), QPointF(fxOk ? fx : 0.5, fyOk ? fy : 0.35),
                    QPoint(c.fields.value(2).toInt(), c.fields.value(3).toInt()),
                    c.fields.value(6).toInt() != 0,
                    phaseField >= 0 && phaseField <= 4 ? static_cast<Qt::ScrollPhase>(phaseField) : Qt::NoScrollPhase,
                    std::max(1, c.fields.value(4).toInt()));
     }},
    // subsload:<i>:<path>: Load Subtitle File without the native open panel.
    {QLatin1StringView("subsload"), [](const VerbContext &c) {
       if (PlayerWindow *window = c.window()) {
         const QUrl target = c.resolve(c.tail(2));
         if (target.isValid()) static_cast<void>(window->controller()->loadSubtitleFile(target));
       }
     }},
    // captions:<i>:<path>: generate captions into <path> without the Save panel.
    {QLatin1StringView("captions"), [](const VerbContext &c) {
       if (PlayerWindow *window = c.window()) {
         const QString path = c.tail(2);
         if (!path.isEmpty()) window->controller()->generateCaptionsTo(QUrl::fromLocalFile(path));
       }
     }},
    // menu: one WAM_TEST_MENU line per top-level menu, read off the real
    // Qt.labs.platform menu bar (a screenshot cannot see an auto-hidden bar).
    {QLatin1StringView("menu"), [](const VerbContext &c) { reportMenus(c.windows); }},
    // menuclick:[<submenu>>]<label>: activate the first menu item whose title starts
    // with <label>, as a click does (a checkable item flips its own check
    // mark before it triggers).
    {QLatin1StringView("menuclick"), [](const VerbContext &c) {
       QObject *bar = c.windows.menuBarObject();
       const QQmlListReference menus(bar, "menus");
       QString label = c.tail(1);
       // <submenu>><label> looks only inside that submenu (two submenus can
       // hold the same file name: Up Next and Open Recent).
       QString only;
       if (const qsizetype split = label.indexOf(QLatin1Char('>')); split > 0) {
         only = label.first(split);
         label = label.sliced(split + 1);
       }
       for (qsizetype m = 0; menus.isValid() && m < menus.count(); ++m) {
         QObject *menu = menus.at(m);
         if (!menu->property("visible").toBool()) continue;
         if (QObject *item = menuItemWithLabel(menu, label, only)) {
           QMetaObject::invokeMethod(item, "activate");
           return;
         }
       }
       qCritical().noquote() << "WAM_TEST_WINDOW_SCRIPT: no menu item" << label;
     }},
    // editor: open the timeline editor (WindowManager::showEditor).
    {QLatin1StringView("editor"), [](const VerbContext &c) { c.windows.showEditor(); }},
    // editoradd:<path>: import into the bin and append to the timeline.
    {QLatin1StringView("editoradd"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) e->importMedia(c.resolve(c.tail(1)), true);
     }},
    // editorplayhead:<seconds>: put the playhead there (the viewer follows).
    {QLatin1StringView("editorplayhead"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) e->setPlayhead(c.number(1));
     }},
    // Read QColor properties from the live editor, including their alpha.
    {QLatin1StringView("editortheme"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       QObject *theme = e && e->window() ? e->window()->property("theme").value<QObject *>() : nullptr;
       if (!theme) return;
       QJsonObject colors;
       const QMetaObject *meta = theme->metaObject();
       for (int i = 0; i < meta->propertyCount(); ++i) {
         const QMetaProperty property = meta->property(i);
         if (property.metaType().id() == QMetaType::QColor) {
           const QColor color = property.read(theme).value<QColor>();
           if (color.isValid()) colors.insert(QString::fromLatin1(property.name()), color.name(QColor::HexArgb));
         }
       }
       Report snapshot(QLatin1StringView("EDITOR_THEME"));
       if (const auto *seams = testSeams(); seams->background && seams->allWindowGeometry && seams->geometry)
         snapshot.add("windowsParked", macos_window_chrome::backgroundWindowsParked());
       snapshot.add("controlBase", QQmlProperty::read(e->window(), QStringLiteral("palette.base")).value<QColor>().name(QColor::HexArgb))
           .add("playerDark", c.windows.darkAppearance())
           .add("dark", theme->property("dark").toBool())
           .add("colors", QString::number(colors.size()), colors);
     }},
    // Inspect shortcut ownership and lazy creation without injecting input.
    {QLatin1StringView("editorterminal"), [](const VerbContext &c) {
       const auto *e = editorOf(c);
       if (!e || !e->window()) return;
       const auto *w = e->window();
       auto *loader = findItem(w->contentItem(), QStringLiteral("terminalLoader"));
       auto *dock = loader ? loader->property("item").value<QObject *>() : nullptr;
       if (dock && c.fields.value(1) == QLatin1String("float"))
         QMetaObject::invokeMethod(dock, "toggleFloating");
       bool maximize = false, toggle = false;
       for (auto *obj : w->findChildren<QObject *>()) {
         auto *command = obj->property("modelData").value<QObject *>();
         if (!command || !obj->inherits("QQuickShortcut")) continue;
         const auto key = command->property("keyName").toString();
         if (key == QLatin1String("`")) maximize = obj->property("enabled").toBool();
         if (key == QLatin1String("Ctrl+`")) toggle = obj->property("enabled").toBool();
       }
       auto *opener = w->property("terminalOpener").value<QQuickItem *>();
       auto *focus = w->activeFocusItem();
       Report(QLatin1StringView("EDITOR_TERMINAL"))
           .add("maximizeEnabled", maximize).add("toggleEnabled", toggle)
           .add("openerRestored", opener && (opener == focus || opener->isAncestorOf(focus)))
           .add("floating", dock && dock->property("floating").toBool())
           .add("created", findItem(w->contentItem(), QStringLiteral("terminalSurface")) != nullptr)
           .add("shown", w->property("terminalShown").toBool())
           .add("focused", w->property("terminalFocused").toBool());
     }},
    // editoraction:<name>: trigger an EditorActions command (qml/EditorActions.qml).
    {QLatin1StringView("editoraction"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       QVariant taken;
       if (e != nullptr && (e->window() == nullptr ||
                            !QMetaObject::invokeMethod(e->window(), "triggerAction", Q_RETURN_ARG(QVariant, taken),
                                                       Q_ARG(QVariant, c.fields.value(1))) ||
                            !taken.toBool()))
         qCritical().noquote() << "WAM_TEST_WINDOW_SCRIPT: editor command not taken:" << c.fields.value(1);
     }},
    // editorselect:<track>:<index>: select a clip by its place.
    {QLatin1StringView("editorselect"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) {
         const auto &tracks = e->timeline().tracks;
         const auto t = std::size_t(c.fields.value(1).toInt());
         const auto i = std::size_t(c.fields.value(2).toInt());
         e->select(t < tracks.size() && i < tracks[t].clips.size() ? int(tracks[t].clips[i].id) : 0);
       }
     }},
    // editormove:<track>:<index>:<seconds>: drop that clip at <seconds>.
    {QLatin1StringView("editormove"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) {
         const auto &tracks = e->timeline().tracks;
         const auto t = std::size_t(c.fields.value(1).toInt());
         const auto i = std::size_t(c.fields.value(2).toInt());
         if (t < tracks.size() && i < tracks[t].clips.size())
           e->moveClip(int(tracks[t].clips[i].id), int(t), c.number(3));
       }
     }},
    // editorformat:<n>: the export preset (ExportFormat's value).
    {QLatin1StringView("editorformat"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) e->setExportFormat(c.fields.value(1).toInt());
     }},
    // editorexport:<path> / editorsave:<path> / editoropen:<path>, without panels.
    {QLatin1StringView("editorexport"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) e->exportTo(QUrl::fromLocalFile(c.tail(1)));
     }},
    // editorplace:<track>:<seconds>:<file>: the Finder drop onto a track.
    {QLatin1StringView("editorplace"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c))
         e->importAndPlace({QUrl::fromLocalFile(c.tail(3))}, c.fields.value(1).toInt(), c.number(2));
     }},
    // editortrack:move:<from>:<to> | editortrack:remove:<index>
    {QLatin1StringView("editortrack"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) {
         if (c.fields.value(1) == QLatin1String("move")) e->moveTrack(c.fields.value(2).toInt(), c.fields.value(3).toInt());
         else e->removeTrack(c.fields.value(2).toInt());
       }
     }},
    // editorsnap:<seconds>: report the snapped time (WAM_TEST_EDITOR_SNAP).
    {QLatin1StringView("editorsnap"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c))
         Report(QLatin1StringView("EDITOR_SNAP")).add("at", e->snapTime(c.number(1), 0.2, -1), 4);
     }},
    // editorinterchange:export|import:<path> (.edl or .fcpxml);
    // editorarchive:<folder>.
    {QLatin1StringView("editorinterchange"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) {
         const QUrl file = QUrl::fromLocalFile(c.tail(2));
         if (c.fields.value(1) == QLatin1String("export")) e->exportInterchange(file);
         else e->importInterchange(file);
       }
     }},
    {QLatin1StringView("editorarchive"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) e->archiveProject(QUrl::fromLocalFile(c.tail(1)));
     }},
    // editorperf:open:<path> | editorperf:autosave | editorperf:edits:<n>
    // -- wall time of an open / an autosave write / n undoable edits (a
    // nudge of the first V1 clip), with the resident memory and the undo
    // history's estimated bytes (WAM_TEST_EDITOR_PERF).
    {QLatin1StringView("editorperf"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       if (e == nullptr) return;
       QElapsedTimer clock;
       clock.start();
       const QString what = c.fields.value(1);
       bool ok = true;
       const auto now = [] {
         return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch()).count();
       };
       const qint64 start = now();
       if (what == QLatin1String("open")) {
         ok = e->openProject(QUrl::fromLocalFile(c.tail(2)));
         if (ok && e->window()) {
           QObject::connect(e->window(), &QQuickWindow::frameSwapped, e, [start, now] {
             Report(QLatin1StringView("EDITOR_FIRST_SWAP")).add("ms", double(now() - start) / 1e6);
           }, Qt::ConnectionType(Qt::SingleShotConnection | Qt::DirectConnection));
           e->window()->update();
         }
       } else if (what == QLatin1String("save")) ok = e->saveProjectAs(QUrl::fromLocalFile(c.tail(2)));
       else if (what == QLatin1String("soak")) {
         auto *timer = new QTimer(e);
         timer->setInterval(100);
         QObject::connect(timer, &QTimer::timeout, e, [e, timer, step = 0]() mutable {
           const auto &clips = e->timeline().tracks.front().clips;
           if (!clips.empty()) {
             const auto &clip = clips[(std::size_t(++step) * 7919) % clips.size()];
             e->setPlayhead(editor::toSeconds(clip.start + (clip.duration() / 101) * (1 + step % 99)));
             timer->setProperty("scrubs", step);
           }
         });
         timer->start();
         QTimer::singleShot(c.fields.value(2).toInt() * 1000, timer, [timer] {
           Report(QLatin1StringView("EDITOR_SOAK")).add("scrubs", timer->property("scrubs").toInt());
           timer->deleteLater();
         });
       }
       else if (what == QLatin1String("idle0")) {
         auto swaps = std::make_shared<std::atomic<int>>(0);
         auto connection = QObject::connect(e->window(), &QQuickWindow::frameSwapped, e,
             [swaps] { ++*swaps; }, Qt::DirectConnection);
         QTimer::singleShot(1500, e, [swaps, connection] {
           QObject::disconnect(connection);
           Report(QLatin1StringView("EDITOR_IDLE")).add("swaps", swaps->load());
         });
       }
       else if (what == QLatin1String("scrub")) e->setPlayhead(c.number(2));
       else if (what == QLatin1String("insert")) ok = e->dropMedia(1, 0, e->duration());
       else if (what == QLatin1String("trim") || what == QLatin1String("ripple")) {
         const auto &track = e->timeline().tracks.front();
         ok = !track.clips.empty();
         if (ok) {
           const auto &clip = track.clips.front();
           ok = what == QLatin1String("trim") ? e->trimClipEnd(int(clip.id), editor::toSeconds(clip.end()) - 1)
                                               : e->rippleTrim(int(clip.id), false, 1);
         }
       } else if (what == QLatin1String("undo")) {
         ok = e->canUndo();
         e->undo();
       }
       else if (what == QLatin1String("autosave")) e->autosaveNow();
       else if (what == QLatin1String("build")) static_cast<void>(e->buildTracksForTest());
       else if (what == QLatin1String("modelonly"))
         for (int i = 0, n = c.fields.value(2).toInt(); i < n; ++i) {
           // The edit without the window: blocked signals, so QML does no work.
           const QSignalBlocker quiet(e);
           e->setClipLabel(int(e->timeline().tracks[0].clips[0].id), (i % 7) + 1);
         }
       else if (what == QLatin1String("edits"))
         for (int i = 0, n = c.fields.value(2).toInt(); i < n; ++i) {
           const auto &tracks = e->timeline().tracks;
           if (tracks.empty() || tracks[0].clips.empty()) break;
           e->setClipLabel(int(tracks[0].clips[0].id), (i % 7) + 1);
         }
       const double ms = double(clock.nsecsElapsed()) / 1e6;
       mach_task_basic_info_data_t info{};
       mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
       task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count);
       int rows = 0, largest_lane = 0;
       for (int i = 0; i < int(e->timeline().tracks.size()); ++i)
         if (auto *model = qobject_cast<QAbstractItemModel *>(e->clipModel(i))) {
           rows += model->rowCount();
           largest_lane = std::max(largest_lane, model->rowCount());
         }
       struct rusage usage{};
       getrusage(RUSAGE_SELF, &usage);
       const auto micros = [](timeval t) { return qint64(t.tv_sec) * 1000000 + t.tv_usec; };
       QObject *theme = e->window() ? e->window()->property("theme").value<QObject *>() : nullptr;
       Report(QLatin1StringView("EDITOR_PERF"))
           .add("dark", theme && theme->property("dark").toBool())
           .add("probe_processes", int(e->findChildren<QProcess*>(Qt::FindDirectChildrenOnly).size()))
           .add("clip_delegates", what == QLatin1String("delegates") && e->window()
                                      ? countClipDelegates(e->window()->contentItem()) : -1)
           .add("max_lane_rows", largest_lane)
           .add("video_decoders", int(e->previewA() && e->previewA()->hasMedia()) +
                                  int(e->previewB() && e->previewB()->hasMedia()))
           .add("rows", rows).add("ok", ok).add("clips", e->clipCount()).add("start_ns", start)
           .add("cpu_us", micros(usage.ru_utime) + micros(usage.ru_stime))
           .add("peak_mb", double(usage.ru_maxrss) / 1048576.0)
           .add("what", what)
           .add("ms", ms, 1)
           .add("rss_mb", double(info.resident_size) / 1048576.0, 1)
           .add("history_mb", double(e->historyBytes()) / 1048576.0, 2);
     }},
    // editorcancel:<index>: cancel a queued (or the running) export.
    {QLatin1StringView("editorcancel"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) e->cancelQueued(c.fields.value(1).toInt());
     }},
    {QLatin1StringView("editorsave"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) e->saveProjectAs(QUrl::fromLocalFile(c.tail(1)));
     }},
    {QLatin1StringView("editoropen"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) e->openProject(QUrl::fromLocalFile(c.tail(1)));
     }},
    // editorreport: one WAM_TEST_EDITOR line.
    {QLatin1StringView("editorreport"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) reportEditor(*e);
     }},
    // editorgeometry: the program viewer's rectangle and where its picture is
    // confined, in window points, with the window's size and scale.
    {QLatin1StringView("editorgeometry"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       QQuickWindow *quick = e != nullptr ? e->window() : nullptr;
       if (quick == nullptr) return;
       const auto *viewer = quick->findChild<QQuickItem *>(QStringLiteral("programViewer"));
       const auto *video = qobject_cast<MpvVideoItem *>(
           findItem(quick->contentItem(), QStringLiteral("programVideo%1").arg(e->activePreview())));
       if (viewer == nullptr || video == nullptr) return;
       const QRectF panel = viewer->mapRectToScene(viewer->boundingRect());
       const QRectF confined = video->confinedRect();
       const auto rect = [](const QRectF &r) {
         return QStringLiteral("%1,%2,%3,%4").arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height());
       };
       Report(QLatin1StringView("EDITOR_GEOMETRY"))
           .add("window", QStringLiteral("%1x%2").arg(quick->width()).arg(quick->height()))
           .add("origin", QStringLiteral("%1,%2").arg(quick->x()).arg(quick->y()))
           .add("scale", quick->effectiveDevicePixelRatio())
           .add("panel", rect(panel), QJsonArray{panel.x(), panel.y(), panel.width(), panel.height()})
           .add("video", rect(confined), QJsonArray{confined.x(), confined.y(), confined.width(), confined.height()})
           .add("layer", macos::NativeEmbeddingSupport::layerRouteSelected());
     }},
    // editorfocus:<0|1>: give the editor window Qt's focus (or take it), so
    // the menu bar follows it; the app is never activated.
    {QLatin1StringView("editorfocus"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c))
         QWindowSystemInterface::handleFocusWindowChanged<QWindowSystemInterface::SynchronousDelivery>(
             c.fields.value(1).toInt() != 0 ? e->window() : nullptr);
     }},
    // editorcommands: the editor's command registry (EditorActions.all) as
    // a test_editor_commands record of {name, text, key}.
    {QLatin1StringView("editorcommands"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       if (e == nullptr || e->window() == nullptr) return;
       QObject *actions = e->window()->property("actions").value<QObject *>();
       if (actions == nullptr) return;
       QJsonArray out;
       for (const QVariant &v : actions->property("all").toList()) {
         QObject *command = v.value<QObject *>();
         if (command == nullptr) continue;
         out.append(QJsonObject{{"text", command->property("text").toString()},
                                {"key", command->property("key").toString()},
                                {"keyName", command->property("keyName").toString()}});
       }
       qInfo().noquote() << QJsonDocument(QJsonObject{{"record", "test_editor_commands"}, {"commands", out}})
                                .toJson(QJsonDocument::Compact);
     }},
    // editorkey:<Key>: a key press and release delivered to the editor
    // window (focus navigation, Escape, Return), as typed -- the window has
    // Qt's focus, the app is never activated. editortabs:<n> first turns on
    // full keyboard navigation (macOS's setting) and then reports, after
    // each of <n> Tabs, the focused item's accessible name
    // (WAM_TEST_EDITOR_FOCUS).
    {QLatin1StringView("editorpress"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       if (e == nullptr || e->window() == nullptr) return;
       QWindowSystemInterface::handleFocusWindowChanged<QWindowSystemInterface::SynchronousDelivery>(e->window());
       const QKeyCombination key = QKeySequence::fromString(c.fields.value(1))[0];
       QKeyEvent press(QEvent::KeyPress, key.key(), key.keyboardModifiers());
       QKeyEvent release(QEvent::KeyRelease, key.key(), key.keyboardModifiers());
       QCoreApplication::sendEvent(e->window(), &press);
       QCoreApplication::sendEvent(e->window(), &release);
       QQuickItem *focus = e->window()->activeFocusItem();
       QAccessibleInterface *iface = focus != nullptr ? QAccessible::queryAccessibleInterface(focus) : nullptr;
       Report(QLatin1StringView("EDITOR_FOCUS"))
           .add("name", iface != nullptr ? iface->text(QAccessible::Name) : QString())
           .add("type", focus != nullptr ? QString::fromLatin1(focus->metaObject()->className()) : QString());
     }},
    // editortabto:<name>: Tab (at most 300 times) until the control of that
    // accessible name has focus; reports WAM_TEST_EDITOR_FOCUS.
    {QLatin1StringView("editortabto"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       if (e == nullptr || e->window() == nullptr) return;
       QGuiApplication::styleHints()->setTabFocusBehavior(Qt::TabFocusAllControls);
       QWindowSystemInterface::handleFocusWindowChanged<QWindowSystemInterface::SynchronousDelivery>(e->window());
       const QString want = c.tail(1);
       QString name;
       for (int i = 0; i < 300 && name != want; ++i) {
         QKeyEvent press(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier);
         QCoreApplication::sendEvent(e->window(), &press);
         QQuickItem *focus = e->window()->activeFocusItem();
         QAccessibleInterface *iface = focus != nullptr ? QAccessible::queryAccessibleInterface(focus) : nullptr;
         name = iface != nullptr ? iface->text(QAccessible::Name) : QString();
       }
       Report(QLatin1StringView("EDITOR_FOCUS")).add("name", name).add("type", QStringLiteral("tab"));
     }},
    {QLatin1StringView("editortabs"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       if (e == nullptr || e->window() == nullptr) return;
       QGuiApplication::styleHints()->setTabFocusBehavior(Qt::TabFocusAllControls);
       QWindowSystemInterface::handleFocusWindowChanged<QWindowSystemInterface::SynchronousDelivery>(e->window());
       QStringList names;
       for (int i = 0, n = c.fields.value(1).toInt(); i < n; ++i) {
         QKeyEvent press(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier);
         QKeyEvent release(QEvent::KeyRelease, Qt::Key_Tab, Qt::NoModifier);
         QCoreApplication::sendEvent(e->window(), &press);
         QCoreApplication::sendEvent(e->window(), &release);
         QQuickItem *focus = e->window()->activeFocusItem();
         QAccessibleInterface *iface = focus != nullptr ? QAccessible::queryAccessibleInterface(focus) : nullptr;
         names.append(iface != nullptr ? iface->text(QAccessible::Name) : QStringLiteral("<none>"));
       }
       qInfo().noquote() << QJsonDocument(QJsonObject{{"record", "test_editor_tabs"},
                                                      {"names", QJsonArray::fromStringList(names)}})
                                .toJson(QJsonDocument::Compact);
     }},
    // editorbench:<ms>[:scroll]: for <ms>, scroll the timeline a little every
    // 16 ms and (unless `scroll`) zoom it every half second, timing each frame the window swaps;
    // then report the frame intervals (WAM_TEST_EDITOR_BENCH).
    {QLatin1StringView("editorbench"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       QQuickWindow *quick = e != nullptr ? e->window() : nullptr;
       auto *lanes = quick != nullptr ? quick->findChild<QQuickItem *>(QStringLiteral("timelineLanes")) : nullptr;
       auto *timeline = quick != nullptr ? quick->findChild<QQuickItem *>(QStringLiteral("timeline")) : nullptr;
       auto *ruler = quick ? quick->findChild<QQuickItem *>(QStringLiteral("timelineTicks")) : nullptr;
       if (!lanes || !timeline || !ruler) return;
       struct Bench {
         QElapsedTimer clock;
         std::mutex lock;
         std::vector<qint64> swaps;
         std::vector<qint64> renderWork;
         qint64 syncStart = 0;
         int scrolls = 0;
         int rulerOrigins = 0;
         int ticks = 0;
       };
       auto bench = std::make_shared<Bench>();
       bench->clock.start();
       const auto swapped = QObject::connect(quick, &QQuickWindow::frameSwapped, quick,
                                             [bench] { std::lock_guard guard(bench->lock); bench->swaps.push_back(bench->clock.nsecsElapsed()); },
                                             Qt::DirectConnection);
       // Scene graph synchronization through render submission, excluding vsync.
       const auto sync = QObject::connect(quick, &QQuickWindow::beforeSynchronizing, quick,
           [bench] { bench->syncStart = bench->clock.nsecsElapsed(); }, Qt::DirectConnection);
       const auto render = QObject::connect(quick, &QQuickWindow::afterRendering, quick, [bench] {
         std::lock_guard guard(bench->lock);
         if (bench->syncStart) bench->renderWork.push_back(bench->clock.nsecsElapsed() - bench->syncStart);
         bench->syncStart = 0;
       }, Qt::DirectConnection);
       auto *timer = new QTimer(quick);
       timer->setTimerType(Qt::PreciseTimer);
       timer->setInterval(16);
       const bool zoom = c.fields.value(2) != QLatin1String("scroll");
       auto scroll = [quick, lanes, ruler, timeline, bench, zoom] {
         const double width = lanes->property("contentWidth").toDouble() - lanes->width();
         const double x = std::fmod(bench->ticks * 23.0, std::max(1.0, width));
         const double previousX = lanes->property("contentX").toDouble();
         const double origin = ruler->property("offset").toDouble();
         lanes->setProperty("contentX", x);
         if (lanes->property("contentX").toDouble() != previousX) ++bench->scrolls;
         if (ruler->property("offset").toDouble() != origin) ++bench->rulerOrigins;
         quick->update();
         if (++bench->ticks % 30 == 0 && zoom)
           QMetaObject::invokeMethod(timeline, "zoomBy", Q_ARG(QVariant, (bench->ticks / 30) % 2 ? 1.6 : 1 / 1.6));
       };
       QMetaObject::Connection driver;
       const bool refresh = c.fields.value(2) == QLatin1String("refresh");
       if (refresh) {
         driver = QObject::connect(quick, &QQuickWindow::frameSwapped, timer, scroll, Qt::QueuedConnection);
         quick->update();
       } else {
         QObject::connect(timer, &QTimer::timeout, quick, scroll);
         timer->start();
       }
       const int ms = std::max(500, c.fields.value(1).toInt());
       QTimer::singleShot(ms, quick, [quick, timer, swapped, sync, render, driver, refresh, bench] {
         timer->stop();
         timer->deleteLater();
         QObject::disconnect(swapped);
         QObject::disconnect(sync);
         QObject::disconnect(render);
         QObject::disconnect(driver);
         std::lock_guard guard(bench->lock);
         std::vector<double> gaps;
         for (std::size_t i = 1; i < bench->swaps.size(); ++i)
           gaps.push_back(double(bench->swaps[i] - bench->swaps[i - 1]) / 1e6);
         std::sort(gaps.begin(), gaps.end());
         const auto at = [&gaps](double q) { return gaps.empty() ? 0.0 : gaps[std::min(gaps.size() - 1, std::size_t(q * gaps.size()))]; };
         double total = 0;
         for (double g : gaps) total += g;
         auto &work = bench->renderWork;
         std::sort(work.begin(), work.end());
         Report(refresh ? QLatin1StringView("EDITOR_REFRESH") : QLatin1StringView("EDITOR_BENCH"))
             .add("display_hz", quick->screen()->refreshRate())
             .add("sync_render_p99_ms", work.empty() ? 0.0 : double(work[work.size() * 99 / 100]) / 1e6)
             .add("scrolls", bench->scrolls).add("ruler_origins", bench->rulerOrigins)
             .add("observed_hz", total > 0 ? 1000. * gaps.size() / total : 0.)
             .add("frames", int(bench->swaps.size())).add("ticks", bench->ticks)
             .add("mean_ms", gaps.empty() ? 0.0 : total / double(gaps.size()), 2)
             .add("p50_ms", at(0.50), 2).add("p99_ms", at(0.99), 2).add("p95_ms", at(0.95), 2).add("max_ms", gaps.empty() ? 0.0 : gaps.back(), 2);
         Q_UNUSED(quick);
       });
     }},
    // editordrop:<bin index>:<track>:<seconds>: what a drop from the bin does.
    {QLatin1StringView("editordrop"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) {
         const QVariantList media = e->media();
         const int index = c.fields.value(1).toInt();
         if (index >= 0 && index < media.size())
           e->dropMedia(media[index].toMap().value(QStringLiteral("id")).toInt(), c.fields.value(2).toInt(), c.number(3));
       }
     }},
    // editortrim:<track>:<index>:<start|end>:<seconds>: drag that clip edge there.
    // editorclip:<track>:<index>:sound|speed|place|fx|link|unlink[:values...]
    // -- the inspector's edits on one clip (link: with the clip at
    // <track2>:<index2>, given as the values).
    {QLatin1StringView("editorclip"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       if (e == nullptr) return;
       const auto clipAt = [e](int t, int i) {
         const auto &tracks = e->timeline().tracks;
         return std::size_t(t) < tracks.size() && std::size_t(i) < tracks[std::size_t(t)].clips.size()
                    ? int(tracks[std::size_t(t)].clips[std::size_t(i)].id) : 0;
       };
       const int id = clipAt(c.fields.value(1).toInt(), c.fields.value(2).toInt());
       const QString what = c.fields.value(3);
       if (what == QLatin1String("sound")) e->setClipSound(id, c.number(4), c.number(5), c.number(6));
       else if (what == QLatin1String("speed")) e->setClipSpeed(id, c.number(4));
       else if (what == QLatin1String("place")) e->setClipPlacement(id, c.number(4), c.number(5), c.number(6), c.number(7));
       else if (what == QLatin1String("label")) e->setClipLabel(id, c.fields.value(4).toInt());
       else if (what == QLatin1String("slip")) e->slipClip(id, c.number(4));
       else if (what == QLatin1String("slide")) e->slideClip(id, c.number(4));
       else if (what == QLatin1String("roll")) e->rollEdit(id, c.number(4));
       else if (what == QLatin1String("ripplehead")) e->rippleTrim(id, true, c.number(4));
       else if (what == QLatin1String("rippletail")) e->rippleTrim(id, false, c.number(4));
       // fx:<key>:<value>[:<key>:<value>...] -- setClipEffects's keys.
       else if (what == QLatin1String("fx")) {
         QVariantMap map;
         for (int k = 4; k + 1 < c.fields.size(); k += 2)
           map.insert(c.fields.value(k), c.fields.value(k + 1) == QLatin1String("true") ? QVariant(true)
                                          : c.fields.value(k + 1) == QLatin1String("false") ? QVariant(false)
                                                                                             : QVariant(c.number(k + 1)));
         e->setClipEffects(id, map);
       }
       else if (what == QLatin1String("link") || what == QLatin1String("unlink")) {
         e->selectClip(id, 0);
         if (what == QLatin1String("link")) {
           e->selectClip(clipAt(c.fields.value(4).toInt(), c.fields.value(5).toInt()), 2);
           e->linkSelection();
         } else {
           e->unlinkSelection();
         }
       }
     }},
    // editorkey:<track>:<index>:<param>:<value>: a keyframe at the playhead,
    // the value in the inspector's units (percent; dB for gain).
    {QLatin1StringView("editorkey"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       if (e == nullptr) return;
       const auto &tracks = e->timeline().tracks;
       const auto t = std::size_t(c.fields.value(1).toInt()), i = std::size_t(c.fields.value(2).toInt());
       if (t >= tracks.size() || i >= tracks[t].clips.size()) return;
       const QString param = c.fields.value(3);
       e->setKeyedValue(int(tracks[t].clips[i].id), param,
                        param == QLatin1String("gain") ? c.number(4) : c.number(4) / 100.0);
     }},
    // editortitle:<text>: a title at the playhead ("|" = newline).
    {QLatin1StringView("editortitle"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       if (e == nullptr || !e->addTitle()) return;
       const auto ref = e->timeline().findClip(std::uint32_t(e->selectedClip()));
       if (!ref) return;
       const auto media = e->timeline().tracks[ref->track].clips[ref->index].media;
       e->setTitle(int(media), QVariantMap{{QStringLiteral("text"), c.fields.mid(1).join(QLatin1Char(':')).replace(QLatin1Char('|'), QLatin1Char('\n'))}});
     }},
    // editorscrollto:<item>: scroll its enclosing Flickable to reveal the item.
    {QLatin1StringView("editorscrollto"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       if (e == nullptr || e->window() == nullptr) return;
       QQuickItem *item = findItem(e->window()->contentItem(), c.fields.value(1));
       for (QQuickItem *view = item; view != nullptr; view = view->parentItem()) {
         const QVariant offset = view->property("contentY");
         if (!offset.isValid()) continue;
         const qreal top = offset.toReal() + item->mapToItem(view, QPointF()).y();
         const qreal end = std::max(0.0, view->property("contentHeight").toReal() - view->height());
         view->setProperty("contentY", std::clamp(top, 0.0, end));
         break;
       }
     }},
    // editoraxtree: one test_editor_axtree record (see editorAxCollect).
    {QLatin1StringView("editoraxtree"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       if (e == nullptr || e->window() == nullptr) return;
       QAccessible::setActive(true);
       QAccessibleInterface *root = QAccessible::queryAccessibleInterface(e->window());
       if (root == nullptr) return;
       QJsonArray nodes;
       editorAxCollect(root, QString(), nodes);
       qInfo().noquote() << QJsonDocument(QJsonObject{{"record", "test_editor_axtree"},
                                                      {"window", root->text(QAccessible::Name)},
                                                      {"nodes", nodes}})
                                .toJson(QJsonDocument::Compact);
     }},
    // editorrecover:<1|0>: answer the recovery prompt (recover / discard).
    {QLatin1StringView("editorrecover"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) {
         if (c.fields.value(1) == QLatin1String("1")) e->recoverAutosave();
         else e->discardAutosave();
       }
     }},
    // editorflag:<track>:locked|muted|solo|hidden:<0|1>
    {QLatin1StringView("editorflag"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c))
         e->setTrackFlag(c.fields.value(1).toInt(), c.fields.value(2), c.fields.value(3) == QLatin1String("1"));
     }},
    {QLatin1StringView("editortrim"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) {
         const auto &tracks = e->timeline().tracks;
         const auto t = std::size_t(c.fields.value(1).toInt());
         const auto i = std::size_t(c.fields.value(2).toInt());
         if (t < tracks.size() && i < tracks[t].clips.size()) {
           const int id = int(tracks[t].clips[i].id);
           if (c.fields.value(3) == QLatin1String("start")) e->trimClipStart(id, c.number(4));
           else e->trimClipEnd(id, c.number(4));
         }
       }
     }},
    // editorsync:<ms>: for <ms> of playback, at every A1-player position
    // update, the offset between its position and the position the program
    // picture implies (playhead - clip start + clip in), and the update
    // spacing. Reports WAM_TEST_EDITOR_SYNC (mean/abs/max offset, interval).
    {QLatin1StringView("editorsync"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       if (e == nullptr || e->audioPlayer() == nullptr) return;
       struct Sync {
         QElapsedTimer clock;
         std::vector<double> offsets, intervals;
         qint64 last = -1;
       };
       auto sync = std::make_shared<Sync>();
       sync->clock.start();
       PlayerController *audio = e->audioPlayer();
       const auto connection = QObject::connect(audio, &PlayerController::positionChanged, audio, [e, audio, sync] {
         const qint64 now = sync->clock.nsecsElapsed();
         if (sync->last >= 0) sync->intervals.push_back(double(now - sync->last) / 1e6);
         sync->last = now;
         for (const auto &track : e->timeline().tracks) {
           if (track.kind != ::wam::editor::TrackKind::Audio) continue;
           const double playhead = e->playhead();
           for (const auto &clip : track.clips) {
             const double start = ::wam::editor::toSeconds(clip.start);
             if (start <= playhead && playhead < ::wam::editor::toSeconds(clip.end()) && audio->playing())
               sync->offsets.push_back((playhead - start + ::wam::editor::toSeconds(clip.in) - audio->position()) * 1000);
           }
           break;
         }
       });
       QTimer::singleShot(std::max(500, c.fields.value(1).toInt()), audio, [connection, sync] {
         QObject::disconnect(connection);
         double sum = 0, abs = 0, max = 0, isum = 0;
         for (double o : sync->offsets) { sum += o; abs += std::abs(o); max = std::max(max, std::abs(o)); }
         for (double i : sync->intervals) isum += i;
         const double n = std::max<std::size_t>(1, sync->offsets.size());
         Report(QLatin1StringView("EDITOR_SYNC"))
             .add("samples", int(sync->offsets.size())).add("mean_ms", sum / n, 1).add("abs_ms", abs / n, 1)
             .add("max_ms", max, 1)
             .add("interval_ms", sync->intervals.empty() ? 0.0 : isum / double(sync->intervals.size()), 1);
       });
     }},
    // editorsource:<bin index>: open that bin item in the Source monitor.
    {QLatin1StringView("editorsource"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) {
         const QVariantList media = e->media();
         const int index = c.fields.value(1).toInt();
         if (index >= 0 && index < media.size())
           e->loadSource(media[index].toMap().value(QStringLiteral("id")).toInt());
       }
     }},
    // editorsourcemark:in|out:<seconds> | editorsourcemark:clear -- move the
    // source there and mark, as I / O in the Source monitor do.
    {QLatin1StringView("editorsourcemark"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) {
         const QString which = c.fields.value(1);
         if (which == QLatin1String("clear")) {
           e->sourceClearMarks();
           return;
         }
         e->sourceSeek(c.number(2));
         if (which == QLatin1String("in")) e->sourceMarkIn();
         else e->sourceMarkOut();
       }
     }},
    // editormark:in|out:<seconds> -- the timeline's In or Out there (the
    // playhead moves, as with I / O on the Program monitor).
    {QLatin1StringView("editormark"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) {
         e->setPlayhead(c.number(2));
         if (c.fields.value(1) == QLatin1String("in")) e->setMarkIn();
         else e->setMarkOut();
       }
     }},
    // editorsourceedit:insert|overwrite|fit -- the three-point edit;
    // editorsourcetake:<0|1 picture>:<0|1 sound>;
    // editordropsource:<track>:<seconds> -- the Source monitor dropped there.
    {QLatin1StringView("editorsourceedit"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) {
         const QString how = c.fields.value(1);
         e->sourceEdit(how != QLatin1String("insert"), how == QLatin1String("fit"));
       }
     }},
    {QLatin1StringView("editorsourcetake"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) {
         e->setSourceTakesVideo(c.fields.value(1) == QLatin1String("1"));
         e->setSourceTakesAudio(c.fields.value(2) == QLatin1String("1"));
       }
     }},
    {QLatin1StringView("editordropsource"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) e->dropSource(c.fields.value(1).toInt(), c.number(2));
     }},
    // editortrimview:<track>:<index>:<start|end>:<seconds>:<roll|ripple> --
    // the two-up trim view as a drag of that edge shows it; editortrimview:end.
    {QLatin1StringView("editortrimview"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       if (e == nullptr) return;
       if (c.fields.value(1) == QLatin1String("end")) {
         e->endTrimView();
         return;
       }
       const auto &tracks = e->timeline().tracks;
       const auto t = std::size_t(c.fields.value(1).toInt()), i = std::size_t(c.fields.value(2).toInt());
       if (t < tracks.size() && i < tracks[t].clips.size())
         e->showTrimView(int(tracks[t].clips[i].id), c.fields.value(3) == QLatin1String("start"), c.number(4),
                         c.fields.value(5) == QLatin1String("roll"));
       const QVariantMap v = e->trimView();
       Report(QLatin1StringView("EDITOR_TRIMVIEW"))
           .add("active", v.value(QStringLiteral("active")).toBool())
           .add("left", v.value(QStringLiteral("leftName")).toString())
           .add("right", v.value(QStringLiteral("rightName")).toString())
           .add("leftat", v.value(QStringLiteral("leftAt")).toDouble(), 4)
           .add("rightat", v.value(QStringLiteral("rightAt")).toDouble(), 4);
     }},
    // editorimport:<path>: import into the bin only.
    {QLatin1StringView("editorimport"), [](const VerbContext &c) {
       if (EditorController *e = editorOf(c)) e->importMedia(c.resolve(c.tail(1)), false);
     }},
    // editorlayout: window rectangles of the editor's named items, and the
    // timeline's zoom and scroll, so a script can aim editormouse.
    {QLatin1StringView("editorlayout"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       QQuickWindow *quick = e != nullptr ? e->window() : nullptr;
       if (quick == nullptr) return;
       QJsonObject items;
       for (const char *name : {"binList", "binGrid", "timelineLanes", "programViewer", "timeline", "exportButton"}) {
         if (const auto *item = quick->findChild<QQuickItem *>(QString::fromLatin1(name))) {
           const QRectF r = item->mapRectToScene(item->boundingRect());
           items.insert(QString::fromLatin1(name), QJsonArray{r.x(), r.y(), r.width(), r.height()});
         }
       }
       const auto *timeline = quick->findChild<QQuickItem *>(QStringLiteral("timeline"));
       const auto *lanes = quick->findChild<QQuickItem *>(QStringLiteral("timelineLanes"));
       Report(QLatin1StringView("EDITOR_LAYOUT"))
           .add("items", QString::fromUtf8(QJsonDocument(items).toJson(QJsonDocument::Compact)), items)
           .add("pps", timeline != nullptr ? timeline->property("pixelsPerSecond").toDouble() : 0.0)
           .add("scrollx", lanes != nullptr ? lanes->property("contentX").toDouble() : 0.0)
           .add("tool", quick->property("tool").toString());
     }},
    // editormouse:<press|move|release|click>:<x>:<y>[:shift|cmd]: a left-button
    // mouse event at window point (x, y), delivered through the window.
    {QLatin1StringView("editormouse"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       QQuickWindow *quick = e != nullptr ? e->window() : nullptr;
       if (quick == nullptr) return;
       const QString kind = c.fields.value(1);
       const QPointF local(c.number(2), c.number(3));
       const QString mods = c.fields.value(4);
       const Qt::KeyboardModifiers modifiers = mods == QLatin1String("shift") ? Qt::ShiftModifier
                                              : mods == QLatin1String("cmd") ? Qt::ControlModifier : Qt::NoModifier;
       // A move names no button (it is not caused by one) and holds the left.
       const auto send = [&](QEvent::Type type, Qt::MouseButtons buttons) {
         QMouseEvent event(type, local, local, quick->mapToGlobal(local),
                           type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton, buttons, modifiers,
                           Qt::MouseEventSynthesizedByApplication);
         QCoreApplication::sendEvent(quick, &event);
       };
       if (kind == QLatin1String("press") || kind == QLatin1String("click"))
         send(QEvent::MouseButtonPress, Qt::LeftButton);
       if (kind == QLatin1String("move"))
         send(QEvent::MouseMove, Qt::LeftButton);
       if (kind == QLatin1String("release") || kind == QLatin1String("click"))
         send(QEvent::MouseButtonRelease, Qt::NoButton);
     }},
    // editorclicklane:<track>:<seconds>[:shift|cmd] -- a left click on that
    // track's lane at that time, through the window (as the pointer would:
    // delegates, or the overview's model hit-test, take it).
    {QLatin1StringView("editorclicklane"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       QQuickWindow *quick = e != nullptr ? e->window() : nullptr;
       if (quick == nullptr) return;
       const auto *timeline = quick->findChild<QQuickItem *>(QStringLiteral("timeline"));
       auto *lane = findItem(quick->contentItem(), QStringLiteral("lane%1").arg(c.fields.value(1).toInt()));
       if (timeline == nullptr || lane == nullptr) return;
       const double pps = timeline->property("pixelsPerSecond").toDouble();
       const QPointF at = lane->mapToScene(QPointF(c.number(2) * pps, lane->height() / 2));
       const QString mods = c.fields.value(3);
       const Qt::KeyboardModifiers modifiers = mods == QLatin1String("shift") ? Qt::ShiftModifier
                                              : mods == QLatin1String("cmd") ? Qt::ControlModifier : Qt::NoModifier;
       for (const auto type : {QEvent::MouseButtonPress, QEvent::MouseButtonRelease}) {
         QMouseEvent event(type, at, at, quick->mapToGlobal(at), Qt::LeftButton,
                           type == QEvent::MouseButtonPress ? Qt::LeftButton : Qt::NoButton, modifiers,
                           Qt::MouseEventSynthesizedByApplication);
         QCoreApplication::sendEvent(quick, &event);
       }
       Report(QLatin1StringView("EDITOR_CLICK"))
           .add("x", at.x(), 1).add("y", at.y(), 1)
           .add("hit", e->clipAt(c.fields.value(1).toInt(), c.number(2), 2 / std::max(1e-9, pps)))
           .add("selected", e->selectedClip());
     }},
    // editorresize:<w>:<h>: resize the editor window.
    {QLatin1StringView("editorresize"), [](const VerbContext &c) {
       EditorController *e = editorOf(c);
       if (e != nullptr && e->window() != nullptr)
         e->window()->resize(c.fields.value(1).toInt(), c.fields.value(2).toInt());
     }},
    // A window-server capture includes native layers. A Qt grab includes libmpv.
    {QLatin1StringView("editorvideograb"), [](const VerbContext &c) {
       if (auto *e = editorOf(c); e && e->window()) captureEditor(e->window(), c.tail(1), true);
     }},
    {QLatin1StringView("editorgrab"), [](const VerbContext &c) {
       if (auto *e = editorOf(c); e && e->window()) captureEditor(e->window(), c.tail(1), false);
     }},
    // editorframeexport:<composited|qml>:<source seconds>:<output stem>.
    // Capture the displayed frame, export the same edit, then quit when the
    // encoder finishes. The launch timeout also bounds a stalled decoder.
    {QLatin1StringView("editorframeexport"), [](const VerbContext &c) {
       auto *e = editorOf(c);
       if (!e || !e->window()) return;
       auto *timer = new QTimer(e->window());
       QObject::connect(timer, &QTimer::timeout, e, [e, timer, native = c.fields.value(1) == "composited",
                                                     seconds = c.number(2), stem = c.tail(3)] {
         auto *player = e->previewPlayer();
         if (!player) return;
         if (!PlayerControllerTestAccess::hasPausedFrameAt(*player, seconds)) {
           // A parked Qt window can go idle before the compatibility renderer
           // has a context. Drive the same scene pass the capture exercises.
           if (!native) static_cast<void>(e->window()->grabWindow());
           return;
         }
         timer->stop();
         timer->deleteLater();
         captureEditor(e->window(), stem + QStringLiteral(".png"), native);
         // The export queue still owns this signal's call stack. Let it
         // unwind before aboutToQuit destroys the editor and its controllers.
         QObject::connect(e, &EditorController::exportFinished, QCoreApplication::instance(),
                          &QCoreApplication::quit, Qt::QueuedConnection);
         e->exportTo(QUrl::fromLocalFile(stem + QStringLiteral(".mp4")));
       });
       timer->start(100);
     }},
    // gototime:<i>:<text>: open Go to Time, type <text>, press Enter; then
    // report whether it went and what the sheet says.
    {QLatin1StringView("gototime"), [](const VerbContext &c) {
       PlayerWindow *window = c.window();
       QVariant went;
       if (window == nullptr ||
           !QMetaObject::invokeMethod(window->qmlRoot(), "submitGoToTime", Q_RETURN_ARG(QVariant, went),
                                      Q_ARG(QVariant, c.tail(2))))
         return;
       const QObject *sheet = window->qmlRoot()->findChild<QObject *>(QStringLiteral("goToTimeSheet"));
       Report(QLatin1StringView("GOTOTIME"))
           .add("idx", c.index()).add("went", went.toBool())
           .add("open", sheet != nullptr && sheet->property("shown").toBool())
           .add("message", sheet != nullptr ? sheet->property("message").toString() : QString());
     }},
    // prefs: show Preferences (without activating, under the background
    // seam). prefsgrab:<path>: its QML scene to a PNG.
    {QLatin1StringView("prefs"), [](const VerbContext &c) { c.windows.showPreferences(); }},
    {QLatin1StringView("prefsgrab"), [](const VerbContext &c) {
       auto *quick = qobject_cast<QQuickWindow *>(c.windows.preferencesWindow());
       if (quick == nullptr) return;
       const QImage image = quick->grabWindow();
       const QString path = c.tail(1);
       Report(QLatin1StringView("GRAB"))
           .add("idx", -1).add("size", QStringLiteral("%1x%2").arg(image.width()).arg(image.height()))
           .add("saved", !image.isNull() && image.save(path)).add("path", path);
     }},
    // audiodevices:<uid>=<name>[;<uid>=<name>...]: the fake output device
    // list (test launches never list or bind real devices), as if devices
    // had arrived or left; empty for none.
    {QLatin1StringView("audiodevices"), [](const VerbContext &c) {
       auto *fake = dynamic_cast<FakeAudioDevices *>(c.windows.audioOutput()->system());
       if (fake == nullptr) return;
       std::vector<AudioOutputDevice> devices;
       for (const QString &entry : c.tail(1).split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
         const qsizetype equals = entry.indexOf(QLatin1Char('='));
         devices.push_back({entry.left(equals), equals < 0 ? entry : entry.mid(equals + 1)});
       }
       fake->set(std::move(devices));
     }},
    // audiooutput: the output device model and what the engines were told.
    {QLatin1StringView("audiooutput"), [](const VerbContext &c) {
       const AudioOutputModel *model = c.windows.audioOutput();
       QStringList names;
       for (const QVariant &device : model->devices())
         names.append(device.toMap().value(QStringLiteral("uid")).toString());
       QJsonArray mpv;
       for (const PlayerWindow *window : c.windows.windows())
         mpv.append(PlayerControllerTestAccess::mpvString(*window->controller(), "audio-device"));
       Report(QLatin1StringView("AUDIO_OUTPUT"))
           .add("selected", model->selectedUid())
           .add("missing", model->selectedMissing())
           .add("mpvdevice", model->mpvDevice())
           .add("native", qint64(macos::NativeEmbeddingSupport::audioOutputDevice()))
           .add("windows", QString::fromUtf8(QJsonDocument(mpv).toJson(QJsonDocument::Compact)), mpv)
           .add("devices", QLatin1Char('[') + names.join(QLatin1Char('|')) + QLatin1Char(']'),
                QJsonArray::fromStringList(names));
     }},
    // prefsscroll[:<fraction>]: scroll Preferences to that fraction of its
    // height (0 top, 1 bottom; default the bottom), for captures of the lower
    // sections.
    {QLatin1StringView("prefsscroll"), [](const VerbContext &c) {
       QObject *window = c.windows.preferencesWindow();
       QObject *scroll = window != nullptr ? window->findChild<QObject *>(QStringLiteral("settingsScroll")) : nullptr;
       if (scroll == nullptr) return;
       const double range = scroll->property("contentHeight").toDouble() - scroll->property("height").toDouble();
       scroll->setProperty("contentY", std::max(0.0, range * std::clamp(c.fields.value(1).isEmpty() ? 1.0 : c.number(1), 0.0, 1.0)));
     }},
    // remote:<command>[:<arg>]: a system remote command (media key, Control
    // Center) through the Now Playing fake: play, pause, toggle, next,
    // previous, position:<seconds>, skipforward, skipbackward.
    {QLatin1StringView("remote"), [](const VerbContext &c) {
       auto *fake = dynamic_cast<RecordingNowPlayingCenter *>(c.windows.nowPlaying()->center());
       const auto command = remoteCommandNamed(c.fields.value(1));
       if (fake == nullptr || !command) {
         qCritical().noquote() << "WAM_TEST_WINDOW_SCRIPT: no remote command" << c.fields.value(1);
         return;
       }
       Report(QLatin1StringView("REMOTE"))
           .add("command", c.fields.value(1)).add("handled", fake->inject(*command, c.number(2)));
     }},
    // nowplaying: what the Now Playing fake was last told, and which window
    // it follows (-1 none).
    {QLatin1StringView("nowplaying"), [](const VerbContext &c) {
       auto *fake = dynamic_cast<RecordingNowPlayingCenter *>(c.windows.nowPlaying()->center());
       if (fake == nullptr) return;
       int target = -1;
       for (qsizetype i = 0; i < c.windows.windows().size(); ++i)
         if (c.windows.windows().at(i)->controller() == c.windows.nowPlaying()->target())
           target = int(i);
       const NowPlayingState state = fake->current.value_or(NowPlayingState{});
       Report(QLatin1StringView("NOWPLAYING"))
           .add("active", fake->current.has_value())
           .add("target", target)
           .add("publishes", fake->publishes)
           .add("clears", fake->clears)
           .add("duration", state.duration, 3)
           .add("elapsed", state.elapsed, 3)
           .add("rate", state.rate, 3)
           .add("playing", state.playing)
           .add("next", state.canNext)
           .add("previous", state.canPrevious)
           .add("skip", state.skipInterval)
           .add("title", state.title);
     }},
    // autoadvance:<0|1>: the "Play next file in folder automatically" preference.
    {QLatin1StringView("autoadvance"), [](const VerbContext &c) {
       c.windows.settings().setAutoAdvance(c.fields.value(1).toInt() != 0);
     }},
    // mediainfo:<i>: the Media Info rows the window would show, and whether
    // its card is open.
    {QLatin1StringView("mediainfo"), [](const VerbContext &c) {
       PlayerWindow *window = c.window();
       if (window == nullptr) return;
       QJsonArray rows;
       QStringList text;
       for (const QVariant &entry : window->controller()->mediaInfo()) {
         const QVariantMap row = entry.toMap();
         rows.append(QJsonObject::fromVariantMap(row));
         text.append(row.value(QStringLiteral("label")).toString() + QLatin1Char('=') +
                     row.value(QStringLiteral("value")).toString());
       }
       Report(QLatin1StringView("MEDIAINFO"))
           .add("idx", c.index()).add("open", rootFlag(window, "mediaInfoOpen"))
           .add("rows", QLatin1Char('[') + text.join(QLatin1Char('|')) + QLatin1Char(']'), rows);
     }},
    // queueop:<i>:<op>[:<args>]: the queue panel's edits without its dialogs
    // or a pointer: move:<from>:<to>, remove:<index>, clear, shuffle:<seed>,
    // add:<path>[;<path>...] (Add Files…), addfolder:<dir> (Add Folder…), and
    // key:<sequence> (a key press delivered to the panel's list, e.g.
    // key:Down, key:Alt+Up, key:Return, key:Delete).
    {QLatin1StringView("queueop"), [](const VerbContext &c) {
       PlayerWindow *window = c.window();
       PlayQueueController *queue = window != nullptr ? window->queue() : nullptr;
       if (queue == nullptr) return;
       const QString op = c.fields.value(2);
       bool done = true;
       if (op == QStringLiteral("move")) {
         done = queue->move(c.fields.value(3).toInt(), c.fields.value(4).toInt());
       } else if (op == QStringLiteral("remove")) {
         done = queue->remove(c.fields.value(3).toInt());
       } else if (op == QStringLiteral("clear")) {
         done = queue->clear();
       } else if (op == QStringLiteral("shuffle")) {
         done = queue->shuffle(c.fields.value(3).toUInt());
       } else if (op == QStringLiteral("add")) {
         QList<QUrl> urls;
         for (const QString &path : c.tail(3).split(QLatin1Char(';'), Qt::SkipEmptyParts))
           if (const QUrl target = c.resolve(path); target.isValid()) urls.append(target);
         done = queue->addUrls(urls) > 0;
       } else if (op == QStringLiteral("addfolder")) {
         queue->addFolder(QUrl::fromLocalFile(c.tail(3)));
       } else if (op == QStringLiteral("key")) {
         auto *list = window->qmlRoot()->findChild<QQuickItem *>(QStringLiteral("queueList"));
         const QKeyCombination key = QKeySequence::fromString(c.fields.value(3))[0];
         done = list != nullptr && list->isVisible();
         if (done) {
           list->forceActiveFocus();
           QKeyEvent press(QEvent::KeyPress, key.key(), key.keyboardModifiers());
           QCoreApplication::sendEvent(list, &press);
           done = press.isAccepted();
         }
       } else {
         qCritical().noquote() << "WAM_TEST_WINDOW_SCRIPT: no queue op" << op;
         return;
       }
       Report(QLatin1StringView("QUEUEOP")).add("idx", c.index()).add("op", op).add("done", done);
     }},
    // queuepanel:<i>: whether the queue panel is open, its selected row, its
    // rows and how many of their thumbnails have arrived.
    {QLatin1StringView("queuepanel"), [](const VerbContext &c) {
       PlayerWindow *window = c.window();
       if (window == nullptr) return;
       auto *panel = window->qmlRoot()->findChild<QQuickItem *>(QStringLiteral("queuePanel"));
       auto *list = window->qmlRoot()->findChild<QQuickItem *>(QStringLiteral("queueList"));
       QVariant ready;
       if (panel != nullptr)
         QMetaObject::invokeMethod(panel, "readyThumbnails", Q_RETURN_ARG(QVariant, ready));
       const QPointF origin = panel != nullptr ? panel->mapToScene(QPointF()) : QPointF();
       Report(QLatin1StringView("QUEUEPANEL"))
           .add("idx", c.index())
           .add("open", panel != nullptr && panel->property("shown").toBool())
           .add("visible", panel != nullptr && panel->property("visible").toBool())
           .add("selected", list != nullptr ? list->property("currentIndex").toInt() : -1)
           .add("rows", list != nullptr ? list->property("count").toInt() : -1)
           .add("thumbs", ready.toInt())
           .add("focus", list != nullptr && list->hasActiveFocus())
           .add("x", origin.x()).add("y", origin.y())
           .add("w", panel != nullptr ? panel->width() : 0.0).add("h", panel != nullptr ? panel->height() : 0.0);
     }},
    // subtitlestyle:<i>: the text subtitle layer as drawn (font size, layer
    // geometry in the scene) and the size/raise settings it follows.
    {QLatin1StringView("subtitlestyle"), [](const VerbContext &c) {
       PlayerWindow *window = c.window();
       if (window == nullptr) return;
       auto *layer = window->qmlRoot()->findChild<QQuickItem *>(QStringLiteral("subtitleLayer"));
       auto *text = window->qmlRoot()->findChild<QQuickItem *>(QStringLiteral("subtitleText"));
       auto *stage = window->qmlRoot()->findChild<QQuickItem *>(QStringLiteral("videoStage"));
       if (layer == nullptr || text == nullptr || stage == nullptr) return;
       const QPointF origin = layer->mapToItem(stage, QPointF());
       Report(QLatin1StringView("SUBTITLESTYLE"))
           .add("idx", c.index())
           .add("pixel", text->property("font").value<QFont>().pixelSize())
           .add("visible", layer->isVisible())
           .add("y", origin.y()).add("h", layer->height())
           .add("bottom", stage->height() - origin.y() - layer->height())
           .add("stage", stage->height())
           .add("scale", c.windows.settings().subtitleScale())
           .add("raise", c.windows.settings().subtitleRaise());
     }},
    // videotransform:<i>: View > Rotate / Flip and Deinterlace as the
    // controller holds them, the size the window shapes itself to, the turn
    // the native display layer really carries (-1: no layer) and what mpv
    // holds (empty on the native route).
    {QLatin1StringView("videotransform"), [](const VerbContext &c) {
       PlayerWindow *window = c.window();
       if (window == nullptr) return;
       const PlayerController *player = window->controller();
       QQuickWindow *quick = window->window();
       const QVariantMap mpv = player->mpvVideoTransformState();
       Report(QLatin1StringView("VIDEOTRANSFORM"))
           .add("idx", c.index())
           .add("rotation", player->videoRotation())
           .add("fliph", player->videoFlipHorizontal())
           .add("flipv", player->videoFlipVertical())
           .add("deinterlace", player->deinterlace())
           .add("native", player->property("nativeRoute").toBool())
           .add("size", QStringLiteral("%1x%2").arg(player->videoDisplaySize().width())
                            .arg(player->videoDisplaySize().height()))
           .add("layerturn", quick != nullptr ? macos_window_chrome::appliedVideoTurn(quick) : -1)
           .add("geom", quick != nullptr ? QStringLiteral("%1x%2").arg(quick->width()).arg(quick->height())
                                         : QString())
           .add("mpv", QString::fromUtf8(QJsonDocument(QJsonObject::fromVariantMap(mpv)).toJson(QJsonDocument::Compact)),
                QJsonObject::fromVariantMap(mpv));
     }},
    // pinch:<i>:<scale>: a trackpad pinch over the picture, as the Cocoa
    // plugin delivers one (BeginNativeGesture, ZoomNativeGesture steps that
    // multiply to <scale>, EndNativeGesture), then what the window did.
    {QLatin1StringView("pinch"), [](const VerbContext &c) {
       PlayerWindow *window = c.window();
       QQuickWindow *quick = window != nullptr ? window->window() : nullptr;
       if (quick == nullptr) return;
       static const QPointingDevice *pad = [] {
         auto *device = new QPointingDevice(QStringLiteral("WAM test trackpad"), 0x7a11,
                                            QInputDevice::DeviceType::TouchPad,
                                            QPointingDevice::PointerType::Finger,
                                            QInputDevice::Capability::Position, 2, 0);
         QWindowSystemInterface::registerInputDevice(device);
         return device;
       }();
       const double target = std::clamp(c.number(2), 0.1, 10.0);
       const QPointF local(quick->width() * 0.5, quick->height() * 0.35);
       const QPointF global = quick->position() + local;
       const auto send = [&](Qt::NativeGestureType type, double value) {
         QNativeGestureEvent event(type, pad, 2, local, local, global, value, QPointF());
         QCoreApplication::sendEvent(quick, &event);
       };
       constexpr int kSteps = 8;
       const double step = std::pow(target, 1.0 / kSteps) - 1.0;
       send(Qt::BeginNativeGesture, 0);
       for (int i = 0; i < kSteps; ++i) send(Qt::ZoomNativeGesture, step);
       send(Qt::EndNativeGesture, 0);
       QObject *pinch = window->qmlRoot()->findChild<QObject *>(QStringLiteral("videoPinch"));
       Report(QLatin1StringView("PINCH"))
           .add("idx", c.index()).add("scale", target, 3)
           .add("outcome", pinch != nullptr ? pinch->property("lastOutcome").toString() : QStringLiteral("?"))
           .add("enabled", pinch != nullptr && pinch->property("enabled").toBool());
     }},
    // report: WAM_TEST_WINDOWS, then WINDOW / DIALOG / SUBTITLES per window.
    {QLatin1StringView("report"), [](const VerbContext &c) { reportWindows(c.windows); }},
};

const Verb *findVerb(QStringView text) {
  const qsizetype colon = text.indexOf(QLatin1Char(':'));
  const QStringView head = colon < 0 ? text : text.first(colon);
  for (const Verb &verb : kVerbs)
    if (head == verb.name)
      return &verb;
  return nullptr;
}

// Reads the scripts. Every malformed entry is printed; any one fails the load.
struct ScriptParser {
  bool failed = false;

  void reject(const char *name, const QByteArray &entry, const char *why) {
    qCritical().noquote() << QStringLiteral("%1: %2 in entry '%3'")
                                 .arg(QLatin1StringView(name), QLatin1StringView(why), QString::fromUtf8(entry));
    failed = true;
  }

  // `name`'s comma-separated entries as (text, number), split at the '@'
  // next to the number. Empty entries are skipped.
  std::vector<std::pair<QByteArray, QByteArray>> entries(const char *name, bool numberFirst) {
    std::vector<std::pair<QByteArray, QByteArray>> result;
    for (const QByteArray &raw : qgetenv(name).split(',')) {
      const QByteArray entry = raw.trimmed();
      if (entry.isEmpty())
        continue;
      const qsizetype at = numberFirst ? entry.indexOf('@') : entry.lastIndexOf('@');
      if (at <= 0 || at == entry.size() - 1) {
        reject(name, entry, "expected <a>@<b>");
        continue;
      }
      QByteArray text = entry.left(at).trimmed();
      QByteArray number = entry.sliced(at + 1).trimmed();
      if (numberFirst)
        std::swap(text, number);
      result.emplace_back(text, number);
    }
    return result;
  }

  std::vector<TestSeams::SeekStep> seeks(const char *name) {
    std::vector<TestSeams::SeekStep> steps;
    for (const auto &[target, when] : entries(name, false)) {
      bool targetOk = false;
      bool whenOk = false;
      const TestSeams::SeekStep step{target.toDouble(&targetOk), when.toDouble(&whenOk)};
      if (!targetOk || !whenOk || !std::isfinite(step.target) || !std::isfinite(step.when) ||
          step.target < 0.0 || step.when < 0.0)
        reject(name, target + '@' + when, "expected non-negative seconds");
      else
        steps.push_back(step);
    }
    return steps;
  }

  std::vector<TestSeams::TimedStep> timed(const char *name, bool delayFirst) {
    std::vector<TestSeams::TimedStep> steps;
    for (const auto &[text, delay] : entries(name, delayFirst)) {
      bool ok = false;
      const int milliseconds = delay.toInt(&ok);
      if (!ok || milliseconds < 0)
        reject(name, text + '@' + delay, "expected a non-negative millisecond delay");
      else
        steps.push_back({QString::fromUtf8(text), milliseconds});
    }
    return steps;
  }
};

std::optional<QRect> parseGeometry(const QByteArray &value) {
  static const QRegularExpression pattern(QStringLiteral("^(\\d+)x(\\d+)\\+(-?\\d+)\\+(-?\\d+)$"));
  const QRegularExpressionMatch match = pattern.match(QString::fromLatin1(value).trimmed());
  if (!match.hasMatch())
    return std::nullopt;
  const QRect rect(match.captured(3).toInt(), match.captured(4).toInt(), match.captured(1).toInt(),
                   match.captured(2).toInt());
  if (rect.width() < 64 || rect.height() < 64)
    return std::nullopt;
  return rect;
}

std::optional<TestSeams> &storage() {
  static std::optional<TestSeams> seams;
  return seams;
}

// Cumulative delays from now. Precise timers: coarse ones merge short
// successive steps into bursts.
void schedule(QObject *context, const std::vector<TestSeams::TimedStep> &steps,
              const std::function<void(const QString &)> &run) {
  int cumulative = 0;
  for (const TestSeams::TimedStep &step : steps) {
    cumulative += step.delayMilliseconds;
    QTimer::singleShot(cumulative, Qt::PreciseTimer, context, [run, text = step.text] { run(text); });
  }
}

// WAM_TEST_SEEK_SCRIPT "target@when,...": once playback first reaches `when`
// seconds, replay one scrubber drag to `target` on the first window through
// beginScrub / previewSeekTo / endScrub, so both the preview lane and the
// exact commit are exercised.
void startSeekScript(PlayerController *player, std::vector<TestSeams::SeekStep> script) {
  struct State {
    std::vector<TestSeams::SeekStep> script;
    std::size_t index = 0;
    int attempts = 0;
    bool busy = false;
    bool awaiting = false;
    double target = 0.0;
    QElapsedTimer clock;
    qint64 issuedMs = 0;
  };
  auto state = std::make_shared<State>();
  state->script = std::move(script);
  state->clock.start();
  QObject::connect(player, &PlayerController::positionChanged, player, [player, state] {
    if (state->index >= state->script.size())
      return;
    // A commit is admitted only while the session is prepared with no commit
    // in flight, so a gesture can be refused for reasons that clear on their
    // own: confirm each seek by arrival and retry a bounded number of times.
    if (state->awaiting) {
      if (std::abs(player->position() - state->target) <= 1.0) {
        state->awaiting = false;
        state->attempts = 0;
        ++state->index;
      } else if (state->clock.elapsed() - state->issuedMs > 2500) {
        state->awaiting = false;
        if (++state->attempts >= 5) {
          state->attempts = 0;
          ++state->index;
        }
      }
      return;
    }
    if (state->busy)
      return;
    const double duration = player->duration();
    const TestSeams::SeekStep &next = state->script[state->index];
    if (duration <= 0.0 || !player->playing() || player->position() < next.when)
      return;
    const double target = std::min(next.target, duration);
    state->busy = true;
    // Press, three motion previews, release-commit, at a real drag's pacing
    // so the preview lane decodes before the commit lands.
    player->beginScrub();
    player->previewSeekTo(std::max(0.0, target - 0.5));
    QTimer::singleShot(120, player, [player, target] { player->previewSeekTo(std::max(0.0, target - 0.25)); });
    QTimer::singleShot(240, player, [player, target] { player->previewSeekTo(target); });
    const auto release = [player, state, target] {
      player->endScrub(target);
      state->target = target;
      state->issuedMs = state->clock.elapsed();
      state->awaiting = true;
      state->busy = false;
    };
    if (wamEnvironmentTruth("WAM_TEST_SEEK_WAIT_FOR_PREVIEW")) {
      // The lifetime test needs an actual preview draw before release cancels
      // the lane. Its launch deadline still fails a preview that never lands.
      auto *timer = new QTimer(player);
      QObject::connect(timer, &QTimer::timeout, player, [timer, player, release] {
        if (!PlayerControllerTestAccess::previewPending(*player)) {
          timer->stop();
          timer->deleteLater();
          release();
        }
      });
      QTimer::singleShot(360, timer, [timer] { timer->start(20); });
    } else {
      QTimer::singleShot(360, player, release);
    }
  });
}

// WAM_TEST_CAPTION_OUTPUT: request captions on the first window one second
// in, and report when a live and then a committed cue is stably on screen.
void startCaptionReceipt(PlayerWindow &first, const QString &output) {
  PlayerController *player = first.controller();
  QQuickWindow *window = first.window();
  struct LiveReceipt {
    QElapsedTimer clock;
    bool live = false;
    bool committed = false;
    QString previous;
  };
  auto receipt = std::make_shared<LiveReceipt>();
  QObject::connect(window, &QQuickWindow::frameSwapped, player, [player, window, receipt] {
    if (!receipt->clock.isValid()) return;
    auto *item = window->findChild<QQuickItem *>(QStringLiteral("subtitleText"));
    if (!item || !item->isVisible()) return;
    const auto text = item->property("text").toString();
    const bool stable = !text.isEmpty() && text == receipt->previous;
    receipt->previous = text;
    if (!stable) {
      if (!text.isEmpty()) window->update();
      return;
    }
    if (!receipt->live && player->captionTranscribing() && !player->captionTrackCommitted()) {
      receipt->live = true;
      qInfo() << "caption-screen: live_ms=" << receipt->clock.elapsed() << "position=" << player->position()
              << "text=" << text;
    }
    if (!receipt->committed && player->captionTrackCommitted()) {
      receipt->committed = true;
      qInfo() << "caption-screen: committed_ms=" << receipt->clock.elapsed() << "position=" << player->position()
              << "text=" << text;
    }
  }, Qt::QueuedConnection);
  QObject::connect(player, &PlayerController::subtitleTracksChanged, window, [window] { window->update(); });
  QTimer::singleShot(1000, player, [player, output, receipt] {
    receipt->clock.start();
    qInfo() << "caption-screen: request playing=" << player->playing();
    player->generateCaptionsTo(QUrl::fromLocalFile(output));
  });
  QObject::connect(player, &PlayerController::captionStatusChanged, player,
                   [player] { qInfo().noquote() << "caption-proof:" << player->captionStatus(); });
}

// WAM_TEST_CAPTION_METRICS: the worst UI-thread gap while captions run.
void startCaptionHeartbeat(QGuiApplication &app, PlayerController *player) {
  struct Heartbeat {
    QElapsedTimer clock;
    qint64 last = 0;
    qint64 maximum = 0;
    unsigned samples = 0;
  };
  auto heartbeat = std::make_shared<Heartbeat>();
  heartbeat->clock.start();
  auto *timer = new QTimer(player);
  timer->setInterval(10);
  QObject::connect(timer, &QTimer::timeout, player, [heartbeat] {
    const auto now = heartbeat->clock.elapsed();
    heartbeat->maximum = std::max(heartbeat->maximum, now - heartbeat->last);
    heartbeat->last = now;
    ++heartbeat->samples;
  });
  QObject::connect(&app, &QCoreApplication::aboutToQuit, player, [heartbeat] {
    qInfo() << "caption-heartbeat max_gap_ms=" << heartbeat->maximum << "samples=" << heartbeat->samples;
  });
  timer->start();
}

} // namespace

void watchEditorForTests(EditorController &editor) {
  QObject::connect(&editor, &EditorController::importFinished, &editor, [](const QString &path, bool ok) {
    Report(QLatin1StringView("EDITOR_IMPORT")).add("ok", ok).add("name", QFileInfo(path).fileName());
  });
  QObject::connect(&editor, &EditorController::cutMeasured, &editor, [](bool swapped, double milliseconds) {
    Report(QLatin1StringView("EDITOR_CUT")).add("swapped", swapped).add("ms", milliseconds, 1);
  });
  QObject::connect(&editor, &EditorController::exportFinished, &editor, [&editor](bool ok, const QString &message) {
    Report(QLatin1StringView("EDITOR_EXPORT")).add("ok", ok).add("message", message);
    reportEditor(editor);
  });
}

bool loadTestSeams() {
  if (!NativeBenchmarkTelemetry::instance().enabled())
    return true;
  TestSeams seams;
  seams.background = wamEnvironmentTruth("WAM_TEST_BACKGROUND");
  seams.muted = wamEnvironmentTruth("WAM_TEST_MUTED");
  seams.noVideoHardware = wamEnvironmentTruth("WAM_TEST_NO_VIDEO_HARDWARE");
  seams.geometry = parseGeometry(qgetenv("WAM_TEST_GEOMETRY"));
  seams.allWindowGeometry = wamEnvironmentTruth("WAM_TEST_ALL_WINDOW_GEOMETRY");
  seams.noticeTrace = qEnvironmentVariableIsSet("WAM_TEST_NOTICE_TRACE");
  seams.captionMetrics = qEnvironmentVariableIsSet("WAM_TEST_CAPTION_METRICS");
  seams.captionEngineWhisper = qgetenv("WAM_TEST_CAPTION_ENGINE") == "whisper";
  seams.captionOutput = qEnvironmentVariable("WAM_TEST_CAPTION_OUTPUT");
  seams.captureRec709 = wamEnvironmentTruth("WAM_TEST_CAPTURE_REC709");
  seams.screenshotDirectory = qEnvironmentVariable("WAM_TEST_SCREENSHOT_DIR");
  seams.capturePhysical = qEnvironmentVariableIntValue("WAM_TEST_CAPTURE_PHYSICAL") == 1;
  seams.openDelayMilliseconds = std::min(qEnvironmentVariableIntValue("WAM_TEST_OPEN_DELAY_MS"), 15000);
  seams.quitAfterMilliseconds = std::max(qEnvironmentVariableIntValue("WAM_TEST_QUIT_AFTER_MS"), 0);
  seams.quitThroughMenu = qEnvironmentVariable("WAM_TEST_QUIT_MODE") == QStringLiteral("menu");
  ScriptParser parser;
  seams.seekScript = parser.seeks("WAM_TEST_SEEK_SCRIPT");
  seams.reopenScript = parser.timed("WAM_TEST_REOPEN_SCRIPT", true);
  seams.windowScript = parser.timed("WAM_TEST_WINDOW_SCRIPT", false);
  for (const TestSeams::TimedStep &step : seams.windowScript)
    if (findVerb(step.text) == nullptr)
      parser.reject("WAM_TEST_WINDOW_SCRIPT", step.text.toUtf8(), "unknown verb");
  if (parser.failed)
    return false;
  storage() = std::move(seams);
  return true;
}

const TestSeams *testSeams() noexcept {
  const std::optional<TestSeams> &seams = storage();
  return seams ? &*seams : nullptr;
}

void armTestSeamsBeforeApplication() {
  const TestSeams *seams = testSeams();
  if (seams == nullptr)
    return;
#if defined(WAM_ENABLE_AVCODEC_STAGE)
  if (seams->noVideoHardware)
    macos::NativeEmbeddingSupport::setTestNoVideoHardware(true);
#endif
  // The Qt cocoa plugin's own guard on the activateIgnoringOtherApps: it
  // performs "to avoid launching behind the terminal" -- the focus steal
  // WAM_TEST_BACKGROUND exists to stop. Only if the environment is silent.
  if (seams->background && !qEnvironmentVariableIsSet("QT_MAC_DISABLE_FOREGROUND_APPLICATION_TRANSFORM"))
    qputenv("QT_MAC_DISABLE_FOREGROUND_APPLICATION_TRANSFORM", "1");
  if (seams->background && seams->allWindowGeometry)
    QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
  if (seams->muted)
    macos::NativeEmbeddingSupport::setTestMuted(true);
}

void armTestSeamsAfterApplication() {
  // NSApp exists and no window is shown: the accessory policy costs no
  // visible activation flicker here.
  if (const TestSeams *seams = testSeams(); seams != nullptr && seams->background) {
    // CFPreferences reads the logged-in user's editor layout even with the
    // launcher's isolated HOME. Keep QtCore.Settings in that home's INI file.
    QSettings::setDefaultFormat(QSettings::IniFormat);
    macos_window_chrome::adoptBackgroundLaunchPolicy();
  }
}

void startTestSeams(QGuiApplication &app, WindowManager &windows, PlayerWindow &first, UrlResolver resolve) {
  const TestSeams *seams = testSeams();
  if (seams == nullptr)
    return;
  PlayerController *player = first.controller();
  if (seams->noticeTrace) {
    const auto reportNotice = [player] {
      const QJsonObject record{{"record", "notice_state"}, {"notice", player->lastNotice()}, {"error", player->lastError()}};
      qInfo().noquote() << QJsonDocument(record).toJson(QJsonDocument::Compact);
    };
    QObject::connect(player, &PlayerController::lastNoticeChanged, player, reportNotice);
    QObject::connect(player, &PlayerController::lastErrorChanged, player, reportNotice);
    reportNotice();
  }
  // The seek and reopen drivers are bound to the FIRST window: they are
  // single-session measurement tools. A reopen replaces that window's media
  // so its lineage is a warm open, with no launch or window startup in it.
  if (!seams->seekScript.empty())
    startSeekScript(player, seams->seekScript);
  if (seams->captionMetrics)
    startCaptionHeartbeat(app, player);
  if (!seams->captionOutput.isEmpty())
    startCaptionReceipt(first, seams->captionOutput);
  schedule(player, seams->reopenScript, [player, resolve](const QString &path) {
    const QUrl target = resolve(path);
    if (target.isValid())
      player->open(target);
  });
  schedule(&windows, seams->windowScript, [&windows, resolve](const QString &verb) {
    const QStringList fields = verb.split(QLatin1Char(':'));
    findVerb(verb)->run(VerbContext{windows, resolve, fields});
  });
  // Orderly quit: telemetry commits its buffered facts at the terminal drain,
  // which only runs when the event loop quits (a signal loses them).
  if (seams->quitAfterMilliseconds > 0) {
    QTimer::singleShot(seams->quitAfterMilliseconds, &app, [&windows, menu = seams->quitThroughMenu] {
      if (menu) {
        if (QObject *item = windows.findChild<QObject *>(QStringLiteral("wamQuitMenuItem"))) {
          QMetaObject::invokeMethod(item, "triggered", Qt::DirectConnection);
          return;
        }
        qFatal("Quit menu item was not found");
      }
      QCoreApplication::quit();
    });
  }
}

} // namespace wam::qt
