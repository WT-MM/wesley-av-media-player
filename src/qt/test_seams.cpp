#include "test_seams.hpp"

#include "audio_output.hpp"
#include "macos_window_chrome.hpp"
#include "native_benchmark_telemetry.hpp"
#include "qt/native_playback_owner.hpp"
#include "platform/macos/native_embedding_support.hpp"
#include "mpv_video_item.hpp"
#include "now_playing.hpp"
#include "play_queue_controller.hpp"
#include "player_controller.hpp"
#include "window_manager.hpp"

#include <QAccessible>
#include <QColor>
#include <QCoreApplication>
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
#include <QPainter>
#include <QPointingDevice>
#include <QKeySequence>
#include <QMetaEnum>
#include <QQmlListReference>
#include <QQuickItem>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QStyleHints>
#include <QTimer>
#include <QVariantMap>
#include <QWheelEvent>
#include <qpa/qplatformaccessibility.h>
#include <qpa/qplatformintegration.h>
#include <qpa/qwindowsysteminterface.h>
#include <private/qguiapplication_p.h>

#include <libproc.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <csignal>
#include <memory>
#include <vector>
#include <thread>
#include <utility>

namespace wam::qt {

// Fault injection through the real owner/router notification and recovery
// boundaries (the `nativefail` verb).
struct NativePlaybackOwnerTestAccess {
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
  static NativeEngine::OutputDevice sessionOutput(const PlayerController &player) {
    return player.native_ ? player.native_->sessionOutput() : NativeEngine::OutputDevice{};
  }
  // Nothing is still landing: no open, track switch, seek or subtitle list, and
  // the engine has shown a frame for where the player says it is.
  static bool settled(const PlayerController &player) {
    if (!player.hasMedia() || player.loading() || player.audioTrackSwitching() ||
        !player.trackSwitchPicture().isEmpty() || player.reading_subtitles_)
      return false;
    // mpv answers a question at once, but the player hears of a finished seek by
    // a queued event, and mpv of a new one the same way: wait until both agree.
    if (!player.nativeRouteActive())
      return mpvString(player, "seeking") == QStringLiteral("no") &&
             std::abs(mpvString(player, "time-pos").toDouble() - player.position()) <= (player.playing() ? 0.5 : 0.001);
    return !player.nativeSeekInFlight() &&
           !std::holds_alternative<PlayerController::NativeFrameUnknown>(player.native_frame_);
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
    if (menu == nullptr)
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
  Report(QLatin1StringView("WINDOWS")).add("count", int(open.size()))
      .add("hidden", macos_window_chrome::applicationHidden())
      .add("active", macos_window_chrome::applicationActive());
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
        .add("speak", windows.settings().speakSubtitles())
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
        .add("zoomms", int(std::lround(macos_window_chrome::zoomAnimationSeconds() * 1000)))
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
          .add("atend", windows.settings().atEnd())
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

// The clock of the test_step and test_await records, and of the telemetry's
// monotonic_ns: how long the app took over a step, however late it ran.
qint64 monotonicMilliseconds() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch()).count();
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

// ---- Accessibility (the `ax*` verbs) ------------------------------------
// The tree VoiceOver can reach, read from inside the process so it needs no
// Accessibility grant. As the Cocoa bridge (qcocoaaccessibility.mm) does, the
// dump drops an invisible or offscreen interface with its subtree, and
// flattens the container roles below into their children.
bool cocoaFlattens(QAccessible::Role role) {
  switch (role) {
  case QAccessible::NoRole:
  case QAccessible::Client:
  case QAccessible::Pane:
  case QAccessible::Border:
  case QAccessible::ToolBar:
  case QAccessible::Application:
  case QAccessible::Window:
    return true;
  default:
    return false;
  }
}

bool cocoaPrunes(QAccessibleInterface *iface) {
  const QAccessible::State state = iface->state();
  return state.invisible || state.offscreen;
}

QString roleName(QAccessible::Role role) {
  const char *key = QMetaEnum::fromType<QAccessible::Role>().valueToKey(role);
  return key != nullptr ? QString::fromLatin1(key) : QString::number(int(role));
}

QJsonObject describe(QAccessibleInterface *iface, const QString &container) {
  const QAccessible::State state = iface->state();
  QJsonObject node{{QStringLiteral("role"), roleName(iface->role())},
                   {QStringLiteral("name"), iface->text(QAccessible::Name)},
                   {QStringLiteral("description"), iface->text(QAccessible::Description)},
                   {QStringLiteral("container"), container},
                   {QStringLiteral("focusable"), bool(state.focusable)},
                   {QStringLiteral("focused"), bool(state.focused)},
                   {QStringLiteral("disabled"), bool(state.disabled)},
                   {QStringLiteral("checkable"), bool(state.checkable)},
                   {QStringLiteral("checked"), bool(state.checked)}};
  if (iface->role() == QAccessible::EditableText) {
    node.insert(QStringLiteral("value"), iface->text(QAccessible::Value));
    node.insert(QStringLiteral("readOnly"), bool(state.readOnly));
  }
  if (iface->role() == QAccessible::ListItem)
    node.insert(QStringLiteral("selected"), bool(state.selected));
  if (QObject *object = iface->object()) {
    node.insert(QStringLiteral("type"), QString::fromLatin1(object->metaObject()->className()));
    if (!object->objectName().isEmpty())
      node.insert(QStringLiteral("objectName"), object->objectName());
  }
  if (QAccessibleValueInterface *value = iface->valueInterface()) {
    node.insert(QStringLiteral("value"), QJsonValue::fromVariant(value->currentValue()));
    node.insert(QStringLiteral("minimum"), QJsonValue::fromVariant(value->minimumValue()));
    node.insert(QStringLiteral("maximum"), QJsonValue::fromVariant(value->maximumValue()));
  }
  if (QObject *object = iface->object(); object != nullptr && object->property("accessibleValueText").isValid())
    node.insert(QStringLiteral("valueText"), object->property("accessibleValueText").toString());
  if (QAccessibleActionInterface *actions = iface->actionInterface())
    node.insert(QStringLiteral("actions"), QJsonArray::fromStringList(actions->actionNames()));
  const QRect rect = iface->rect();
  node.insert(QStringLiteral("rect"), QJsonArray{rect.x(), rect.y(), rect.width(), rect.height()});
  return node;
}

// Depth-first, in the order the bridge hands children to the client.
// `container` is the nearest unflattened ancestor's name: the scope inside
// which a VoiceOver user tells siblings apart.
void collect(QAccessibleInterface *iface, const QString &container, QJsonArray &nodes,
             const std::function<void(QAccessibleInterface *)> &visit = {}) {
  for (int i = 0; i < iface->childCount(); ++i) {
    QAccessibleInterface *child = iface->child(i);
    if (child == nullptr || !child->isValid())
      continue;
    if (cocoaPrunes(child)) {
      // Listed, so a test can say WHY an expected control is missing.
      if (qEnvironmentVariableIsSet("WAM_TEST_AX_PRUNED"))
        qInfo().noquote() << "WAM_TEST_AX_PRUNED" << child->text(QAccessible::Name)
                          << (child->state().invisible ? "invisible" : "offscreen") << child->rect();
      continue;
    }
    if (cocoaFlattens(child->role())) {
      collect(child, container, nodes, visit);
      continue;
    }
    nodes.append(describe(child, container));
    if (visit)
      visit(child);
    const QString name = child->text(QAccessible::Name);
    collect(child, name.isEmpty() ? container : container + QLatin1Char('/') + name, nodes, visit);
  }
}

QAccessibleInterface *windowAccessible(const VerbContext &c);
QQuickWindow *targetWindow(const VerbContext &c);

// Every reachable interface named `name`, depth-first.
QAccessibleInterface *findAccessible(QAccessibleInterface *root, const QString &name) {
  QAccessibleInterface *found = nullptr;
  QJsonArray scratch;
  collect(root, QString(), scratch, [&](QAccessibleInterface *iface) {
    if (found == nullptr && iface->text(QAccessible::Name) == name)
      found = iface;
  });
  return found;
}

// Announcements and focus moves, logged and then handed to the platform
// exactly as Qt would have, so VoiceOver still hears them.
void traceAccessibilityUpdate(QAccessibleEvent *event) {
  if (event->type() == QAccessible::Announcement) {
    const auto *announcement = static_cast<QAccessibleAnnouncementEvent *>(event);
    qInfo().noquote() << QJsonDocument(QJsonObject{
        {QStringLiteral("record"), QStringLiteral("test_ax_announcement")},
        {QStringLiteral("message"), announcement->message()},
        {QStringLiteral("assertive"), announcement->politeness() == QAccessible::AnnouncementPoliteness::Assertive}})
                             .toJson(QJsonDocument::Compact);
  } else if (event->type() == QAccessible::Focus) {
    QAccessibleInterface *iface = event->accessibleInterface();
    qInfo().noquote() << QJsonDocument(QJsonObject{
        {QStringLiteral("record"), QStringLiteral("test_ax_focus")},
        {QStringLiteral("name"), iface != nullptr ? iface->text(QAccessible::Name) : QString()},
        {QStringLiteral("role"), iface != nullptr ? roleName(iface->role()) : QString()}})
                             .toJson(QJsonDocument::Compact);
  }
  if (QPlatformIntegration *platform = QGuiApplicationPrivate::platformIntegration())
    if (QPlatformAccessibility *accessibility = platform->accessibility())
      accessibility->notifyAccessibilityUpdate(event);
}

// What an assistive client's first query does, plus the trace above.
void activateAccessibility() {
  static bool installed = false;
  if (!installed) {
    QAccessible::installUpdateHandler(traceAccessibilityUpdate);
    installed = true;
  }
  QAccessible::setActive(true);
}

// step(0..1) about 120 times a second for the given time, ending with step(1).
void animate(QObject *owner, int milliseconds, std::function<void(double)> step) {
  auto *timer = new QTimer(owner);
  timer->setTimerType(Qt::PreciseTimer);
  const qint64 start = monotonicMilliseconds();
  QObject::connect(timer, &QTimer::timeout, owner, [=] {
    const double done = std::min(1.0, double(monotonicMilliseconds() - start) / std::max(1, milliseconds));
    if (done >= 1) timer->deleteLater();
    step(done);
  });
  timer->start(8);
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
       const int held = childFlag(window, "trackSwitchPicture", "visible");
       QVariant taken;
       if (actions && QMetaObject::invokeMethod(actions, "triggerStageKey", Q_RETURN_ARG(QVariant, taken),
                                                 Q_ARG(QVariant, int(key[0].unicode()))))
         Report(QLatin1StringView("STAGEKEY")).add("key", key).add("taken", taken.toBool())
             .add("before", before, 4).add("after", window->controller()->position(), 4)
             .add("heldBefore", held).add("held", childFlag(window, "trackSwitchPicture", "visible"));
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
       for (const char *name : {"subtitleLayer", "transport", "playCluster", "utilityCluster", "volumeOsd", "loadingLabel",
                                "elapsedLabel", "durationLabel", "titleLabel", "timeline", "goToTimeSheet",
                                "trackSwitchPicture", "quickEditSheet", "queuePanel", "mediaInfoPanel"}) {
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
       QQuickWindow *quick = targetWindow(c);
       const PlayerWindow *window = c.window();
       if (quick == nullptr) return;
       QImage image = quick->grabWindow();
       // mpv's picture is a layer of its own beneath the scene: put it there.
       if (auto *video = window != nullptr && window->window() == quick ? window->qmlRoot()->findChild<MpvVideoItem *>() : nullptr;
           video != nullptr && !video->picture().isNull()) {
         QImage whole = video->picture();
         whole.setDevicePixelRatio(image.devicePixelRatio());
         QPainter(&whole).drawImage(QPoint(), image);
         image = whole;
       }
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
    // export:<i>:<path>: export the selection to <path> without the Save panel.
    {QLatin1StringView("export"), [](const VerbContext &c) {
       if (PlayerWindow *window = c.window())
         window->controller()->exportSelectionTo(QUrl::fromLocalFile(c.tail(2)));
     }},
    // exportas:<i>:<format>:<keep HDR 0|1>: choose both in the open sheet,
    // scroll to them, and report what it offers and says.
    {QLatin1StringView("exportas"), [](const VerbContext &c) {
       PlayerWindow *window = c.window();
       if (window == nullptr) return;
       PlayerController *player = window->controller();
       player->setExportFormat(static_cast<int>(c.number(2)));
       player->setExportKeepHdr(c.number(3) != 0.0);
       const auto find = [&](const char *name) {
         return window->qmlRoot()->findChild<QQuickItem *>(QString::fromLatin1(name));
       };
       QQuickItem *note = find("exportSdrNote"), *choice = find("exportHdrChoice"), *scroll = find("quickEditScroll");
       if (note == nullptr || choice == nullptr || scroll == nullptr) return;
       auto *content = scroll->property("contentItem").value<QQuickItem *>();
       const double most = scroll->property("contentHeight").toDouble() - scroll->height();
       scroll->setProperty("contentY", std::clamp(note->mapToItem(content, QPointF()).y() - scroll->height() * 0.6, 0.0, std::max(0.0, most)));
       Report(QLatin1StringView("EXPORTAS"))
           .add("format", player->exportFormat()).add("keep", player->exportKeepHdr())
           .add("choice", choice->isVisible())
           .add("note", note->isVisible() ? note->property("text").toString() : QString());
     }},
    // jobdialog:<i>:<stop|keep|Key>: click a button of the "stop the running
    // job?" dialog, or send the window that key (e.g. Return).
    {QLatin1StringView("jobdialog"), [](const VerbContext &c) {
       PlayerWindow *window = c.window();
       if (window == nullptr) return;
       const QString answer = c.fields.value(2);
       if (answer == QLatin1String("stop") || answer == QLatin1String("keep")) {
         QObject *button = window->qmlRoot()->findChild<QObject *>(answer + QStringLiteral("JobsButton"));
         if (button == nullptr || !QMetaObject::invokeMethod(button, "click"))
           qCritical().noquote() << "WAM_TEST_WINDOW_SCRIPT: no job dialog to answer";
         return;
       }
       QWindowSystemInterface::handleFocusWindowChanged<QWindowSystemInterface::SynchronousDelivery>(window->window());
       for (const auto type : {QEvent::KeyPress, QEvent::KeyRelease}) {
         QKeyEvent event(type, QKeySequence::fromString(answer)[0].key(), Qt::NoModifier);
         QCoreApplication::sendEvent(window->window(), &event);
       }
     }},
    // hide: what Cmd-H does.
    {QLatin1StringView("hide"), [](const VerbContext &) { macos_window_chrome::hideApplicationForTest(); }},
    // sessionquit: the quit macOS sends at logout. raise:<n>: signal <n>.
    {QLatin1StringView("sessionquit"), [](const VerbContext &) { macos_window_chrome::sendSessionEndQuitForTest(); }},
    {QLatin1StringView("raise"), [](const VerbContext &c) { std::raise(c.fields.value(1).toInt()); }},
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
         const QQmlListReference items(menus.at(m), "items");
         for (qsizetype i = 0; items.isValid() && i < items.count(); ++i) {
           QObject *item = items.at(i);
           if (only.isEmpty() && item->property("text").toString().startsWith(label)) {
             QMetaObject::invokeMethod(item, "activate");
             return;
           }
           // One level of submenus (Up Next, Open Recent), visible rows only.
           QObject *submenu = item->property("subMenu").value<QObject *>();
           if (submenu != nullptr && !only.isEmpty() && submenu->property("title").toString() != only)
             submenu = nullptr;
           if (submenu != nullptr) {
             QMetaObject::invokeMethod(submenu, "aboutToShow");
             const QQmlListReference rows(submenu, "items");
             for (qsizetype r = 0; rows.isValid() && r < rows.count(); ++r) {
               QObject *row = rows.at(r);
               if (row->property("visible").toBool() && row->property("text").toString().startsWith(label)) {
                 QMetaObject::invokeMethod(row, "activate");
                 return;
               }
             }
           }
         }
       }
       qCritical().noquote() << "WAM_TEST_WINDOW_SCRIPT: no menu item" << label;
     }},
    // axon: activate Qt accessibility the way a client's first query does
    // (and trace announcements/focus as test_ax_announcement/test_ax_focus).
    {QLatin1StringView("axon"), [](const VerbContext &) { activateAccessibility(); }},
    // axtree:<i>: one test_axtree record, the window's reachable
    // accessibility tree (see collect()).
    {QLatin1StringView("axtree"), [](const VerbContext &c) {
       activateAccessibility();
       QAccessibleInterface *root = windowAccessible(c);
       if (root == nullptr) return;
       QJsonArray nodes;
       collect(root, QString(), nodes);
       const QRect frame = targetWindow(c)->geometry();
       qInfo().noquote() << QJsonDocument(QJsonObject{{QStringLiteral("record"), QStringLiteral("test_axtree")},
                                                      {QStringLiteral("idx"), c.index()},
                                                      {QStringLiteral("target"), c.fields.value(1)},
                                                      {QStringLiteral("geom"), QJsonArray{frame.x(), frame.y(), frame.width(), frame.height()}},
                                                      {QStringLiteral("window"), root->text(QAccessible::Name)},
                                                      {QStringLiteral("nodes"), nodes}})
                                .toJson(QJsonDocument::Compact);
     }},
    // axaction:<i>:<action>:<name>: perform an accessibility action (Press,
    // Increase, Decrease, Toggle, SetFocus) on the reachable element named
    // <name>, the way VoiceOver's VO-Space or VO-arrows would.
    {QLatin1StringView("axaction"), [](const VerbContext &c) {
       activateAccessibility();
       QAccessibleInterface *root = windowAccessible(c);
       const QString action = c.fields.value(2);
       const QString name = c.tail(3);
       QAccessibleInterface *target = root != nullptr ? findAccessible(root, name) : nullptr;
       QAccessibleActionInterface *actions = target != nullptr ? target->actionInterface() : nullptr;
       const QString qtAction = action == QLatin1String("Press") ? QAccessibleActionInterface::pressAction()
           : action == QLatin1String("Increase") ? QAccessibleActionInterface::increaseAction()
           : action == QLatin1String("Decrease") ? QAccessibleActionInterface::decreaseAction()
           : action == QLatin1String("Toggle") ? QAccessibleActionInterface::toggleAction()
           : QAccessibleActionInterface::setFocusAction();
       const bool offered = actions != nullptr && actions->actionNames().contains(qtAction);
       if (offered)
         actions->doAction(qtAction);
       Report(QLatin1StringView("AXACTION"))
           .add("name", name).add("action", action).add("found", target != nullptr).add("offered", offered);
     }},
    // press:<i>:<Key>: a real key press + release through the window system
    // interface -- shortcut map first, then the focus item, then Qt Quick's
    // Tab focus chain -- on Qt's focus only; the app is never activated.
    {QLatin1StringView("press"), [](const VerbContext &c) {
       QQuickWindow *quick = targetWindow(c);
       if (quick == nullptr) return;
       const QKeyCombination key = QKeySequence::fromString(c.fields.value(2))[0];
       QWindowSystemInterface::handleFocusWindowChanged<QWindowSystemInterface::SynchronousDelivery>(quick);
       const QString text = key.key() == Qt::Key_Space ? QStringLiteral(" ")
           : key.key() == Qt::Key_Tab || key.key() == Qt::Key_Backtab ? QStringLiteral("\t")
           : key.key() == Qt::Key_Escape ? QStringLiteral("\x1b")
           : key.key() == Qt::Key_Return ? QStringLiteral("\r") : QString();
       // The Cocoa plugin offers a key to the shortcut map itself; an injected
       // key event does not go there.
       if (QWindowSystemInterface::handleShortcutEvent(quick, 0, key.key(), key.keyboardModifiers(), 0, 0, 0, text))
         return;
       for (QEvent::Type type : {QEvent::KeyPress, QEvent::KeyRelease})
         QWindowSystemInterface::handleKeyEvent<QWindowSystemInterface::SynchronousDelivery>(
             quick, type, key.key(), key.keyboardModifiers(), text);
     }},
    // click:<i>:<objectName>: the pointer enters over the middle of a named
    // item, left-clicks and leaves again, delivered to Qt inside this process.
    {QLatin1StringView("click"), [](const VerbContext &c) {
       const PlayerWindow *window = c.window();
       QQuickWindow *quick = window != nullptr ? window->window() : nullptr;
       const auto *item = quick != nullptr ? window->qmlRoot()->findChild<QQuickItem *>(c.fields.value(2)) : nullptr;
       if (item == nullptr) return;
       const QPointF at = item->mapToScene(item->boundingRect().center());
       using Synchronous = QWindowSystemInterface::SynchronousDelivery;
       QWindowSystemInterface::handleEnterEvent<Synchronous>(quick, at, quick->mapToGlobal(at));
       QWindowSystemInterface::handleMouseEvent<Synchronous>(quick, at, quick->mapToGlobal(at), Qt::LeftButton,
                                                             Qt::LeftButton, QEvent::MouseButtonPress);
       QWindowSystemInterface::handleMouseEvent<Synchronous>(quick, at, quick->mapToGlobal(at), Qt::NoButton,
                                                             Qt::LeftButton, QEvent::MouseButtonRelease);
       QWindowSystemInterface::handleLeaveEvent<Synchronous>(quick);
     }},
    // drag:<i>:<objectName>:<from>:<to>:<ms>: press a named item at the fraction
    // <from> of its width, move to <to> in <ms>, release: a pointer's own events.
    {QLatin1StringView("drag"), [](const VerbContext &c) {
       const PlayerWindow *window = c.window();
       QQuickWindow *quick = window != nullptr ? window->window() : nullptr;
       const auto *item = quick != nullptr ? window->qmlRoot()->findChild<QQuickItem *>(c.fields.value(2)) : nullptr;
       if (item == nullptr) return;
       const QRectF box = item->mapRectToScene(item->boundingRect());
       const auto at = [box](double fraction) { return QPointF(box.x() + box.width() * fraction, box.center().y()); };
       const auto send = [quick](QPointF point, Qt::MouseButtons buttons, QEvent::Type type) {
         QWindowSystemInterface::handleMouseEvent<QWindowSystemInterface::SynchronousDelivery>(
             quick, point, quick->mapToGlobal(point), buttons,
             type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton, type);
       };
       QWindowSystemInterface::handleEnterEvent<QWindowSystemInterface::SynchronousDelivery>(quick, at(c.number(3)), quick->mapToGlobal(at(c.number(3))));
       send(at(c.number(3)), Qt::LeftButton, QEvent::MouseButtonPress);
       animate(quick, c.fields.value(5).toInt(), [=, from = c.number(3), to = c.number(4)](double done) {
         const QPointF point = at(from + (to - from) * done);
         send(point, Qt::LeftButton, QEvent::MouseMove);
         if (done >= 1) send(point, Qt::NoButton, QEvent::MouseButtonRelease);
       });
     }},
    // resize:<i>:<width>:<height>:<ms>: resize the window step by step, the top
    // left corner staying put.
    {QLatin1StringView("resize"), [](const VerbContext &c) {
       const PlayerWindow *window = c.window();
       QQuickWindow *quick = window != nullptr ? window->window() : nullptr;
       if (quick == nullptr) return;
       animate(quick, c.fields.value(4).toInt(), [quick, from = quick->size(), to = QSize(c.fields.value(2).toInt(), c.fields.value(3).toInt())](double done) {
         quick->resize(from + (to - from) * done);
       });
     }},
    // frames:<i>: start timing the window's redraws; the next frames:<i> reports
    // test_frames, each one's cost on this thread and the gap before it, in
    // microseconds, and starts over.
    {QLatin1StringView("frames"), [](const VerbContext &c) {
       struct Timing : QObject {
         using QObject::QObject;
         qint64 begin = 0, last = 0;
         QJsonArray cost, gap;
       };
       const PlayerWindow *window = c.window();
       QQuickWindow *quick = window != nullptr ? window->window() : nullptr;
       if (quick == nullptr) return;
       const auto now = [] {
         return std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
       };
       if (auto *timing = static_cast<Timing *>(quick->findChild<QObject *>(QStringLiteral("testFrameTiming")))) {
         Report(QLatin1StringView("FRAMES")).add("idx", c.index()).add("count", int(timing->cost.size()))
             .add("cost", QStringLiteral("-"), timing->cost).add("gap", QStringLiteral("-"), timing->gap);
         timing->cost = timing->gap = {};
         return;
       }
       auto *timing = new Timing(quick);
       timing->setObjectName(QStringLiteral("testFrameTiming"));
       QObject::connect(quick, &QQuickWindow::beforeFrameBegin, timing, [timing, now] {
         timing->begin = now();
         timing->gap.append(timing->last == 0 ? 0 : timing->begin - timing->last);
         timing->last = timing->begin;
       }, Qt::DirectConnection);
       QObject::connect(quick, &QQuickWindow::afterFrameEnd, timing,
                        [timing, now] { timing->cost.append(now() - timing->begin); }, Qt::DirectConnection);
     }},
    // ledger: test_ledger, what the kernel has charged this process so far: its
    // footprint now and at its highest in MB, and its wake-ups.
    {QLatin1StringView("ledger"), [](const VerbContext &) {
       rusage_info_v4 usage{};
       if (proc_pid_rusage(getpid(), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t *>(&usage)) != 0) return;
       Report(QLatin1StringView("LEDGER"))
           .add("footprint", double(usage.ri_phys_footprint) / 0x100000, 1)
           .add("peak", double(usage.ri_lifetime_max_phys_footprint) / 0x100000, 1)
           .add("wakeups", qint64(usage.ri_pkg_idle_wkups + usage.ri_interrupt_wkups))
           .add("ms", monotonicMilliseconds());
     }},
    // focusreport:<i>: test_focus, the active focus item and its accessible
    // name, plus whether the transport is on screen.
    {QLatin1StringView("focusreport"), [](const VerbContext &c) {
       QQuickWindow *quick = targetWindow(c);
       if (quick == nullptr) return;
       PlayerWindow *window = c.window();
       QObject *qmlRoot = window != nullptr && window->window() == quick ? window->qmlRoot() : nullptr;
       QQuickItem *item = quick->activeFocusItem();
       QAccessibleInterface *iface = item != nullptr ? QAccessible::queryAccessibleInterface(item) : nullptr;
       const auto *bar = qmlRoot != nullptr ? qmlRoot->findChild<QQuickItem *>(QStringLiteral("transport")) : nullptr;
       Report(QLatin1StringView("FOCUS"))
           .add("type", item != nullptr ? QString::fromLatin1(item->metaObject()->className()) : QString())
           .add("objectName", item != nullptr ? item->objectName() : QString())
           .add("name", iface != nullptr ? iface->text(QAccessible::Name) : QString())
           .add("role", iface != nullptr ? roleName(iface->role()) : QString())
           .add("transportOpacity", bar != nullptr ? bar->opacity() : -1.0)
           .add("chrome", qmlRoot != nullptr ? qmlRoot->property("chromeState").toString() : QString());
     }},
    // commands:<i>: test_commands, the window's command registry
    // (qml/PlayerActions.qml) as label/enabled/checkable rows.
    {QLatin1StringView("commands"), [](const VerbContext &c) {
       PlayerWindow *window = c.window();
       if (window == nullptr) return;
       const auto *actions = window->qmlRoot()->property("actions").value<QObject *>();
       QJsonArray rows;
       for (const QVariant &entry : actions != nullptr ? actions->property("all").toList() : QVariantList()) {
         const QObject *command = entry.value<QObject *>();
         if (command == nullptr) continue;
         rows.append(QJsonObject{{QStringLiteral("text"), command->property("text").toString()},
                                 {QStringLiteral("enabled"), command->property("enabled").toBool()},
                                 {QStringLiteral("checkable"), command->property("checkable").toBool()},
                                 {QStringLiteral("key"), command->property("key").toString()}});
       }
       qInfo().noquote() << QJsonDocument(QJsonObject{{QStringLiteral("record"), QStringLiteral("test_commands")},
                                                      {QStringLiteral("idx"), c.index()},
                                                      {QStringLiteral("commands"), rows}})
                                .toJson(QJsonDocument::Compact);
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
           .add("idx", -1).add("x", quick->x()).add("y", quick->y()).add("active", quick->isActive())
           .add("size", QStringLiteral("%1x%2").arg(image.width()).arg(image.height()))
           .add("saved", !image.isNull() && image.save(path)).add("path", path);
     }},
    // fonts: test_fonts, every text of every window and its popups, open or not:
    // how many, and those that ask for the system font without a weight of their
    // own (qml/AppText.qml). An AppText sees to itself once it shows, and HTML
    // names its weights.
    {QLatin1StringView("fonts"), [](const VerbContext &) {
       QStringList plain;
       int texts = 0;
       for (QWindow *window : QGuiApplication::topLevelWindows())
         for (const QQuickItem *item : window->findChildren<QQuickItem *>()) {
           const QString text = item->property("text").toString();
           // Without a parent it is a part of Qt's style that WAM replaced.
           if (text.isEmpty() || item->parentItem() == nullptr ||
               !(item->inherits("QQuickText") || item->inherits("QQuickTextInput") || item->inherits("QQuickTextEdit")))
             continue;
           ++texts;
           const QFont font = item->property("font").value<QFont>();
           if (!item->property("thickening").isValid() && !text.contains(QLatin1StringView("font-weight:")) &&
               font.family().startsWith(QLatin1StringView(".AppleSystemUIFont")) &&
               (!font.isVariableAxisSet(QFont::Tag("wght")) ||
                (font.bold() && font.variableAxisValue(QFont::Tag("wght")) < QFont::Bold)))
             plain.append(window->title() + QLatin1StringView(": ") + text.left(60));
         }
       Report(QLatin1StringView("FONTS")).add("texts", texts)
           .add("plain", plain.join(QLatin1Char('|')), QJsonArray::fromStringList(plain));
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
       AudioOutputModel *model = c.windows.audioOutput();
       model->startMonitoring();
       QStringList names;
       for (const QVariant &device : model->devices())
         names.append(device.toMap().value(QStringLiteral("uid")).toString());
       QJsonArray mpv;
       qint64 bound = 0; // by the first window that has a native session on a device
       for (const PlayerWindow *window : c.windows.windows()) {
         mpv.append(PlayerControllerTestAccess::mpvString(*window->controller(), "audio-device"));
         const NativeEngine::OutputDevice output = PlayerControllerTestAccess::sessionOutput(*window->controller());
         if (bound == 0 && output.pinned) bound = output.device;
       }
       Report(QLatin1StringView("AUDIO_OUTPUT"))
           .add("selected", model->selectedUid())
           .add("missing", model->selectedMissing())
           .add("mpvdevice", model->mpvDevice())
           .add("native", bound)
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
    // rememberqueue:<0|1>: the "Remember the queue between launches" preference.
    {QLatin1StringView("rememberqueue"), [](const VerbContext &c) {
       c.windows.settings().setRememberQueue(c.fields.value(1).toInt() != 0);
     }},
    // atend:<0|1|2>: the "When a video ends" preference (stop, next, loop).
    {QLatin1StringView("atend"), [](const VerbContext &c) {
       c.windows.settings().setAtEnd(c.fields.value(1).toInt());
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
    // crop:<i>:<x>:<y>:<width>:<height>: what dragging the rectangle stores.
    {QLatin1StringView("crop"), [](const VerbContext &c) {
       if (PlayerWindow *window = c.window())
         window->controller()->setCrop(c.number(2), c.number(3), c.number(4), c.number(5));
     }},
    // quickedit:<i>[:<function>[:<0|1>]]: call one of Main.qml's Quick Edit
    // functions, then report what the sheet and an export would work from.
    {QLatin1StringView("quickedit"), [](const VerbContext &c) {
       PlayerWindow *window = c.window();
       if (window == nullptr) return;
       const QByteArray function = c.fields.value(2).toLatin1();
       if (!function.isEmpty() && c.fields.size() > 3)
         QMetaObject::invokeMethod(window->qmlRoot(), function.constData(),
                                   Q_ARG(QVariant, QVariant(c.fields.value(3) == QLatin1String("1"))));
       else if (!function.isEmpty())
         QMetaObject::invokeMethod(window->qmlRoot(), function.constData());
       const PlayerController *player = window->controller();
       Report(QLatin1StringView("QUICKEDIT"))
           .add("open", window->qmlRoot()->property("quickEditOpen").toBool())
           .add("cropping", window->qmlRoot()->property("cropMode").toBool())
           .add("crop", player->cropActive())
           .add("cropx", player->property("cropX").toDouble())
           .add("copies", player->exportStreamCopies());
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
    // quit: end a script whose waits make its length unknown.
    {QLatin1StringView("quit"), [](const VerbContext &) { QCoreApplication::quit(); }},
    // await:<i>:<condition>: hold back the rest of the script until the window
    // is in that state (see reached), so a step never runs before the app is
    // ready for it, however slow the machine. runWindowScript implements it.
    {QLatin1StringView("await"), nullptr},
};

// settled: see PlayerControllerTestAccess. playing: settled, and playback has
// moved on since `from`. synced: playing, with the sound within two 30 fps
// frames of the picture (a starved engine falls behind and catches up).
// Otherwise <controller property>=<value>, where a list's value is its length.
bool reached(const PlayerController &player, const QString &condition, double from) {
  using Access = PlayerControllerTestAccess;
  if (condition == QLatin1StringView("settled")) return Access::settled(player);
  const bool synced = condition == QLatin1StringView("synced");
  if (synced || condition == QLatin1StringView("playing"))
    return Access::settled(player) && player.playing() && player.position() >= from + 0.3 &&
           (!synced || std::abs(Access::avSync(player)) <= 2.1 / 30);
  const qsizetype equals = condition.indexOf(QLatin1Char('='));
  const QVariant value = player.property(condition.left(equals).toUtf8().constData());
  const QString text = value.typeId() == QMetaType::QVariantList ? QString::number(value.toList().size())
                                                                 : value.toString();
  return equals > 0 && value.isValid() && text == condition.sliced(equals + 1);
}

// The ax/press/focusreport verbs' target: `<i>` is a player window by
// creation order, as everywhere else; anything else is the first visible
// top-level window whose title contains it ("Preferences", or a window
// another branch adds), so the same verbs walk every window the app shows.
QQuickWindow *targetWindow(const VerbContext &c) {
  bool numeric = false;
  c.fields.value(1).toInt(&numeric);
  if (numeric || c.fields.size() < 2) {
    PlayerWindow *window = c.window();
    return window != nullptr ? window->window() : nullptr;
  }
  for (QWindow *window : QGuiApplication::topLevelWindows())
    if (auto *quick = qobject_cast<QQuickWindow *>(window); quick != nullptr && quick->isVisible() &&
        quick->title().contains(c.fields.value(1)))
      return quick;
  return nullptr;
}

QAccessibleInterface *windowAccessible(const VerbContext &c) {
  QQuickWindow *window = targetWindow(c);
  return window != nullptr ? QAccessible::queryAccessibleInterface(window) : nullptr;
}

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

// The window script: cumulative delays as above, except that an `await` step
// restarts them once its state is reached. One that is not reached within a
// minute reports what the app looked like instead, and quits.
void runWindowScript(WindowManager &windows, UrlResolver resolve,
                     const std::vector<TestSeams::TimedStep> &steps) {
  int cumulative = 0;
  for (auto step = steps.begin(); step != steps.end(); ++step) {
    cumulative += step->delayMilliseconds;
    const QStringList fields = step->text.split(QLatin1Char(':'));
    const Verb *verb = findVerb(step->text);
    if (verb->run != nullptr) {
      QTimer::singleShot(cumulative, Qt::PreciseTimer, &windows,
                         [&windows, resolve, fields, verb] {
        Report(QLatin1StringView("STEP")).add("step", fields.join(QLatin1Char(':'))).add("at", monotonicMilliseconds());
        verb->run(VerbContext{windows, resolve, fields});
      });
      continue;
    }
    const std::vector<TestSeams::TimedStep> rest(step + 1, steps.end());
    QTimer::singleShot(cumulative, Qt::PreciseTimer, &windows, [&windows, resolve, fields, rest] {
      const auto player = [&windows, resolve, fields] {
        const PlayerWindow *window = VerbContext{windows, resolve, fields}.window();
        return window != nullptr ? window->controller() : nullptr;
      };
      auto *poll = new QTimer(&windows);
      QElapsedTimer clock;
      clock.start();
      const double from = player() != nullptr ? player()->position() : 0.0;
      QObject::connect(poll, &QTimer::timeout, &windows,
                       [&windows, resolve, fields, rest, player, poll, clock, from, held = 0]() mutable {
        const QString condition = fields.mid(2).join(QLatin1Char(':'));
        // Three polls in a row: mpv takes a command before it says it is busy.
        held = player() != nullptr && reached(*player(), condition, from) ? held + 1 : 0;
        if (held < 3 && clock.elapsed() < 60'000) return;
        poll->stop();
        poll->deleteLater();
        Report(QLatin1StringView("AWAIT"))
            .add("condition", condition).add("reached", held >= 3).add("ms", clock.elapsed())
            .add("at", monotonicMilliseconds());
        if (held >= 3) return runWindowScript(windows, resolve, rest);
        reportWindows(windows);
        QCoreApplication::quit();
      });
      poll->start(10);
    });
    return;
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
    QTimer::singleShot(360, player, [player, state, target] {
      player->endScrub(target);
      state->target = target;
      state->issuedMs = state->clock.elapsed();
      state->awaiting = true;
      state->busy = false;
    });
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

// WAM_TEST_TRANSLATOR=fake.
struct FakeTranslator final : ::wam::Translator {
  Readiness readiness(const std::string &, const std::string &,
                      const ::wam::detail::CancellationFlag &) override { return Readiness::Ready; }
  std::string identify(const std::string &) override { return "es"; }
  Result translate(const std::vector<std::string> &texts, const std::string &, const std::string &to,
                   const ::wam::detail::CancellationFlag &) override {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    Result result;
    for (const auto &text : texts)
      result.texts.push_back("(" + to + ") " + text);
    return result;
  }
};

} // namespace

bool loadTestSeams() {
  if (!NativeBenchmarkTelemetry::instance().enabled())
    return true;
  TestSeams seams;
  seams.background = wamEnvironmentTruth("WAM_TEST_BACKGROUND");
  seams.muted = wamEnvironmentTruth("WAM_TEST_MUTED");
  seams.noVideoHardware = wamEnvironmentTruth("WAM_TEST_NO_VIDEO_HARDWARE");
  seams.macos13 = wamEnvironmentTruth("WAM_TEST_MACOS13");
  seams.geometry = parseGeometry(qgetenv("WAM_TEST_GEOMETRY"));
  seams.allWindowGeometry = wamEnvironmentTruth("WAM_TEST_ALL_WINDOW_GEOMETRY");
  seams.noticeTrace = qEnvironmentVariableIsSet("WAM_TEST_NOTICE_TRACE");
  seams.captionMetrics = qEnvironmentVariableIsSet("WAM_TEST_CAPTION_METRICS");
  seams.captionEngineWhisper = qgetenv("WAM_TEST_CAPTION_ENGINE") == "whisper";
  seams.captionOutput = qEnvironmentVariable("WAM_TEST_CAPTION_OUTPUT");
  if (qgetenv("WAM_TEST_TRANSLATOR") == "fake")
    seams.translator = std::make_shared<FakeTranslator>();
  seams.screenshotDirectory = qEnvironmentVariable("WAM_TEST_SCREENSHOT_DIR");
  seams.capturePhysical = qEnvironmentVariableIntValue("WAM_TEST_CAPTURE_PHYSICAL") == 1;
  seams.openDelayMilliseconds = std::min(qEnvironmentVariableIntValue("WAM_TEST_OPEN_DELAY_MS"), 15000);
  seams.quitAfterMilliseconds = std::max(qEnvironmentVariableIntValue("WAM_TEST_QUIT_AFTER_MS"), 0);
  seams.fullKeyboardAccess = wamEnvironmentTruth("WAM_TEST_FULL_KEYBOARD_ACCESS");
  for (const QString &pair : qEnvironmentVariable("WAM_TEST_CAPTION_APPEARANCE").split(QLatin1Char(','), Qt::SkipEmptyParts)) {
    const QString key = pair.section(QLatin1Char('='), 0, 0).trimmed();
    const QString value = pair.section(QLatin1Char('='), 1).trimmed();
    if (key == QLatin1String("scale"))
      seams.captionAppearance.insert(key, value.toDouble());
    else if (key == QLatin1String("alwaysOn"))
      seams.captionAppearance.insert(key, value == QLatin1String("1"));
    else if (key == QLatin1String("color") || key == QLatin1String("background") || key == QLatin1String("window"))
      seams.captionAppearance.insert(key, QColor::fromString(value));
    else
      seams.captionAppearance.insert(key, value);
  }
  seams.quitThroughMenu = qEnvironmentVariable("WAM_TEST_QUIT_MODE") == QStringLiteral("menu");
  seams.jobPrompt = wamEnvironmentTruth("WAM_TEST_JOB_PROMPT");
  ScriptParser parser;
  for (const QString &option : qEnvironmentVariable("WAM_TEST_ACCESSIBILITY_DISPLAY").split(QLatin1Char(','), Qt::SkipEmptyParts)) {
    static const QStringList known{QStringLiteral("reduceMotion"), QStringLiteral("reduceTransparency"),
                                   QStringLiteral("increaseContrast"), QStringLiteral("differentiateWithoutColor")};
    if (known.contains(option.trimmed()))
      seams.accessibilityDisplay.append(option.trimmed());
    else
      parser.reject("WAM_TEST_ACCESSIBILITY_DISPLAY", option.toUtf8(), "unknown option");
  }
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
  if (seams->muted)
    macos::NativeEmbeddingSupport::setTestMuted(true);
  if (seams->macos13)
    macos::NativeEmbeddingSupport::setTestPredatesMacOS14(true);
}

void armTestSeamsAfterApplication() {
  // NSApp exists and no window is shown: the accessory policy costs no
  // visible activation flicker here.
  if (const TestSeams *seams = testSeams(); seams != nullptr && seams->background)
    macos_window_chrome::adoptBackgroundLaunchPolicy();
  // System Settings > Keyboard > Keyboard navigation, for this process only:
  // AppKit reads it from the global domain, which a test must not write.
  if (const TestSeams *seams = testSeams(); seams != nullptr && seams->fullKeyboardAccess)
    QGuiApplication::styleHints()->setTabFocusBehavior(Qt::TabFocusAllControls);
}

void startTestSeams(QGuiApplication &app, WindowManager &windows, PlayerWindow &first, UrlResolver resolve) {
  const TestSeams *seams = testSeams();
  if (seams == nullptr)
    return;
  PlayerController *player = first.controller();
  if (seams->noticeTrace) {
    const auto reportNotice = [player] {
      const QJsonObject record{{"record", "notice_state"}, {"notice", player->lastNotice()},
                               {"action", player->lastNoticeAction()}, {"error", player->lastError()},
                               {"file", player->lastErrorFile()}};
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
  runWindowScript(windows, resolve, seams->windowScript);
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
