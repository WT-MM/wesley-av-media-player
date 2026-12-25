#include "editor_controller.hpp"
#ifdef Q_OS_UNIX
#include "editor_agent.hpp"
#endif
#include "editor/interchange.hpp"

#include "wam_editor_core.h"

#include <QColor>
#include <QCryptographicHash>
#include <QFontDatabase>
#include <QImage>
#include <QPainter>
#include <QStandardPaths>
#include <cmath>

#include "player_controller.hpp"
#include "test_seams.hpp"
#include "window_manager.hpp"

#if defined(Q_OS_MACOS)
#include "macos_window_chrome.hpp"
#endif

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickWindow>
#include <QSaveFile>
#include <QSurfaceFormat>
#include <QTimer>
#include <QVariantMap>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>

namespace wam::qt {
namespace {

namespace ed = ::wam::editor;

// A probe that has not answered in this long is killed; a keyframe list is
// dropped (copy export then re-encodes) past this many bytes.
constexpr int kProbeTimeoutMs = 60'000;
constexpr qint64 kKeyframeProbeLimitBytes = 64 << 20;
constexpr ::wam::editor::Ticks kMaximumSlack = std::numeric_limits<::wam::editor::Ticks>::max();

std::filesystem::path filesystemPath(const QString &path) {
  return std::filesystem::path(path.toUtf8().toStdString());
}

QString fromUtf8(const std::string &text) { return QString::fromUtf8(text.data(), qsizetype(text.size())); }

QString displayName(const ed::Media &media) {
  if (media.title) {
    const QString text = fromUtf8(media.title->text).simplified();
    return text.isEmpty() ? QStringLiteral("Title") : QStringLiteral("Title: %1").arg(text.left(40));
  }
  return QFileInfo(fromUtf8(media.path)).fileName();
}

// A preview rate on the engine's range: the clip's speed times the shuttle.
double previewRate(const ed::Clip &clip, double shuttle) {
  return std::clamp(shuttle * clip.speed / ed::kSpeedUnity, 0.25, 4.0);
}

// Keyframe parameters by name, with the factor from the model's units to
// the UI's (fractions for picture properties, dB for gain).
struct KeyName {
  const char *name;
  ed::KeyParam param;
  double factor;
};
constexpr KeyName kKeyNames[] = {{"opacity", ed::KeyParam::Opacity, 1.0 / ed::kPlacementUnity},
                                 {"x", ed::KeyParam::PosX, 1.0 / ed::kPlacementUnity},
                                 {"y", ed::KeyParam::PosY, 1.0 / ed::kPlacementUnity},
                                 {"scale", ed::KeyParam::Scale, 1.0 / ed::kPlacementUnity},
                                 {"gain", ed::KeyParam::Gain, 0.01}};
const KeyName *keyName(const QString &name) {
  for (const KeyName &k : kKeyNames)
    if (name == QLatin1String(k.name))
      return &k;
  return nullptr;
}

QVariantMap keyMaps(const ed::Clip &clip) {
  QVariantMap out;
  for (const KeyName &k : kKeyNames) {
    QVariantList list;
    for (const ed::Keyframe &key : clip.keys[std::size_t(k.param)])
      list.append(QVariantMap{{QStringLiteral("at"), ed::toSeconds(key.at)},
                              {QStringLiteral("value"), key.value * k.factor},
                              {QStringLiteral("ease"), key.ease}});
    if (!list.isEmpty())
      out.insert(QLatin1String(k.name), list);
  }
  return out;
}

QString rgbaName(std::uint32_t rgba) { return QStringLiteral("#%1").arg(rgba, 8, 16, QLatin1Char('0')); }

std::filesystem::path resolveTool(const char *name, const char *file, QString *error) {
  const auto search = ::wam::executableSearch(name, file, nullptr);
  const auto found = ::wam::resolveTool(search, ::wam::toolIsExecutable);
  if (found.empty() && error != nullptr)
    *error = fromUtf8(::wam::toolSearchFailure(search));
  return found;
}

// Runs a ProcessCommand through QProcess (argument list, never a shell) and
// hands its stdout to `done`, or an empty optional on failure.
void runProbe(QObject *owner, const ::wam::ProcessCommand &command, qint64 limit,
              std::function<void(std::optional<QByteArray>)> done) {
  auto *process = new QProcess(owner);
  QStringList arguments;
  for (const std::string &argument : command.arguments)
    arguments << fromUtf8(argument);
  process->setProgram(fromUtf8(command.executable.string()));
  process->setArguments(arguments);
  process->setStandardInputFile(QProcess::nullDevice());
  process->setProcessChannelMode(QProcess::SeparateChannels);
  auto buffer = std::make_shared<QByteArray>();
  auto finished = std::make_shared<bool>(false);
  auto finish = [process, done, finished](std::optional<QByteArray> result) {
    if (std::exchange(*finished, true))
      return;
    done(std::move(result));
    process->deleteLater();
  };
  QObject::connect(process, &QProcess::readyReadStandardOutput, process, [process, buffer, limit, finish] {
    buffer->append(process->readAllStandardOutput());
    if (buffer->size() > limit) {
      process->kill();
      finish(std::nullopt);
    }
  });
  QObject::connect(process, &QProcess::finished, process, [process, buffer, finish](int code, QProcess::ExitStatus status) {
    buffer->append(process->readAllStandardOutput());
    finish(status == QProcess::NormalExit && code == 0 ? std::optional(*buffer) : std::nullopt);
  });
  QObject::connect(process, &QProcess::errorOccurred, process, [finish](QProcess::ProcessError error) {
    if (error == QProcess::FailedToStart)
      finish(std::nullopt);
  });
  QTimer::singleShot(kProbeTimeoutMs, process, [process, finish] {
    process->kill();
    finish(std::nullopt);
  });
  process->start();
}

} // namespace

EditorController::EditorController(WindowManager &windows, QObject *parent)
    : QObject(parent), windows_(windows), saved_(project_.timeline()) {
  gap_timer_ = new QTimer(this);
  gap_timer_->setInterval(33);
  gap_timer_->setTimerType(Qt::PreciseTimer);
  connect(gap_timer_, &QTimer::timeout, this, &EditorController::tickGap);
  export_timer_ = new QTimer(this);
  export_timer_->setInterval(200);
  connect(export_timer_, &QTimer::timeout, this, &EditorController::pollExport);
  art_ = new EditorMediaArt(this);
  connect(art_, &EditorMediaArt::artChanged, this, &EditorController::artChanged);
  // Autosave: every 20 s while the project has unsaved edits. A file left
  // behind by a session that did not end cleanly is offered back.
  autosave_timer_ = new QTimer(this);
  autosave_timer_->setInterval(qEnvironmentVariableIntValue("WAM_TEST_EDITOR_AUTOSAVE_MS") > 0 && testSeams() != nullptr
                                   ? qEnvironmentVariableIntValue("WAM_TEST_EDITOR_AUTOSAVE_MS")
                                   : 20000);
  connect(autosave_timer_, &QTimer::timeout, this, &EditorController::autosave);
  autosave_timer_->setSingleShot(true);
  connect(this, &EditorController::projectChanged, this, [this] {
    if (!dirty() || recovery_available_) autosave_timer_->stop();
    else if (!autosave_timer_->isActive()) autosave_timer_->start();
  });
  recovery_available_ = QFileInfo::exists(autosaveDirectory() + QStringLiteral("/autosave.wamedit"));
  autosaved_revision_ = project_.revision();
}

EditorController::~EditorController() {
  if (export_) {
    export_job_.cancel();
    export_job_.wait();
    endExport();
  }
  // The ordinary stop path first, while the scene still stands, then the
  // scene (whose video item detaches from a live controller), then the
  // controller -- PlayerWindow's teardown order.
  // A clean exit keeps an autosave only of unsaved work.
  if (dirty())
    autosave();
  else if (!recovery_available_)
    clearAutosave();
  std::vector<PlayerController *> players{sessions_[0], sessions_[1], source_};
  for (const AudioLane &lane : lanes_)
    players.push_back(lane.player);
  for (PlayerController *player : players)
    if (player != nullptr) {
      player->beginTeardown();
      player->stop();
    }
  delete window_;
  window_ = nullptr;
  preview_ = spare_ = nullptr;
  for (PlayerController *&player : sessions_) {
    delete player;
    player = nullptr;
  }
  for (AudioLane &lane : lanes_) {
    delete lane.player;
    lane.player = nullptr;
  }
  delete source_;
  source_ = nullptr;
}

QVariantMap EditorController::terminalEnvironment() {
#ifdef Q_OS_UNIX
  if (agent_ && agent_->path().isEmpty()) { delete agent_; agent_ = nullptr; }
  if (!agent_) agent_ = new EditorAgent(*this);
  return {{"cwd", project_path_.isEmpty() ? QDir::homePath() : QFileInfo(project_path_).absolutePath()},
          {"socket", agent_->path()}};
#else
  return {};
#endif
}

void EditorController::show() {
  if (window_ == nullptr) {
    // Before the scene, so the viewer's MpvVideo binds a controller at once.
    static_cast<void>(ensureViewer());
    auto *context = new QQmlContext(windows_.engine().rootContext(), this);
    context->setContextProperty(QStringLiteral("editor"), this);
    QQmlComponent component(&windows_.engine(), QStringLiteral("Wam"), QStringLiteral("EditorWindow"));
    QObject *root = component.create(context);
    window_ = qobject_cast<QQuickWindow *>(root);
    if (window_ == nullptr) {
      qWarning() << "WAM could not create the editor window:" << component.errorString();
      delete root;
      return;
    }
    // WAM's default surface has no depth buffer (main.cpp: the player window
    // draws almost nothing). The editor is a dense scene: without one, Qt's
    // renderer draws opaque items first and the blended items behind them
    // (any rounded or translucent panel) over them, so opaque rectangles
    // vanish. Before the window is first shown, so its surface is made so.
    QSurfaceFormat format = window_->requestedFormat();
    format.setDepthBufferSize(24);
    format.setStencilBufferSize(8);
    window_->setFormat(format);
    connect(window_, &QWindow::activeChanged, this, [this] { windows_.noteEditorActive(window_->isActive()); });
    connect(window_, &QWindow::visibleChanged, this, [this] {
      if (window_->isVisible())
        return;
      // Closing the editor stops its preview; the project stays.
      pause();
      windows_.noteEditorActive(false);
    });
    if (testSeams() != nullptr)
      watchEditorForTests(*this);
  }
  window_->show();
#if defined(Q_OS_MACOS)
  // A transparent window (for the program viewer) needs the player's chrome:
  // AppKit's own title would lose its material and overlap the traffic
  // lights, so the titlebar goes transparent and EditorWindow.qml draws the
  // title in its band.
  ::wam::macos_window_chrome::installFullSizeContentView(window_);
  // Keep background launches behind the user’s windows.
  if (const TestSeams *seams = testSeams(); seams != nullptr && seams->background) {
    if (seams->allWindowGeometry && seams->geometry)
      window_->resize(seams->geometry->size().expandedTo(window_->minimumSize()));
    ::wam::macos_window_chrome::orderBehindDesktopWindows(window_);
    return;
  }
#endif
  window_->raise();
  window_->requestActivate();
}

// ---------------------------------------------------------------------------
// Model -> QML
// ---------------------------------------------------------------------------

QVariantMap EditorController::selectedClipInfo() const {
  const ed::Timeline &t = project_.timeline();
  const auto ref = project_.findClip(selected_);
  if (!ref) return {};
  QVariantMap clip = editorClipMap(t, t.tracks[ref->track].clips[ref->index]);
  const QVariantMap track = trackSummary(ref->track);
  clip.insert(QStringLiteral("track"), track.value(QStringLiteral("name")));
  clip.insert(QStringLiteral("trackKind"), track.value(QStringLiteral("kind")));
  clip.insert(QStringLiteral("upper"), track.value(QStringLiteral("upper")));
  return clip;
}

double EditorController::selectionSeconds() const {
  Ticks total = 0;
  for (const std::uint32_t id : selection_)
    if (const auto ref = project_.findClip(id))
      total += project_.timeline().tracks[ref->track].clips[ref->index].duration();
  return ed::toSeconds(total);
}

bool EditorController::selectionLinked() const {
  for (const std::uint32_t id : selection_)
    if (const auto ref = project_.findClip(id))
      if (project_.timeline().tracks[ref->track].clips[ref->index].link != 0)
        return true;
  return false;
}

bool EditorController::selectedHasDissolve() const {
  const auto ref = project_.findClip(selected_);
  return ref && project_.timeline().tracks[ref->track].transitionAfter(selected_) != nullptr;
}

int EditorController::clipCount() const {
  int n = 0;
  for (const ed::Track &track : project_.timeline().tracks)
    n += int(track.clips.size());
  return n;
}

// After any change: the lanes' summaries (re-announced only when they
// differ) and each lane model's clips (diffed by the model itself).
void EditorController::refreshLanes() {
  const ed::Timeline &t = project_.timeline();
  const auto previous = std::exchange(lane_revision_, project_.revision());
  const auto changed = project_.editedTrack();
  if (changed && previous + 1 == lane_revision_ && summaries_.size() == qsizetype(t.tracks.size())) {
    auto it = lane_models_.find(t.tracks[*changed].id);
    if (it != lane_models_.end()) {
      it->second->update(*changed);
      auto summary = trackSummary(*changed);
      if (summaries_[*changed] != summary) {
        summaries_[*changed] = std::move(summary);
        emit trackStructureChanged();
      }
      return;
    }
  }
  QVariantList summaries;
  for (std::size_t i = 0; i < t.tracks.size(); ++i) {
    const ed::Track &model = t.tracks[i];
    summaries.append(trackSummary(i));
    auto &lane = lane_models_[model.id];
    if (lane == nullptr) lane = new ClipLaneModel(t, model.id, this);
    lane->update(i);
  }
  // Lanes of tracks that are gone.
  for (auto it = lane_models_.begin(); it != lane_models_.end();) {
    const bool live = std::any_of(t.tracks.begin(), t.tracks.end(), [&](const ed::Track &tr) { return tr.id == it->first; });
    if (live) {
      ++it;
    } else {
      it->second->deleteLater();
      it = lane_models_.erase(it);
    }
  }
  if (summaries != summaries_) {
    summaries_ = summaries;
    emit trackStructureChanged();
  }
}

QObject *EditorController::clipModel(int index) {
  const auto &model = project_.timeline().tracks;
  if (index < 0 || std::size_t(index) >= model.size())
    return nullptr;
  auto &lane = lane_models_[model[std::size_t(index)].id];
  if (lane == nullptr) {
    lane = new ClipLaneModel(project_.timeline(), model[std::size_t(index)].id, this);
    lane->update(std::size_t(index));
  }
  return lane;
}

bool EditorController::isEdge(double seconds, int excludeClip) const {
  const Ticks at = Ticks(std::llround(seconds * double(ed::kTicksPerSecond)));
  const Ticks slack = ed::kTicksPerSecond / 1000000;
  if (std::abs(at - playhead_) <= slack)
    return true;
  for (const ed::Track &track : project_.timeline().tracks)
    for (const ed::Clip &clip : track.clips)
      if (int(clip.id) != excludeClip && (std::abs(clip.start - at) <= slack ||
                                          std::abs(clip.end() - at) <= slack))
        return true;
  return false;
}

QVariantMap editorClipMap(const ed::Timeline &t, const ed::Clip &clip) {
  const ed::Media *media = t.findMedia(clip.media);
  return QVariantMap{
      {QStringLiteral("id"), int(clip.id)},
      {QStringLiteral("mediaId"), int(clip.media)},
      {QStringLiteral("name"), media ? displayName(*media) : QString()},
      {QStringLiteral("start"), ed::toSeconds(clip.start)},
      {QStringLiteral("duration"), ed::toSeconds(clip.duration())},
      {QStringLiteral("inPoint"), ed::toSeconds(clip.in)},
      {QStringLiteral("outPoint"), ed::toSeconds(clip.out)},
      {QStringLiteral("sourceDuration"),
       media ? ed::toSeconds(media->duration) : 0.0},
      {QStringLiteral("speed"), clip.speed * 100.0 / ed::kSpeedUnity},
      {QStringLiteral("gainDb"), clip.gain_cdb / 100.0},
      {QStringLiteral("fadeIn"), ed::toSeconds(clip.fade_in)},
      {QStringLiteral("fadeOut"), ed::toSeconds(clip.fade_out)},
      {QStringLiteral("link"), int(clip.link)},
      {QStringLiteral("x"), double(clip.pos_x) / ed::kPlacementUnity},
      {QStringLiteral("y"), double(clip.pos_y) / ed::kPlacementUnity},
      {QStringLiteral("scale"), double(clip.scale) / ed::kPlacementUnity},
      {QStringLiteral("opacity"), double(clip.opacity) / ed::kPlacementUnity},
      {QStringLiteral("title"), media != nullptr && media->isTitle()},
      {QStringLiteral("sourceHasAudio"), media != nullptr && media->has_audio},
      {QStringLiteral("exposure"), clip.effects.exposure_cev / 100.0},
      {QStringLiteral("contrast"), double(clip.effects.contrast)},
      {QStringLiteral("saturation"), double(clip.effects.saturation)},
      {QStringLiteral("temperature"), double(clip.effects.temperature)},
      {QStringLiteral("cropL"), clip.effects.crop_l / 100.0},
      {QStringLiteral("cropT"), clip.effects.crop_t / 100.0},
      {QStringLiteral("cropR"), clip.effects.crop_r / 100.0},
      {QStringLiteral("cropB"), clip.effects.crop_b / 100.0},
      {QStringLiteral("rotation"), clip.effects.rotation_cdeg / 100.0},
      {QStringLiteral("flipH"), clip.effects.flip_h},
      {QStringLiteral("flipV"), clip.effects.flip_v},
      {QStringLiteral("effects"), clip.effects.any()},
      {QStringLiteral("keys"), keyMaps(clip)},
      {QStringLiteral("label"), int(clip.label)},
      {QStringLiteral("markers"), [&clip] {
         QVariantList list;
         for (const ed::Marker &m : clip.markers)
           list.append(QVariantMap{{QStringLiteral("at"), ed::toSeconds(m.at)},
                                   {QStringLiteral("colour"), int(m.colour)},
                                   {QStringLiteral("name"), fromUtf8(m.name)}});
         return list;
       }()}};
}

QVariantMap EditorController::trackSummary(std::size_t i) const {
  const auto &t = project_.timeline();
  const auto &track = t.tracks[i];
  const bool isVideo = track.kind == ed::TrackKind::Video;
  const int ordinal =
      1 +
      int(std::count_if(
          t.tracks.begin(), t.tracks.begin() + std::ptrdiff_t(i),
          [&](const ed::Track &other) { return other.kind == track.kind; }));
  const ed::TrackFlags flags = track.flags;
  QVariantList dissolves;
  for (const ed::Transition &transition : track.transitions)
    if (const auto ref = project_.findClip(transition.after))
      dissolves.append(QVariantMap{
          {QStringLiteral("after"), int(transition.after)},
          {QStringLiteral("duration"), ed::toSeconds(transition.duration)},
          {QStringLiteral("cut"),
           ed::toSeconds(track.clips[ref->index].end())}});
  return {
      {QStringLiteral("index"), int(i)},
      {QStringLiteral("id"), int(track.id)},
      {QStringLiteral("clipCount"), int(track.clips.size())},
      {QStringLiteral("upper"), isVideo && ordinal > 1},
      {QStringLiteral("dissolves"), dissolves},
      {QStringLiteral("locked"), flags.locked},
      {QStringLiteral("muted"), flags.muted},
      {QStringLiteral("solo"), flags.solo},
      {QStringLiteral("hidden"), flags.hidden},
      {QStringLiteral("syncLocked"), flags.sync_locked},
      {QStringLiteral("kind"),
       isVideo ? QStringLiteral("video") : QStringLiteral("audio")},
      {QStringLiteral("name"),
       (isVideo ? QStringLiteral("V%1") : QStringLiteral("A%1")).arg(ordinal)}};
}

// Full materialization is used only by explicit inspection callers.
QVariantList EditorController::tracks() const {
  const auto &t = project_.timeline();
  QVariantList result;
  for (std::size_t i = 0; i < t.tracks.size(); ++i) {
    auto track = trackSummary(i);
    QVariantList clips;
    for (const auto &clip : t.tracks[i].clips) clips.append(editorClipMap(t, clip));
    track.insert(QStringLiteral("clips"), clips);
    result.append(track);
  }
  return result;
}

QVariantList EditorController::media() const {
  QVariantList result;
  for (const ed::Media &m : project_.timeline().media)
    result.append(QVariantMap{{QStringLiteral("id"), int(m.id)},
                              {QStringLiteral("name"), displayName(m)},
                              {QStringLiteral("path"), fromUtf8(m.path)},
                              {QStringLiteral("duration"), ed::toSeconds(m.duration)},
                              {QStringLiteral("hasVideo"), m.has_video},
                              {QStringLiteral("hasAudio"), m.has_audio},
                              {QStringLiteral("width"), m.width},
                              {QStringLiteral("height"), m.height},
                              {QStringLiteral("codec"), codecOf(m.id)},
                              {QStringLiteral("missing"), !m.isTitle() && !QFileInfo(fromUtf8(m.path)).isFile()},
                              {QStringLiteral("title"), m.isTitle()},
                              {QStringLiteral("text"), m.title ? fromUtf8(m.title->text) : QString()},
                              {QStringLiteral("font"), m.title ? fromUtf8(m.title->font) : QString()},
                              {QStringLiteral("size"), m.title ? m.title->size : 0},
                              {QStringLiteral("color"), m.title ? rgbaName(m.title->rgba) : QString()},
                              {QStringLiteral("align"), m.title ? int(m.title->align) : 0},
                              {QStringLiteral("place"), m.title ? int(m.title->place) : 0}});
  return result;
}

namespace {
// The picture size the export fits into a box: the source after its crop
// and rotation (the Rust core's output_size).
std::pair<double, double> effectedSize(const ed::Clip &clip, const ed::Media &m) {
  const ed::ClipEffects &fx = clip.effects;
  if (!fx.transform() || m.width <= 0 || m.height <= 0)
    return {double(m.width), double(m.height)};
  const std::int32_t crop[4] = {fx.crop_l, fx.crop_t, fx.crop_r, fx.crop_b};
  double matrix[6], mask[4], size[2] = {double(m.width), double(m.height)};
  wam_effect_view(m.width, m.height, m.width, m.height, crop, fx.rotation_cdeg, fx.flip_h, fx.flip_v, matrix, mask, size);
  return {size[0], size[1]};
}
} // namespace

QRectF EditorController::previewRect() const {
  const ed::Timeline &t = project_.timeline();
  const auto ref = project_.findClip(current_clip_);
  if (!ref)
    return {};
  const ed::Clip &clip = t.tracks[ref->track].clips[ref->index];
  const ed::Media *m = t.findMedia(clip.media);
  const Ticks local = std::clamp(playhead_ - clip.start, Ticks{0}, clip.duration());
  const auto keyed = [&](ed::KeyParam param) { return std::int32_t(std::lround(ed::keyedAt(clip, param, local))); };
  const std::int32_t pos_x = keyed(ed::KeyParam::PosX), pos_y = keyed(ed::KeyParam::PosY),
                     scale = keyed(ed::KeyParam::Scale);
  if (m == nullptr || (pos_x == 0 && pos_y == 0 && scale == ed::kPlacementUnity))
    return {};
  double r[4] = {0, 0, 0, 0};
  const auto [ew, eh] = effectedSize(clip, *m);
  wam_place(t.width, t.height, ew, eh, scale, pos_x, pos_y, r);
  return {r[0] / t.width, r[1] / t.height, r[2] / t.width, r[3] / t.height};
}

QVariantMap EditorController::previewPlacement() const {
  const auto rect = previewRect();
  return {{"x", rect.x()}, {"y", rect.y()}, {"w", rect.isEmpty() ? 1. : rect.width()},
          {"h", rect.isEmpty() ? 1. : rect.height()}, {"placed", !rect.isEmpty()}};
}

QVariantList EditorController::missingMedia() const {
  QVariantList result;
  for (const ed::Media &m : project_.timeline().media)
    if (!m.isTitle() && !QFileInfo(fromUtf8(m.path)).isFile())
      result.append(int(m.id));
  return result;
}

QVariantList EditorController::audioPlayers() const {
  QVariantList result;
  for (const AudioLane &lane : lanes_)
    result.append(QVariant::fromValue(static_cast<QObject *>(lane.player)));
  return result;
}

QString EditorController::codecOf(std::uint32_t media) const {
  const auto found = facts_.find(media);
  if (found == facts_.end())
    return {};
  const std::string &signature =
      found->second.has_video ? found->second.video_signature : found->second.audio_signature;
  return fromUtf8(signature.substr(0, signature.find('|')));
}

QString EditorController::formatText() const {
  const ed::Timeline &t = project_.timeline();
  const double fps = double(t.rate.num) / double(t.rate.den);
  return QStringLiteral("%1×%2 · %3 fps").arg(t.width).arg(t.height).arg(fps, 0, 'g', 5);
}

double EditorController::duration() const { return ed::toSeconds(project_.timeline().duration()); }
double EditorController::frameDuration() const { return ed::toSeconds(project_.timeline().rate.frameTicks()); }
double EditorController::playhead() const { return ed::toSeconds(playhead_); }

QString EditorController::projectName() const {
  return project_path_.isEmpty() ? QStringLiteral("Untitled") : QFileInfo(project_path_).completeBaseName();
}

void EditorController::setStatus(const QString &status) {
  if (status_ == status)
    return;
  status_ = status;
  emit statusChanged();
}

void EditorController::edited() {
  const ed::Timeline &t = project_.timeline();
  const auto gone = std::remove_if(selection_.begin(), selection_.end(),
                                   [this](std::uint32_t id) { return !project_.findClip(id); });
  const bool pruned = gone != selection_.end();
  selection_.erase(gone, selection_.end());
  if (selected_ != 0 && !project_.findClip(selected_))
    selected_ = selection_.empty() ? 0 : selection_.back();
  if (pruned)
    emit selectionChanged();
  if (current_clip_ != 0 && !project_.findClip(current_clip_))
    current_clip_ = 0;
  // A source that left the bin (undo, a new project) leaves the monitor.
  std::erase_if(source_memory_, [&t](const auto &entry) { return t.findMedia(entry.first) == nullptr; });
  if (source_media_ != 0 && t.findMedia(source_media_) == nullptr) {
    source_media_ = 0;
    source_in_.reset();
    source_out_.reset();
    source_seek_.reset();
    if (source_ != nullptr)
      source_->stop();
    source_active_ = false;
    emit sourceChanged();
    emit sourceMarksChanged();
  }
  // A target that no longer names a track of its kind falls back to the first.
  for (auto [target, kind] : {std::pair{&target_video_, ed::TrackKind::Video}, std::pair{&target_audio_, ed::TrackKind::Audio}})
    if (*target >= 0 && (std::size_t(*target) >= t.tracks.size() || t.tracks[std::size_t(*target)].kind != kind)) {
      *target = -1;
      emit targetsChanged();
    }
  refreshLanes();
  emit timelineChanged();
  emit selectionInfoChanged();
  emit projectChanged();
  emit placementChanged();
  updateOverlays();
  if (playhead_ > t.duration())
    setPlayheadTicks(t.duration(), !playing_);
}

// ---------------------------------------------------------------------------
// Media bin
// ---------------------------------------------------------------------------

void EditorController::importMediaList(const QList<QUrl> &files) {
  for (const QUrl &file : files)
    importMedia(file, false);
}

void EditorController::importMedia(const QUrl &file, bool append) {
  if (!file.isLocalFile()) {
    setStatus(QStringLiteral("Only local files can be edited."));
    return;
  }
  const QString path = QFileInfo(file.toLocalFile()).absoluteFilePath();
  if (!QFileInfo(path).isFile()) {
    setStatus(QStringLiteral("%1 is not a readable file.").arg(QFileInfo(path).fileName()));
    return;
  }
  const std::string utf8 = path.toUtf8().toStdString();
  for (const ed::Media &m : project_.timeline().media)
    if (m.path == utf8) {
      if (append)
        appendToTimeline(int(m.id));
      return;
    }
  QString error;
  const auto ffprobe = resolveTool("FFprobe", "ffprobe", &error);
  if (ffprobe.empty()) {
    setStatus(error);
    emit importFinished(path, false);
    return;
  }
  ++pending_imports_;
  emit pendingImportsChanged();
  setStatus(QStringLiteral("Reading %1…").arg(QFileInfo(path).fileName()));
  QPointer<EditorController> self(this);
  enqueueProbe(ed::buildStreamProbe(ffprobe, filesystemPath(path)), 4 << 20,
           [self, path, utf8, append](std::optional<QByteArray> output) {
    if (!self)
      return;
    std::string why = "ffprobe could not read it";
    std::optional<ed::SourceFacts> facts;
    if (output)
      facts = ed::parseStreamProbe(std::string_view(output->constData(), size_t(output->size())), &why);
    const QString name = QFileInfo(path).fileName();
    std::optional<std::uint32_t> id;
    if (facts) {
      id = self->project_.addMedia(ed::mediaFromFacts(utf8, *facts));
      if (!id)
        why = "its duration or streams are out of range";
    }
    if (!id) {
      self->setStatus(QStringLiteral("Could not import %1: %2.").arg(name, fromUtf8(why)));
      emit self->importFinished(path, false);
      self->finishImport();
      return;
    }
    self->facts_[*id] = *facts;
    self->edited();
    self->setStatus(QStringLiteral("Imported %1.").arg(name));
    // A Finder drop onto the timeline: placed where it was dropped.
    if (self->pending_places_.contains(path)) {
      const auto place = self->pending_places_.take(path);
      self->dropMedia(int(*id), place.first, ed::toSeconds(place.second));
    }
    if (append)
      self->appendToTimeline(int(*id));
    if (facts->has_video)
      self->probeKeyframes(*id, path);
    emit self->importFinished(path, true);
    self->finishImport();
  });
}

void EditorController::requestMediaArt(int id) {
  if (const auto* media = project_.timeline().findMedia(std::uint32_t(id))) requestArt(*media);
}

void EditorController::requestArt(const ed::Media &media) {
  if (media.isTitle())
    return;
  art_->request(media.id, fromUtf8(media.path), media.has_video, media.has_audio, ed::toSeconds(media.duration));
}

void EditorController::finishImport() {
  pending_imports_ = std::max(0, pending_imports_ - 1);
  emit pendingImportsChanged();
}

void EditorController::enqueueProbe(::wam::ProcessCommand command, qint64 limit, ProbeResult done) {
  probes_.push_back({std::move(command), limit, std::move(done)});
  startProbes();
}

void EditorController::startProbes() {
  // Initial imports add bin rows in drop order. Reprobes of existing rows
  // can finish independently without changing that order.
  while (running_probes_ < (pending_imports_ ? 1 : 2) && !probes_.empty()) {
    auto probe = std::move(probes_.front());
    probes_.pop_front();
    ++running_probes_;
    runProbe(this, probe.command, probe.limit,
             [self = QPointer(this), generation = probe_generation_, done = std::move(probe.done)]
             (std::optional<QByteArray> result) {
      if (!self) return;
      if (generation == self->probe_generation_) done(std::move(result));
      if (!self) return;
      --self->running_probes_;
      self->startProbes();
    });
  }
}

void EditorController::probeKeyframes(std::uint32_t media, const QString &path) {
  QString error;
  const auto ffprobe = resolveTool("FFprobe", "ffprobe", &error);
  if (ffprobe.empty())
    return;
  QPointer<EditorController> self(this);
  enqueueProbe(ed::buildKeyframeProbe(ffprobe, filesystemPath(path)), kKeyframeProbeLimitBytes,
           [self, media, path](std::optional<QByteArray> output) {
    const auto* current = self ? self->project_.timeline().findMedia(media) : nullptr;
    if (!current || !output || fromUtf8(current->path) != path) return;
    const auto found = self->facts_.find(media);
    if (found != self->facts_.end())
      ed::parseKeyframeProbe(std::string_view(output->constData(), size_t(output->size())), found->second);
  });
}

// A source with picture and sound goes on the video track with its sound
// on the first unlocked audio track, linked, as one undo step; anything else
// on the first track of its kind. `append`: at the track's end, else at `at`
// (inserting or overwriting by the edit mode).
std::optional<std::uint32_t> EditorController::placeLinked(std::size_t track, const ed::Media &m, Ticks at,
                                                           bool append, bool overwrite) {
  const ed::Timeline &t = project_.timeline();
  const bool video = t.tracks[track].kind == ed::TrackKind::Video;
  // A title's source is an hour long so it can be stretched; it lands 3 s.
  const Ticks length = m.isTitle() ? 3 * ed::kTicksPerSecond : m.duration;
  std::vector<std::size_t> tracks{track};
  if (video && m.has_audio) {
    std::optional<std::size_t> sound;
    if (target_audio_ >= 0 && std::size_t(target_audio_) < t.tracks.size() &&
        t.tracks[std::size_t(target_audio_)].kind == ed::TrackKind::Audio &&
        !t.tracks[std::size_t(target_audio_)].flags.locked)
      sound = std::size_t(target_audio_);
    for (std::size_t i = 0; i < t.tracks.size() && !sound; ++i)
      if (t.tracks[i].kind == ed::TrackKind::Audio && !t.tracks[i].flags.locked)
        sound = i;
    if (sound)
      tracks.push_back(*sound);
  }
  // An appended picture lands at its track's end, its sound beside it
  // (overwriting there: the sound track may run longer); otherwise both at
  // `at`, inserting or overwriting by the edit mode -- one edit, linked.
  const Ticks when = append ? t.tracks[track].end() : at;
  const auto ids = append && tracks.size() == 2 && t.tracks[tracks[1]].end() > when
                       ? project_.overwriteClips(tracks, m.id, 0, length, when)
                   : overwrite ? project_.overwriteClips(tracks, m.id, 0, length, when)
                                : project_.insertClips(tracks, m.id, 0, length, when);
  if (!ids)
    return std::nullopt;
  return ids->front();
}

bool EditorController::appendToTimeline(int mediaId) {
  const ed::Timeline &t = project_.timeline();
  const ed::Media *m = t.findMedia(std::uint32_t(mediaId));
  if (m == nullptr)
    return false;
  // The first track of the kind the media has, video preferred.
  // The targeted track of the media's kind first, then the first one.
  std::vector<std::size_t> order;
  const int target = m->has_video ? target_video_ : target_audio_;
  if (target >= 0 && std::size_t(target) < t.tracks.size())
    order.push_back(std::size_t(target));
  for (std::size_t i = 0; i < t.tracks.size(); ++i)
    order.push_back(i);
  for (const std::size_t i : order) {
    const bool fits = t.tracks[i].kind == ed::TrackKind::Video ? m->has_video : !m->has_video && m->has_audio;
    if (!fits)
      continue;
    const ed::Media media = *m;
    const auto id = placeLinked(i, media, 0, true, overwrite_);
    if (!id)
      return false;
    selected_ = *id;
    emit selectionChanged();
  emit selectionInfoChanged();
    edited();
    return true;
  }
  return false;
}

bool EditorController::insertAtPlayhead(int mediaId) {
  const ed::Timeline &t = project_.timeline();
  const ed::Media *m = t.findMedia(std::uint32_t(mediaId));
  if (m == nullptr)
    return false;
  // The targeted track of the media's kind first, then the first one.
  std::vector<std::size_t> order;
  const int target = m->has_video ? target_video_ : target_audio_;
  if (target >= 0 && std::size_t(target) < t.tracks.size())
    order.push_back(std::size_t(target));
  for (std::size_t i = 0; i < t.tracks.size(); ++i)
    order.push_back(i);
  for (const std::size_t i : order) {
    const bool fits = t.tracks[i].kind == ed::TrackKind::Video ? m->has_video : !m->has_video && m->has_audio;
    if (!fits)
      continue;
    const ed::Media media = *m;
    const bool overwrite = overwrite_;
    overwrite_ = false;
    const auto id = placeLinked(i, media, playhead_, false, overwrite_);
    overwrite_ = overwrite;
    if (!id)
      return false;
    selected_ = *id;
    emit selectionChanged();
  emit selectionInfoChanged();
    edited();
    return true;
  }
  return false;
}

void EditorController::select(int clipId) { selectClip(clipId, 0); }

void EditorController::selectClip(int clipId, int mode) {
  const bool exists = clipId > 0 && project_.findClip(std::uint32_t(clipId));
  const auto id = std::uint32_t(clipId);
  const auto at = std::find(selection_.begin(), selection_.end(), id);
  if (mode == 0) {
    // A click on a clip already in a multi-selection keeps the set, so it
    // can be dragged together; anything else replaces it.
    if (!exists)
      selection_.clear();
    else if (at == selection_.end())
      selection_.assign(1, id);
  } else if (exists && mode == 1 && at != selection_.end()) {
    selection_.erase(at);
    // Its linked partner leaves with it.
    const auto ref = project_.findClip(id);
    const std::uint32_t partner = project_.timeline().tracks[ref->track].clips[ref->index].link;
    selection_.erase(std::remove(selection_.begin(), selection_.end(), partner), selection_.end());
  } else if (exists && at == selection_.end()) {
    selection_.push_back(id);
  }
  // A linked pair is picked as one (it moves and trims as one).
  for (std::size_t i = 0; i < selection_.size(); ++i)
    if (const auto ref = project_.findClip(selection_[i]))
      if (const std::uint32_t partner = project_.timeline().tracks[ref->track].clips[ref->index].link;
          partner != 0 && std::find(selection_.begin(), selection_.end(), partner) == selection_.end())
        selection_.push_back(partner);
  selected_ = exists && std::find(selection_.begin(), selection_.end(), id) != selection_.end()
                  ? id
                  : (selection_.empty() ? 0 : selection_.back());
  emit selectionChanged();
  emit selectionInfoChanged();
}

void EditorController::replaceSelection(std::vector<std::uint32_t> ids, std::uint32_t primary) {
  selection_ = std::move(ids);
  selected_ = primary;
  emit selectionChanged();
  emit selectionInfoChanged();
}

void EditorController::selectAll() {
  std::vector<std::uint32_t> ids;
  for (const ed::Track &track : project_.timeline().tracks)
    for (const ed::Clip &clip : track.clips)
      ids.push_back(clip.id);
  const auto primary = ids.empty() ? 0 : ids.back();
  replaceSelection(std::move(ids), primary);
}

void EditorController::clearSelection() { selectClip(0, 0); }

void EditorController::selectRange(const QVariantList &indices, double from, double to, bool add) {
  if (!add)
    selection_.clear();
  const Ticks a = ed::snapToFrame(std::min(from, to), project_.timeline().rate);
  const Ticks b = ed::snapToFrame(std::max(from, to), project_.timeline().rate);
  const auto &tracks = project_.timeline().tracks;
  for (const QVariant &index : indices) {
    const int t = index.toInt();
    if (t < 0 || t >= int(tracks.size()))
      continue;
    for (const ed::Clip &clip : tracks[std::size_t(t)].clips)
      if (clip.start < std::max(b, a + 1) && clip.end() > a &&
          std::find(selection_.begin(), selection_.end(), clip.id) == selection_.end())
        selection_.push_back(clip.id);
  }
  selected_ = selection_.empty() ? 0 : selection_.back();
  emit selectionChanged();
  emit selectionInfoChanged();
}

bool EditorController::addDissolve(int clipId, double seconds) {
  if (!editable(std::uint32_t(clipId)))
    return false;
  if (!project_.addTransition(std::uint32_t(clipId), ed::snapToFrame(seconds, project_.timeline().rate))) {
    setStatus(QStringLiteral("A dissolve needs a picture right after this one on its track, and source to spare on both sides."));
    return false;
  }
  edited();
  return true;
}

bool EditorController::removeDissolve(int clipId) {
  if (!editable(std::uint32_t(clipId)) || !project_.removeTransition(std::uint32_t(clipId)))
    return false;
  edited();
  return true;
}

bool EditorController::addTrack(bool video) {
  const auto at = project_.addTrack(video ? ed::TrackKind::Video : ed::TrackKind::Audio);
  if (!at)
    return false;
  edited();
  return true;
}

QVariantList EditorController::selection() const {
  QVariantList result;
  for (const std::uint32_t id : selection_)
    result.append(int(id));
  return result;
}

bool EditorController::trackEditable(std::size_t track) {
  if (track < project_.timeline().tracks.size() && project_.timeline().tracks[track].flags.locked) {
    setStatus(QStringLiteral("That track is locked."));
    return false;
  }
  return true;
}

bool EditorController::editable(std::uint32_t clip) {
  const auto ref = project_.findClip(clip);
  return ref && trackEditable(ref->track);
}

bool EditorController::moveSelection(double deltaSeconds) {
  for (const std::uint32_t id : selection_)
    if (!editable(id))
      return false;
  const Ticks frame = project_.timeline().rate.frameTicks();
  const double frames = std::round(deltaSeconds * double(ed::kTicksPerSecond) / double(frame));
  if (!std::isfinite(frames) || !project_.moveMany(selection_, Ticks(frames) * frame)) {
    setStatus(QStringLiteral("The clips would overlap others or start before zero."));
    refreshLanes();
    emit timelineChanged();
    return false;
  }
  edited();
  return true;
}

bool EditorController::removeSelection(bool ripple) { return removeClips(selection_, ripple); }

bool EditorController::removeClips(const std::vector<std::uint32_t> &ids, bool ripple) {
  for (const std::uint32_t id : ids)
    if (!editable(id))
      return false;
  if (!project_.removeClips(ids, ripple))
    return false;
  edited();
  return true;
}

bool EditorController::splitClipAt(int clipId, double seconds) {
  if (!editable(std::uint32_t(clipId)))
    return false;
  if (!project_.split(std::uint32_t(clipId), ed::snapToFrame(seconds, project_.timeline().rate)))
    return false;
  edited();
  return true;
}

bool EditorController::dropMedia(int mediaId, int track, double seconds) {
  return placeMedia(mediaId, track, seconds, overwrite_);
}

bool EditorController::placeMedia(int mediaId, int track, double seconds, bool overwrite) {
  const ed::Timeline &t = project_.timeline();
  const ed::Media *m = t.findMedia(std::uint32_t(mediaId));
  if (m == nullptr || track < 0 || std::size_t(track) >= t.tracks.size() || !trackEditable(std::size_t(track)))
    return false;
  const bool fits = t.tracks[std::size_t(track)].kind == ed::TrackKind::Video ? m->has_video : m->has_audio;
  if (!fits) {
    setStatus(t.tracks[std::size_t(track)].kind == ed::TrackKind::Video ? QStringLiteral("That source has no picture.")
                                                                        : QStringLiteral("That source has no sound."));
    return false;
  }
  const Ticks at = ed::snapToFrame(seconds, t.rate);
  const ed::Media media = *m;
  const auto id = placeLinked(std::size_t(track), media, at, false, overwrite);
  if (!id)
    return false;
  selection_.assign(1, *id);
  selected_ = *id;
  emit selectionChanged();
  emit selectionInfoChanged();
  edited();
  return true;
}

double EditorController::markIn() const { return mark_in_ ? ed::toSeconds(*mark_in_) : -1.0; }
double EditorController::markOut() const { return mark_out_ ? ed::toSeconds(*mark_out_) : -1.0; }

void EditorController::setMarkIn() {
  mark_in_ = playhead_;
  if (mark_out_ && *mark_out_ <= *mark_in_)
    mark_out_.reset();
  emit marksChanged();
}

void EditorController::setMarkOut() {
  mark_out_ = playhead_;
  if (mark_in_ && *mark_in_ >= *mark_out_)
    mark_in_.reset();
  emit marksChanged();
}

void EditorController::clearMarks() {
  mark_in_.reset();
  mark_out_.reset();
  emit marksChanged();
}

void EditorController::goToMark(int which) {
  const auto &mark = which <= 0 ? mark_in_ : mark_out_;
  if (mark) {
    if (playing_)
      pause();
    setPlayheadTicks(*mark, true);
  }
}

void EditorController::setLoop(bool loop) {
  if (loop_ == loop)
    return;
  loop_ = loop;
  emit loopChanged();
}

void EditorController::setOverwriteMode(bool overwrite) {
  if (overwrite_ == overwrite)
    return;
  overwrite_ = overwrite;
  emit editModeChanged();
}

void EditorController::setTrackFlag(int track, const QString &flag, bool value) {
  if (track < 0 || std::size_t(track) >= project_.timeline().tracks.size())
    return;
  ed::TrackFlags f = project_.timeline().tracks[std::size_t(track)].flags;
  if (flag == QLatin1String("locked"))
    f.locked = value;
  else if (flag == QLatin1String("muted"))
    f.muted = value;
  else if (flag == QLatin1String("solo"))
    f.solo = value;
  else if (flag == QLatin1String("hidden"))
    f.hidden = value;
  else if (flag == QLatin1String("synclock"))
    f.sync_locked = value;
  else
    return;
  // Saved with the project, so they mark it changed; never an undo step.
  if (!project_.setTrackFlags(std::size_t(track), f))
    return;
  refreshLanes();
  emit timelineChanged();
  emit projectChanged();
  updateOverlays();
  if (playing_)
    followAudio();
  else
    setPlayheadTicks(playhead_, true);
}

// The planner honours the track switches itself.
ed::Timeline EditorController::exportedTimeline() const { return project_.timeline(); }

bool EditorController::splitAtPlayhead() {
  // The selected clip when the playhead is inside it, else everything under
  // the playhead (Premiere's "add edit to all tracks").
  bool split = false;
  if (const auto ref = project_.findClip(selected_)) {
    const ed::Clip &clip = project_.timeline().tracks[ref->track].clips[ref->index];
    if (clip.start < playhead_ && playhead_ < clip.end())
      split = project_.split(selected_, playhead_).has_value();
  }
  if (!split)
    split = project_.splitAll(playhead_) > 0;
  if (split)
    edited();
  else
    setStatus(QStringLiteral("Nothing to split under the playhead."));
  return split;
}

bool EditorController::rippleDeleteSelected() { return removeSelection(true); }

bool EditorController::moveClip(int clipId, int track, double startSeconds) {
  if (!editable(std::uint32_t(clipId)))
    return false;
  if (track < 0 || !project_.move(std::uint32_t(clipId), std::size_t(track),
                                  ed::snapToFrame(startSeconds, project_.timeline().rate))) {
    setStatus(QStringLiteral("A clip cannot overlap another clip on its track."));
    emit timelineChanged();  // let a refused drag spring back
    return false;
  }
  edited();
  return true;
}

bool EditorController::trimClipStart(int clipId, double startSeconds) {
  if (!editable(std::uint32_t(clipId)))
    return false;
  if (!project_.trimStart(std::uint32_t(clipId), ed::snapToFrame(startSeconds, project_.timeline().rate))) {
    refreshLanes();
    emit timelineChanged();
    return false;
  }
  edited();
  return true;
}

bool EditorController::trimClipEnd(int clipId, double endSeconds) {
  if (!editable(std::uint32_t(clipId)))
    return false;
  if (!project_.trimEnd(std::uint32_t(clipId), ed::snapToFrame(endSeconds, project_.timeline().rate))) {
    refreshLanes();
    emit timelineChanged();
    return false;
  }
  edited();
  return true;
}

bool EditorController::nudgeSelected(int direction) {
  const auto ref = project_.findClip(selected_);
  if (!ref || direction == 0 || !trackEditable(ref->track))
    return false;
  if (direction < 0 && ref->index == 0)
    return false;
  const std::size_t target = direction < 0 ? ref->index - 1 : ref->index + 1;
  if (!project_.reorder(selected_, target))
    return false;
  edited();
  return true;
}

void EditorController::undo() { stepHistory(false); }
void EditorController::redo() { stepHistory(true); }

bool EditorController::stepHistory(bool redo) {
#ifdef Q_OS_UNIX
  if (agent_) {
    if (auto record = project_.workspaceRecord(redo)) {
      const auto inverse = agent_->restore(*record);
      if (!inverse) return false;
      project_.finishWorkspaceStep(redo, *inverse);
      emit timelineChanged();
      return true;
    }
  }
#endif
  if (!(redo ? project_.redo() : project_.undo())) return false;
  edited();
  return true;
}

double EditorController::snapTime(double seconds, double tolerance, int excludeClip) const {
  const ed::Timeline &t = project_.timeline();
  const Ticks snapped = ed::snapToFrame(seconds, t.rate);
  Ticks best = snapped;
  double distance = tolerance;
  const auto consider = [&](Ticks edge) {
    const double d = std::abs(ed::toSeconds(edge) - seconds);
    if (d <= distance) {
      distance = d;
      best = edge;
    }
  };
  consider(0);
  consider(playhead_);
  for (const ed::Marker &m : t.markers)
    consider(m.at);
  for (const ed::Track &track : t.tracks)
    for (const ed::Clip &clip : track.clips)
      if (int(clip.id) != excludeClip) {
        consider(clip.start);
        consider(clip.end());
        for (const ed::Marker &m : clip.markers)
          consider(clip.start + m.at);
      }
  return ed::toSeconds(best);
}

// ---------------------------------------------------------------------------
// Project files
// ---------------------------------------------------------------------------

void EditorController::newProject() {
  ++probe_generation_;
  probes_.clear();
  pending_places_.clear();
  if (std::exchange(pending_imports_, 0)) emit pendingImportsChanged();
  pause();
  pending_cue_.reset();
  composite_.reset();
  releaseSpare();
  if (preview_ && (preview_->hasMedia() || preview_->loading())) preview_->stop();
  project_.reset(ed::emptyTimeline());
  saved_ = project_.timeline();
  facts_.clear();
  project_path_.clear();
  selected_ = 0;
  selection_.clear();
  mark_in_.reset();
  mark_out_.reset();
  emit marksChanged();
  art_->cancel();
  current_clip_ = 0;
  emit selectionChanged();
  emit selectionInfoChanged();
  edited();
  setPlayheadTicks(0, false);
  setStatus({});
}

bool EditorController::openProject(const QUrl &file) {
  QFile in(file.toLocalFile());
  if (!file.isLocalFile() || !in.open(QIODevice::ReadOnly)) {
    setStatus(QStringLiteral("Could not open the project file."));
    return false;
  }
  // One byte past the limit is enough to know it is over the limit.
  const QByteArray bytes = in.read(qint64(ed::kMaximumProjectBytes) + 1);
  std::string error;
  auto timeline = ed::parse(std::string_view(bytes.constData(), size_t(bytes.size())), &error);
  if (!timeline) {
    setStatus(QStringLiteral("%1 is not a valid WAM project (%2).").arg(QFileInfo(in).fileName(), fromUtf8(error)));
    return false;
  }
  newProject();
  project_.reset(std::move(*timeline));
  saved_ = project_.timeline();
  project_path_ = QFileInfo(in).absoluteFilePath();
  edited();
  const int missing = reprobeSources();
  setStatus(missing == 0 ? QStringLiteral("Opened %1.").arg(projectName())
                         : QStringLiteral("Opened %1; %2 source file(s) are missing -- relink them.")
                               .arg(projectName())
                               .arg(missing));
  return true;
}

// Re-probe every source: the file may have changed or gone since it was
// saved, and stream copy needs current keyframes. Returns how many are gone.
int EditorController::reprobeSources() {
  int missing = 0;
  QString toolError;
  const auto ffprobe = resolveTool("FFprobe", "ffprobe", &toolError);
  for (const ed::Media &m : project_.timeline().media) {
    if (m.isTitle())
      continue;
    const QString path = fromUtf8(m.path);
    if (!QFileInfo(path).isFile()) {
      ++missing;
      continue;
    }
    if (ffprobe.empty())
      break;
    const std::uint32_t id = m.id;
    QPointer<EditorController> self(this);
    enqueueProbe(ed::buildStreamProbe(ffprobe, filesystemPath(path)), 4 << 20,
             [self, id, path](std::optional<QByteArray> output) {
      const auto* source = self ? self->project_.timeline().findMedia(id) : nullptr;
      if (!source || !output || fromUtf8(source->path) != path) return;
      if (auto facts = ed::parseStreamProbe(std::string_view(output->constData(), size_t(output->size())))) {
        self->facts_[id] = *facts;
        if (facts->has_video)
          self->probeKeyframes(id, path);
      }
    });
  }
  return missing;
}

bool EditorController::saveProject() {
  if (project_path_.isEmpty())
    return false;
  return saveProjectAs(QUrl::fromLocalFile(project_path_));
}

bool EditorController::saveProjectAs(const QUrl &file) {
  if (!file.isLocalFile())
    return false;
  QString path = file.toLocalFile();
  if (QFileInfo(path).suffix().isEmpty())
    path += QStringLiteral(".wamedit");
  // QSaveFile: write beside, then atomically replace, so a failed save never
  // truncates the previous project.
  QSaveFile out(path);
  const std::string text = ed::serialize(project_.timeline());
  if (!out.open(QIODevice::WriteOnly) || out.write(text.data(), qint64(text.size())) != qint64(text.size()) ||
      !out.commit()) {
    setStatus(QStringLiteral("Could not save the project: %1").arg(out.errorString()));
    return false;
  }
  project_path_ = QFileInfo(path).absoluteFilePath();
  saved_ = project_.timeline();
  emit projectChanged();
  clearAutosave();
  setStatus(QStringLiteral("Saved %1.").arg(QFileInfo(path).fileName()));
  return true;
}

// ---------------------------------------------------------------------------
// Export
// ---------------------------------------------------------------------------

void EditorController::setExportFormat(int format) {
  if (format < 0 || format >= ed::kTimelinePresets || format == exportFormat())
    return;
  export_format_ = static_cast<ed::TimelinePreset>(format);
  emit exportFormatChanged();
}

QString EditorController::exportSuffix() const {
  return QString::fromLatin1(ed::timelinePresetExtension(export_format_));
}

void EditorController::exportTo(const QUrl &destination, bool range) {
  if (!destination.isLocalFile())
    return;
  QueuedExport job;
  job.destination = destination;
  job.preset = export_format_;
  job.timeline = project_.timeline();
  if (range && mark_in_ && mark_out_) {
    job.from = mark_in_;
    job.to = mark_out_;
  }
  queue_.push_back(std::move(job));
  emit exportQueueChanged();
  if (exporting())
    setStatus(QStringLiteral("Added to the render queue (%1 waiting).")
                  .arg(std::count_if(queue_.begin(), queue_.end(),
                                     [](const QueuedExport &j) { return j.state == QLatin1String("waiting"); })));
  else
    startQueued();
}

void EditorController::startQueued() {
  if (exporting())
    return;
  for (std::size_t i = 0; i < queue_.size(); ++i) {
    if (queue_[i].state != QLatin1String("waiting"))
      continue;
    queue_running_ = int(i);
    queue_[i].state = QStringLiteral("running");
    if (!startExport(queue_[i])) {
      queue_[i].state = QStringLiteral("failed");
      queue_[i].message = status_;
      queue_running_ = -1;
      continue;
    }
    emit exportQueueChanged();
    return;
  }
  queue_running_ = -1;
  emit exportQueueChanged();
}

QVariantList EditorController::exportQueue() const {
  static const char *kNames[] = {"MP4 · H.264", "MP4 · HEVC", "WebM · VP9", "MKV · Copy", "YouTube 1080p",
                                 "YouTube 4K",  "ProRes 422 HQ", "Audio · AAC", "Audio · WAV", "GIF"};
  QVariantList out;
  for (const QueuedExport &job : queue_)
    out.append(QVariantMap{{QStringLiteral("id"), job.requestId},
                           {QStringLiteral("name"), QFileInfo(job.destination.toLocalFile()).fileName()},
                           {QStringLiteral("preset"), QString::fromUtf8(kNames[int(job.preset)])},
                           {QStringLiteral("state"), job.state},
                           {QStringLiteral("progress"), job.progress},
                           {QStringLiteral("message"), job.message}});
  return out;
}

void EditorController::cancelQueued(int index) {
  if (index < 0 || std::size_t(index) >= queue_.size())
    return;
  if (index == queue_running_) {
    cancelExport();
    return;
  }
  if (queue_[std::size_t(index)].state == QLatin1String("waiting")) {
    queue_[std::size_t(index)].state = QStringLiteral("cancelled");
    emit exportQueueChanged();
  }
}

void EditorController::clearFinishedExports() {
  if (queue_running_ >= 0)
    return;  // indexes must stay stable while one runs
  queue_.erase(std::remove_if(queue_.begin(), queue_.end(),
                              [](const QueuedExport &j) { return j.state != QLatin1String("waiting"); }),
               queue_.end());
  emit exportQueueChanged();
}

bool EditorController::startExport(QueuedExport &job) {
  const ed::Timeline &snapshot = job.timeline;
  QString target = job.destination.toLocalFile();
  if (QFileInfo(target).suffix().isEmpty())
    target += QString::fromLatin1(ed::timelinePresetExtension(job.preset));
  const std::filesystem::path output = filesystemPath(QFileInfo(target).absoluteFilePath());
  for (const ed::Media &m : snapshot.media)
    if (QFileInfo(fromUtf8(m.path)) == QFileInfo(target)) {
      setStatus(QStringLiteral("Choose a different file name so a source is not overwritten."));
      return false;
    }
  QString error;
  const auto ffmpeg = resolveTool("FFmpeg", "ffmpeg", &error);
  if (ffmpeg.empty()) {
    setStatus(error);
    return false;
  }
  std::string staging_error;
  auto staging = ::wam::reserveExportStagingFile(output, &staging_error);
  if (staging.empty()) {
    setStatus(QStringLiteral("Could not prepare the export: %1").arg(fromUtf8(staging_error)));
    return false;
  }
  std::filesystem::path list = staging;
  list += ".ffconcat";
  for (const ed::Media &m : snapshot.media)
    if (m.isTitle()) {
      const QString image = titleImage(m);
      if (image.isEmpty()) {
        setStatus(QStringLiteral("Could not draw a title."));
        return false;
      }
      ed::SourceFacts &f = facts_[m.id];
      f.duration = m.duration;
      f.has_video = true;
      f.image = filesystemPath(image);
    }
  // Colour effects: the Rust grade as a LUT per clip, cached by its values.
  ed::LutsByClip luts;
  for (const ed::Track &track : snapshot.tracks)
    for (const ed::Clip &clip : track.clips)
      if (clip.effects.colour()) {
        const ed::ClipEffects &fx = clip.effects;
        const QString dir = QDir::cleanPath(autosaveDirectory() + QStringLiteral("/../Editor Grades"));
        QDir().mkpath(dir);
        const QString path = QStringLiteral("%1/grade-%2_%3_%4_%5.cube")
                                 .arg(dir).arg(fx.exposure_cev).arg(fx.contrast).arg(fx.saturation).arg(fx.temperature);
        std::string why;
        if (!QFileInfo::exists(path) && !ed::writeColourLut(fx, filesystemPath(path), &why)) {
          setStatus(QStringLiteral("Could not prepare a colour effect: %1").arg(fromUtf8(why)));
          return false;
        }
        luts[clip.id] = filesystemPath(path);
      }
  ed::Timeline source = snapshot;
  if (job.from && job.to)
    source = ed::extractRange(source, *job.from, *job.to);
  ed::ExportPlan plan = ed::planTimelineExport(source, facts_, job.preset, ffmpeg, staging, list, luts);
  std::filesystem::path progress = staging;
  progress += ".progress";
  // FFmpeg's machine-readable progress (out_time_us=...) for the export bar.
  plan.command.arguments.insert(plan.command.arguments.begin(),
                                {"-progress", ::wam::detail::pathArgument(progress), "-nostats"});
  const auto abandon = [&](const QString &why) {
    ::wam::removeExportStagingFile(staging);
    std::error_code ignored;
    std::filesystem::remove(list, ignored);
    setStatus(why);
    return false;
  };
  if (!plan.error.empty())
    return abandon(fromUtf8(plan.error));
  if (plan.stream_copy) {
    std::ofstream file(list, std::ios::binary | std::ios::trunc);
    file << plan.concat_list;
    if (!file.good())
      return abandon(QStringLiteral("Could not write the export's clip list."));
  }
  export_job_.reset();
  if (!export_job_.start("Timeline export", plan.command))
    return abandon(QStringLiteral("Another export is already running."));
  pause();
  export_ = ExportJob{output, std::move(staging), plan.stream_copy ? list : std::filesystem::path(), progress, false};
  export_duration_ = plan.duration;
  export_progress_ = 0;
  emit exportProgressChanged();
  emit exportingChanged();
  setStatus(plan.stream_copy ? QStringLiteral("Exporting by stream copy…")
            : plan.copy_refusal.empty()
                ? QStringLiteral("Exporting %1 frames…").arg(plan.video_frames)
                : QStringLiteral("Re-encoding (no stream copy: %1)…").arg(fromUtf8(plan.copy_refusal)));
  export_timer_->start();
  return true;
}

void EditorController::cancelExport() {
  if (!export_)
    return;
  export_->cancel_requested = true;
  export_job_.cancel();
  setStatus(QStringLiteral("Cancelling export…"));
}

void EditorController::endExport() {
  if (!export_)
    return;
  ::wam::removeExportStagingFile(export_->staging);
  {
    std::error_code ignored;
    std::filesystem::remove(export_->progress, ignored);
  }
  if (!export_->list.empty()) {
    std::error_code ignored;
    std::filesystem::remove(export_->list, ignored);
  }
  export_.reset();
  export_timer_->stop();
  emit exportingChanged();
}

void EditorController::pollExport() {
  if (export_ && export_duration_ > 0) {
    QFile progress(fromUtf8(export_->progress.string()));
    if (progress.open(QIODevice::ReadOnly)) {
      const QByteArray text = progress.readAll();
      const qsizetype at = text.lastIndexOf("out_time_us=");
      if (at >= 0) {
        const qint64 us = text.mid(at + 12, text.indexOf('\n', at) - at - 12).toLongLong();
        const double fraction = std::clamp(double(us) / (ed::toSeconds(export_duration_) * 1e6), 0.0, 1.0);
        if (fraction > export_progress_) {
          export_progress_ = fraction;
          emit exportProgressChanged();
          if (queue_running_ >= 0 && fraction - queue_[std::size_t(queue_running_)].progress >= 0.01) {
            queue_[std::size_t(queue_running_)].progress = fraction;
            emit exportQueueChanged();
          }
        }
      }
    }
  }
  if (!export_ || !export_job_.finished())
    return;
  const bool succeeded = export_job_.succeeded();
  const int code = export_job_.exitCode();
  export_job_.wait();
  export_job_.reset();
  const ExportJob job = *export_;
  QString message;
  bool ok = false;
  if (job.cancel_requested) {
    message = QStringLiteral("Export cancelled.");
  } else if (!succeeded) {
    message = QStringLiteral("Export failed (media tool exit code %1).").arg(code);
  } else {
    std::string commit_error;
    if (::wam::commitExportStagingFile(job.staging, job.output, &commit_error)) {
      export_->staging.clear();
      ok = true;
      message = QStringLiteral("Saved %1").arg(QFileInfo(fromUtf8(job.output.string())).fileName());
    } else {
      message = QStringLiteral("The export could not be saved: %1").arg(fromUtf8(commit_error));
    }
  }
  endExport();
  setStatus(message);
  if (queue_running_ >= 0) {
    QueuedExport &done = queue_[std::size_t(queue_running_)];
    done.state = ok ? QStringLiteral("done") : job.cancel_requested ? QStringLiteral("cancelled") : QStringLiteral("failed");
    done.progress = ok ? 1.0 : done.progress;
    done.message = message;
    queue_running_ = -1;
    emit exportQueueChanged();
  }
  emit exportFinished(ok, message);
  // The next in the queue, once this one has fully unwound.
  QTimer::singleShot(0, this, &EditorController::startQueued);
}

// ---------------------------------------------------------------------------
// Preview: the viewer follows the playhead
// ---------------------------------------------------------------------------

PlayerController *EditorController::ensureViewer() {
  if (preview_ == nullptr) {
    // The program viewer's two players, counted against the window cap like
    // player windows (each holds the same native session resources).
    for (PlayerController *&session : sessions_) {
      if (!windows_.reservePreviewSession()) {
        setStatus(QStringLiteral("Close a player window to preview: the session limit is reached."));
        break;
      }
      session = new PlayerController(this);
      session->bindSettings(windows_.settings(), false);
      session->setVolume(windows_.settings().initialVolume());
      PlayerController *player = session;
      connect(player, &PlayerController::positionChanged, this, [this, player] {
        if (player == preview_)
          followViewer();
      });
      for (auto signal : {&PlayerController::durationChanged, &PlayerController::playingChanged,
                          &PlayerController::loadingChanged, &PlayerController::hasMediaChanged})
        connect(player, signal, this, [this, player] {
          if (player == preview_)
            applyPendingCue();
          else
            applySpareCue();
        });
    }
    preview_ = sessions_[0];
    spare_ = sessions_[1];
    emit previewPlayerChanged();
  }
  return preview_;
}

void EditorController::cutTo(const ed::Clip &clip, Ticks source_time) {
  const Ticks frame = project_.timeline().rate.frameTicks();
  if (composite_ && composite_->top == clip.id && spare_ != nullptr) {
    // The end of a dissolve: the incoming clip is already playing on top,
    // so it simply becomes the program and the outgoing session parks.
    composite_.reset();
    std::swap(preview_, spare_);
    spare_->pause();
    current_clip_ = clip.id;
    emit previewPlayerChanged();
    emit compositeChanged();
    preCueNext();
    return;
  }
  const bool ready = spare_ != nullptr && spare_cue_ && spare_cue_->clip == clip.id &&
                     std::abs(spare_cue_->source - source_time) <= frame && !spare_cue_->needsSeek &&
                     spare_->hasMedia() && !spare_->loading();
  cut_clock_.start();
  cut_pending_ = true;
  cut_swapped_ = ready;
  cut_target_ = ed::toSeconds(source_time);
  if (ready) {
    // The spare already shows this frame, paused: play it, make it the
    // program, and park the other one -- no open stands between the cuts.
    spare_cue_.reset();
    pending_cue_.reset();
    if (const double rate = previewRate(clip, shuttle_rate_); spare_->rate() != rate)
      spare_->setRate(rate);
    spare_->play();
    std::swap(preview_, spare_);
    spare_->pause();
    current_clip_ = clip.id;
    emit previewPlayerChanged();
  } else {
    cueViewer(clip, source_time, true);
  }
  preCueNext();
}

// The next instant the picture changes -- a clip edge on any video track
// where the topmost clip differs -- and its clip, opened paused on that
// frame in the spare session.
void EditorController::preCueNext() {
  // WAM_TEST_EDITOR_NO_PRECUE: the single-session behaviour, for measuring
  // what pre-cueing buys (test launches only).
  static const bool disabled = testSeams() != nullptr && qEnvironmentVariableIsSet("WAM_TEST_EDITOR_NO_PRECUE");
  if (spare_ == nullptr || current_clip_ == 0 || disabled || composite_)
    return;  // (a composite's top holds the spare)
  const auto* current = project_.clip(current_clip_);
  if (!current) return;
  constexpr Ticks horizon = 3 * ed::kTicksPerSecond;
  const Ticks limit = playhead_ + horizon;
  next_precue_check_ = std::numeric_limits<Ticks>::max();
  // Each sorted track supplies its next edge. Never collect the rest of
  // the sequence to choose a decoder for the next few seconds.
  for (Ticks cursor = playhead_;;) {
    Ticks edge = limit + 1;
    for (const auto& track : project_.timeline().tracks) {
      if (track.kind != ed::TrackKind::Video || track.flags.hidden) continue;
      auto it = std::upper_bound(track.clips.begin(), track.clips.end(), cursor,
                                 [](Ticks t, const ed::Clip& c) { return t < c.end(); });
      if (it != track.clips.end())
        edge = std::min(edge, it->start > cursor ? it->start : it->end());
      for (const auto& transition : track.transitions) {
        if (const auto* outgoing = project_.clip(transition.after)) {
          const Ticks half = transition.duration / 2;
          for (const Ticks t : {outgoing->end() - half, outgoing->end() + half})
            if (t > cursor) edge = std::min(edge, t);
        }
      }
    }
    if (edge > limit) {
      next_precue_check_ = playhead_ + ed::kTicksPerSecond;
      releaseSpare();
      return;
    }
    cursor = edge;
    // A composite starting over the current picture: cue its top.
    if (const auto spec = compositeAt(edge); spec && spec->base == current->id) {
      const auto& top = *project_.clip(spec->top);
      const Ticks source = top.sourceAt(edge);
      if (spare_cue_ && spare_cue_->clip == spec->top && spare_cue_->source == source)
        return;
      cueSpare(top, source, true);
      return;
    }
    const auto next = pictureAt(edge);
    if (!next) {
      // A gap: the clip after it is the next picture.
      const auto after = videoClipAfter(edge);
      if (!after || after->start > limit) {
        next_precue_check_ = playhead_ + ed::kTicksPerSecond;
        releaseSpare();
        return;
      }
      const ed::Clip& target = *pictureAt(after->start);
      if (target.id == current->id)
        return;
      const ed::Media *media = project_.timeline().findMedia(target.media);
      if (media == nullptr)
        return;
      const Ticks source = target.sourceAt(after->start);
      if (spare_cue_ && spare_cue_->clip == target.id && spare_cue_->source == source)
        return;
      spare_cue_ = SpareCue{target.id, source, QUrl::fromLocalFile(fromUtf8(media->path)), false};
      break;
    }
    if (next->id == current->id)
      continue;
    // A split of the playing source plays straight through: no cut.
    if (next->media == current->media && next->start == current->end() && next->in == current->out) {
      releaseSpare();
      return;
    }
    const ed::Media *media = project_.timeline().findMedia(next->media);
    if (media == nullptr)
      return;
    const Ticks source = next->sourceAt(edge);
    if (spare_cue_ && spare_cue_->clip == next->id && spare_cue_->source == source)
      return;
    spare_cue_ = SpareCue{next->id, source, QUrl::fromLocalFile(fromUtf8(media->path)), false};
    break;
  }
  if (!spare_cue_)
    return;
  const double seconds = ed::toSeconds(spare_cue_->source);
  if (spare_->source() == spare_cue_->url && spare_->hasMedia() && !spare_->loading()) {
    spare_->pause();
    spare_->seekTo(seconds);
  } else if (!spare_->openAt(spare_cue_->url, seconds, true)) {
    static_cast<void>(spare_->open(spare_cue_->url));
    spare_->pause();
    spare_cue_->needsSeek = true;
  } else {
    spare_cue_->needsSeek = true;  // cleared below if the native route lands it
  }
  applySpareCue();
}

void EditorController::releaseSpare() {
  spare_cue_.reset();
  if (spare_ && !composite_ && (spare_->hasMedia() || spare_->loading())) spare_->stop();
}

void EditorController::applySpareCue() {
  if (!spare_cue_ || spare_ == nullptr || !spare_cue_->needsSeek)
    return;
  if (spare_->source() != spare_cue_->url || !spare_->hasMedia() || spare_->loading() || spare_->duration() <= 0.0)
    return;
  spare_cue_->needsSeek = false;
  // A native openAt landed on the frame paused; the compatibility route
  // ignored the start, so it seeks (no native start exists to race).
  if (!spare_->playingNatively())
    spare_->seekTo(ed::toSeconds(spare_cue_->source));
}

// The picture under `at`: the topmost video track's clip there (upper
// tracks cover lower ones, as on export).
std::optional<EditorController::Composite> EditorController::compositeAt(Ticks at) const {
  const ed::Timeline &t = project_.timeline();
  std::optional<std::size_t> first_video;
  for (std::size_t i = 0; i < t.tracks.size() && !first_video; ++i)
    if (t.tracks[i].kind == ed::TrackKind::Video)
      first_video = i;
  // The visible pictures at `at`, topmost first (one per track).
  std::array<const ed::Clip*, 2> layers{};
  std::size_t count = 0, top_track = 0;
  for (std::size_t i = t.tracks.size(); i-- > 0 && count < layers.size();) {
    if (t.tracks[i].kind != ed::TrackKind::Video || t.tracks[i].flags.hidden) continue;
    const ed::Clip* clip = t.tracks[i].clipAt(at);
    if (!clip || t.findMedia(clip->media)->isTitle()) continue;
    if (!count) top_track = i;
    layers[count++] = clip;
  }
  if (!count) return std::nullopt;
  // An upper-track picture at its keyframed placement, and whether it hides
  // everything beneath. A crop, rotation or flip-free transform can uncover
  // what is beneath (the export's rotate leaves transparent corners).
  struct Placed {
    std::int32_t opacity, pos_x, pos_y, scale;
    bool covers;
  };
  const auto placedAt = [&](const ed::Clip &clip) {
    const Ticks local = at - clip.start;
    const auto keyed = [&](ed::KeyParam param) { return std::int32_t(std::lround(ed::keyedAt(clip, param, local))); };
    Placed p{keyed(ed::KeyParam::Opacity), keyed(ed::KeyParam::PosX), keyed(ed::KeyParam::PosY),
             keyed(ed::KeyParam::Scale), false};
    p.covers = p.pos_x == 0 && p.pos_y == 0 && p.scale >= ed::kPlacementUnity && p.opacity == ed::kPlacementUnity &&
               !(clip.effects.transform() && (clip.effects.crop_l || clip.effects.crop_t || clip.effects.crop_r ||
                                              clip.effects.crop_b || clip.effects.rotation_cdeg));
    return p;
  };
  // A dissolve on the topmost picture's track: V1's, or an upper track's
  // whose pair both cover the frame (then it hides what is beneath, as on
  // export). KNOWN CEILING: an upper dissolve that is placed or translucent
  // previews as a cut at its edit (the two sessions are its two clips, and
  // nothing is left for the track beneath); the export dissolves it.
  const ed::Track &track = t.tracks[top_track];
  for (const ed::Transition &transition : track.transitions) {
    const auto ref = project_.findClip(transition.after);
    if (!ref || ref->index + 1 >= track.clips.size())
      continue;
    const ed::Clip &a = track.clips[ref->index];
    const ed::Clip &b = track.clips[ref->index + 1];
    const Ticks half = transition.duration / 2, cut = a.end();
    if (cut - half <= at && at < cut + half) {
      // (A title is drawn over the viewer, not played: no session for it.)
      if (t.findMedia(a.media)->isTitle() || t.findMedia(b.media)->isTitle() ||
          (top_track != first_video && !(placedAt(a).covers && placedAt(b).covers)))
        break;
      return Composite{a.id, b.id, double(at - (cut - half)) / double(transition.duration), true, cut + half};
    }
  }
  const ed::Clip &top = *layers[0];
  if (top_track != first_video) {
    // KNOWN CEILING: two layers. A third visible track's clip is not shown.
    const Placed p = placedAt(top);
    if (p.covers || count < 2)
      return std::nullopt;
    return Composite{layers[1]->id, top.id, double(p.opacity) / ed::kPlacementUnity, false, top.end(), p.pos_x,
                     p.pos_y, p.scale};
  }
  return std::nullopt;
}

const ed::Clip* EditorController::pictureAt(Ticks at) const {
  if (const auto spec = compositeAt(at))
    return project_.clip(spec->base);
  return videoClipAt(at);
}

ed::Ticks EditorController::pictureEnd(const ed::Clip &clip) const {
  const ed::Timeline &t = project_.timeline();
  if (const auto ref = project_.findClip(clip.id))
    if (const ed::Transition *transition = t.tracks[ref->track].transitionAfter(clip.id))
      return clip.end() + transition->duration / 2;
  return clip.end();
}

int EditorController::compositeTop() const {
  return composite_ && spare_ && project_.clip(composite_->top) ? int(spare_ == sessions_[1]) : -1;
}

QRectF EditorController::compositeRect() const {
  if (!composite_ || composite_->dissolve) return {};
  const auto* top = project_.clip(composite_->top);
  const auto& t = project_.timeline();
  const auto* media = top ? t.findMedia(top->media) : nullptr;
  if (!media) return {};
  const auto [w, h] = effectedSize(*top, *media);
  double rect[4]{};
  wam_place(t.width, t.height, w, h, composite_->scale, composite_->pos_x, composite_->pos_y, rect);
  return {rect[0] / t.width, rect[1] / t.height, rect[2] / t.width, rect[3] / t.height};
}

QVariantMap EditorController::composite() const {
  const int top = compositeTop();
  if (top < 0) return {{"active", false}};
  const auto rect = compositeRect();
  return {{"active", true}, {"top", top}, {"opacity", compositeOpacity()}, {"dissolve", composite_->dissolve},
          {"placed", !rect.isEmpty()}, {"x", rect.x()}, {"y", rect.y()},
          {"w", rect.isEmpty() ? 1. : rect.width()}, {"h", rect.isEmpty() ? 1. : rect.height()}};
}

void EditorController::cueSpare(const ed::Clip &clip, Ticks source, bool paused) {
  if (spare_ == nullptr)
    return;
  const ed::Media *media = project_.timeline().findMedia(clip.media);
  if (media == nullptr)
    return;
  const QUrl url = QUrl::fromLocalFile(fromUtf8(media->path));
  if (const double rate = previewRate(clip, shuttle_rate_); spare_->rate() != rate)
    spare_->setRate(rate);
  spare_cue_ = SpareCue{clip.id, source, url, false};
  const double seconds = ed::toSeconds(source);
  if (spare_->source() == url && spare_->hasMedia() && !spare_->loading()) {
    spare_->pause();
    spare_->seekTo(seconds);
    if (!paused)
      spare_->play();
  } else if (!spare_->openAt(url, seconds, paused)) {
    static_cast<void>(spare_->open(url));
    if (paused)
      spare_->pause();
    spare_cue_->needsSeek = true;
  } else {
    spare_cue_->needsSeek = true;  // cleared by applySpareCue if the native route lands it
  }
  applySpareCue();
}

// Both layers on screen: the top's session (spare_) plays -- it was usually
// pre-cued on this very frame -- raised over the base at its placement and
// opacity (QML reads `composite`).
void EditorController::showComposite(const Composite &spec, bool play) {
  if (spare_ == nullptr)
    return;
  const Ticks frame = project_.timeline().rate.frameTicks();
  const auto* top = project_.clip(spec.top);
  if (!top) return;
  const Ticks source = top->sourceAt(playhead_);
  const bool ready = spare_cue_ && spare_cue_->clip == spec.top && std::abs(spare_cue_->source - source) <= 2 * frame &&
                     !spare_cue_->needsSeek && spare_->hasMedia() && !spare_->loading();
  if (ready) {
    spare_cue_.reset();
    if (const double rate = previewRate(*top, shuttle_rate_); spare_->rate() != rate)
      spare_->setRate(rate);
    if (play)
      spare_->play();
  } else {
    cueSpare(*top, source, !play);
  }
  composite_ = spec;
  emit compositeChanged();
  emit placementChanged();
}

void EditorController::endComposite() {
  if (!composite_)
    return;
  composite_.reset();
  if (spare_ != nullptr)
    spare_->pause();
  emit compositeChanged();
  preCueNext();
}

// Titles are drawn over the viewer (titleOverlays), and hidden tracks
// show nothing, so neither takes the viewer.
const ed::Clip* EditorController::videoClipAt(Ticks at) const {
  const ed::Timeline &t = project_.timeline();
  for (std::size_t i = t.tracks.size(); i-- > 0;) {
    if (t.tracks[i].kind != ed::TrackKind::Video || t.tracks[i].flags.hidden)
      continue;
    if (const auto* clip = t.tracks[i].clipAt(at); clip && !t.findMedia(clip->media)->isTitle())
      return clip;
  }
  return nullptr;
}

// The earliest video clip starting at or after `at`, on any video track.
const ed::Clip* EditorController::videoClipAfter(Ticks at) const {
  const ed::Clip* best = nullptr;
  const ed::Timeline &t = project_.timeline();
  for (const ed::Track &track : t.tracks) {
    if (track.kind != ed::TrackKind::Video || track.flags.hidden)
      continue;
    auto it = std::lower_bound(track.clips.begin(), track.clips.end(), at,
                               [](const ed::Clip& c, Ticks t) { return c.start < t; });
    for (; it != track.clips.end() && (!best || it->start < best->start); ++it) {
      if (t.findMedia(it->media)->isTitle()) continue;
      best = &*it;
      break;
    }
  }
  return best;
}

void EditorController::cueViewer(const ed::Clip &clip, Ticks source_time, bool play) {
  PlayerController *player = ensureViewer();
  if (player == nullptr)
    return;
  const ed::Media *media = project_.timeline().findMedia(clip.media);
  if (media == nullptr)
    return;
  if (current_clip_ != clip.id) {
    requestArt(*media);
    current_clip_ = clip.id;
    emit placementChanged();
    emit previewPlayerChanged();  // effectsUnpreviewed
  }
  if (const double rate = previewRate(clip, shuttle_rate_); player->rate() != rate)
    player->setRate(rate);
  const QUrl source = QUrl::fromLocalFile(fromUtf8(media->path));
  if (player->source() != source || !player->hasMedia()) {
    // One request -- this file, this frame, paused or playing -- so nothing
    // races the open's own start (docs/EDITOR.md, "open/seek race").
    if (player->openAt(source, ed::toSeconds(source_time), !play)) {
      // Kept armed for the compatibility route, which does not apply an
      // open's start position; a native open lands on the frame itself.
      pending_cue_ = PendingCue{source, source_time, play, true};
      return;
    }
    pending_cue_ = PendingCue{source, source_time, play};
    static_cast<void>(player->open(source));
    if (!play)
      player->pause();
    return;
  }
  pending_cue_.reset();
  if (!play)
    player->pause();
  player->seekTo(ed::toSeconds(source_time));
  if (play)
    player->play();
}

void EditorController::applyPendingCue() {
  if (!pending_cue_ || preview_ == nullptr)
    return;
  PlayerController *player = preview_;
  if (player->source() != pending_cue_->source || player->duration() <= 0.0 || player->loading() ||
      !player->hasMedia())
    return;
  // A seek issued before a playing open has started replaces the start
  // instead of following it (PlayerWindow::applyPendingResume has the same
  // rule), so a playing cue waits for the transport to run.
  if (!pending_cue_->openedAt && pending_cue_->play && (!player->playing() || player->position() <= 0.0))
    return;
  const PendingCue cue = *pending_cue_;
  pending_cue_.reset();
  // A native openAt is never followed by a seek: its own (paused) start is
  // still being routed, and a commit seek now would race it (docs/EDITOR.md,
  // "open/seek race").
  if (cue.openedAt && player->playingNatively())
    return;
  if (!cue.play)
    player->pause();
  player->seekTo(ed::toSeconds(cue.seconds_ticks));
}

void EditorController::followViewer() {
  applyPendingCue();
  if (!playing_ || pending_cue_ || preview_ == nullptr || current_clip_ == 0)
    return;
  const auto ref = project_.findClip(current_clip_);
  if (!ref) {
    pause();
    return;
  }
  const auto& clip = project_.timeline().tracks[ref->track].clips[ref->index];
  const auto id = clip.id;
  const double position = preview_->position();
  const Ticks source = Ticks(std::llround(position * double(ed::kTicksPerSecond)));
  const Ticks stop = pictureEnd(clip);
  const Ticks frame = project_.timeline().rate.frameTicks();
  const Ticks last = clip.sourceAt(stop) - clip.toSource(frame + frame / 4);
  const Ticks at = std::clamp(clip.start + clip.toTimeline(source - clip.in), clip.start, stop);
  if (cut_pending_ && preview_->playing() && position >= cut_target_ + ed::toSeconds(frame) / 2) {
    cut_pending_ = false;
    emit cutMeasured(cut_swapped_, double(cut_clock_.nsecsElapsed()) / 1e6);
  }
  setPlayheadTicks(at, false);
  if (!composite_ && playhead_ >= next_precue_check_) preCueNext();
  if (loop_ && mark_in_ && mark_out_ && playhead_ >= *mark_out_) {
    restartLoop();
    return;
  }
  // Two layers: start, follow or end the composite over this picture.
  const auto spec = compositeAt(playhead_);
  if (spec && spec->base == id) {
    if (!composite_ || composite_->top != spec->top) {
      showComposite(*spec, true);
    } else {
      if (std::abs(spec->opacity - composite_->opacity) > 0.004 || spec->pos_x != composite_->pos_x ||
          spec->pos_y != composite_->pos_y || spec->scale != composite_->scale) {
        *composite_ = *spec;  // keyframes and dissolves move every frame
        emit compositeChanged();
      }
      // The top runs on its own clock; pull it back only on a real slip.
      if (const auto* top = project_.clip(spec->top); top && spare_ && spare_->hasMedia() && !spare_->loading() &&
          std::abs(spare_->position() - ed::toSeconds(top->sourceAt(playhead_))) > 0.12)
        spare_->seekTo(ed::toSeconds(top->sourceAt(playhead_)));
    }
  } else if (composite_ && !composite_->dissolve) {
    endComposite();  // the overlay ended (a dissolve ends by the cut below)
  }
  // An upper track's clip covering the frame takes the picture.
  if (const auto top = videoClipAt(playhead_);
      !spec && top && top->id != id && playhead_ < stop - project_.timeline().rate.frameTicks()) {
    cutTo(*top, top->sourceAt(playhead_));
    return;
  }
  // A position is a frame's start time, so the clip's last frame reports
  // out - 1 frame (and a source's last frame is where the player halts).
  // Once it is up, hold it for one frame, then cut to whatever follows.
  if (source < last || advance_pending_ == id)
    return;
  advance_pending_ = id;
  QTimer::singleShot(int(std::max<Ticks>(1, frame * 1000 / ed::kTicksPerSecond)), this, [this, id] {
    if (advance_pending_ != id)
      return;
    advance_pending_ = 0;
    if (playing_ && current_clip_ == id)
      advanceFrom(id);
  });
}

void EditorController::advanceFrom(std::uint32_t id) {
  const auto ref = project_.findClip(id);
  if (!ref) {
    pause();
    return;
  }
  const ed::Clip clip = project_.timeline().tracks[ref->track].clips[ref->index];
  const Ticks stop = pictureEnd(clip);
  setPlayheadTicks(stop, false);
  // Whatever picture is under the cut: a clip on this track or below.
  if (const auto under = pictureAt(stop)) {
    if (under->media == clip.media && under->in == clip.out && under->start == clip.end() && stop == clip.end()) {
      current_clip_ = under->id;  // a split: the source simply plays on
      preCueNext();
      return;
    }
    cutTo(*under, under->sourceAt(stop));
    return;
  }
  // No picture under the cut: a gap, or sound running past the last
  // picture -- wall-clock time until the next picture or the end.
  if (project_.timeline().duration() <= stop) {
    if (loop_)
      restartLoop();
    else
      pause();
    return;
  }
  preview_->pause();
  current_clip_ = 0;
  gap_origin_ = stop;
  gap_clock_.start();
  gap_timer_->start();
}

void EditorController::tickGap() {
  if (!playing_) {
    gap_timer_->stop();
    return;
  }
  const Ticks now = gap_origin_ + Ticks(gap_clock_.elapsed()) * (ed::kTicksPerSecond / 1000);
  const auto next = videoClipAfter(gap_origin_);
  if (next && now < next->start && next->start - now <= 3 * ed::kTicksPerSecond &&
      spare_ && (!spare_cue_ || spare_cue_->clip != next->id)) {
    if (const auto* target = pictureAt(next->start))
      cueSpare(*target, target->sourceAt(next->start), true);
  }
  if (next && now >= next->start) {
    gap_timer_->stop();
    setPlayheadTicks(next->start, false);
    const auto top = pictureAt(next->start);
    const ed::Clip &cue = top ? *top : *next;
    cutTo(cue, cue.in + (next->start - cue.start));
    return;
  }
  const Ticks end = loop_ && mark_in_ && mark_out_ ? *mark_out_ : project_.timeline().duration();
  if (now >= end) {
    gap_timer_->stop();
    setPlayheadTicks(end, false);
    if (loop_)
      restartLoop();
    else
      pause();
    return;
  }
  setPlayheadTicks(now, false);
}

// Loop playback: back to the In mark (or the start) and on.
void EditorController::restartLoop() {
  gap_timer_->stop();
  setPlayheadTicks(mark_in_ && mark_out_ ? *mark_in_ : 0, false);
  setPlaying(false);
  play();
}

void EditorController::setPlaying(bool playing) {
  if (playing_ == playing)
    return;
  playing_ = playing;
  emit playingChanged();
  if (playing)
    followAudio();
  else
    stopAudio();
}

bool EditorController::audible(std::size_t track) const {
  const auto &tracks = project_.timeline().tracks;
  if (track >= tracks.size())
    return false;
  bool any_solo = false;
  for (const ed::Track &t : tracks)
    any_solo |= t.flags.solo;
  return !tracks[track].flags.muted && (!any_solo || tracks[track].flags.solo);
}

double EditorController::soundGain(const ed::Clip &clip, std::size_t track) const {
  if (!audible(track))
    return 0.0;
  // Clamped into the clip: a dissolve plays a clip's handle beyond its ends,
  // at its gain (the export's acrossfade does the fading there).
  const Ticks at = std::clamp(playhead_, clip.start, clip.end() - 1);
  const auto gain = std::int32_t(std::lround(ed::keyedAt(clip, ed::KeyParam::Gain, at - clip.start)));
  return wam_clip_gain(ed::toSeconds(at - clip.start), ed::toSeconds(clip.duration()),
                       ed::toSeconds(clip.fade_in), ed::toSeconds(clip.fade_out), gain);
}

// Every audio track's clip under the playhead plays in its own player, the
// system mixing them with the program's sound: separate native audio
// sessions, no engine change. A lane follows the playhead (which the
// picture drives): opened at the right offset when its clip changes,
// re-seeked only on a real jump -- a preview, not a sample-accurate mix
// (export is). A sound clip linked to the picture on screen is heard
// through the picture's own session instead (same file, same frame: in
// sync by construction). Gain and fades are applied to each player's
// volume, by the Rust core's curve, at every playhead step.
void EditorController::followAudio() {
  const ed::Timeline &t = project_.timeline();
  std::array<std::pair<std::size_t, const ed::Clip*>, kAudioLanes> wanted{};
  std::size_t count = 0;
  for (std::size_t i = 0; i < t.tracks.size() && count < wanted.size(); ++i) {
    if (t.tracks[i].kind != ed::TrackKind::Audio || !audible(i)) continue;
    const auto* clip = t.tracks[i].clipAt(playhead_);
    if (clip && !(clip->link && clip->link == current_clip_)) wanted[count++] = {i, clip};
  }
  // Lanes are handed out in track order; a lane with nothing to play pauses.
  const double base = windows_.settings().initialVolume();
  for (std::size_t lane = 0; lane < std::max(count, lanes_.size()); ++lane) {
    if (lane >= count) {
      if (lanes_[lane].clip && lanes_[lane].player) lanes_[lane].player->stop();
      lanes_[lane].clip = 0;
      continue;
    }
    const auto &[track, active] = wanted[lane];
    const ed::Clip& clip = *active;
    const ed::Media *media = t.findMedia(clip.media);
    if (media == nullptr)
      continue;
    if (lane >= lanes_.size()) {
      if (!windows_.reservePreviewSession())
        break;
      auto *player = new PlayerController(this);
      player->bindSettings(windows_.settings(), false);
      lanes_.push_back(AudioLane{player, 0});
      emit audioPlayerChanged();  // QML attaches its video item, synchronously
    }
    AudioLane &l = lanes_[lane];
    PlayerController *player = l.player;
    player->setVolume(base * soundGain(clip, track));
    const double rate = previewRate(clip, shuttle_rate_);
    if (player->rate() != rate)
      player->setRate(rate);
    const Ticks source = clip.sourceAt(playhead_);
    if (l.clip != clip.id || l.revision != project_.revision()) {
      requestArt(*media);
      l.revision = project_.revision();
      const QUrl url = QUrl::fromLocalFile(fromUtf8(media->path));
      if (player->source() == url && player->hasMedia() && !player->loading() && l.clip != clip.id) {
        l.clip = clip.id;
        player->seekTo(ed::toSeconds(source));
        player->play();
        continue;
      }
      if (l.clip != clip.id || player->source() != url) {
        l.clip = clip.id;
        if (!player->openAt(url, ed::toSeconds(source), false)) {
          static_cast<void>(player->open(url));
          player->seekTo(ed::toSeconds(source));
        }
        continue;
      }
    }
    if (!player->hasMedia() || player->loading())
      continue;
    if (!player->playing())
      player->play();
    // KNOWN FLOOR (docs/EDITOR.md, "Audio preview sync"): a lane is a
    // separate native session on its own clock and output unit; it runs a
    // steady ~35-80 ms behind the picture (measured with editorsync), and
    // neither a start lead nor a rate servo holds it within a frame -- that
    // needs one clock for both (an engine change). Only a real jump is
    // corrected.
    if (std::abs(ed::toSeconds(source) - player->position()) > 0.15 * rate)
      player->seekTo(ed::toSeconds(source));
  }
  // A picture's own sound: its linked sound clip's (or, unlinked, its own)
  // gain and fades and track switches. A dissolve crossfades the two
  // sessions linearly, as the export's acrossfade does.
  const auto pictureGain = [this, &t](std::uint32_t id) {
    const auto ref = project_.findClip(id);
    if (!ref)
      return 0.0;
    const ed::Clip &picture = t.tracks[ref->track].clips[ref->index];
    if (picture.link == 0)
      return soundGain(picture, ref->track);
    const auto partner = project_.findClip(picture.link);
    return partner ? soundGain(t.tracks[partner->track].clips[partner->index], partner->track) : 0.0;
  };
  const double mix = composite_ && composite_->dissolve ? composite_->opacity : 0.0;
  if (preview_ != nullptr && current_clip_ != 0)
    preview_->setVolume(base * pictureGain(current_clip_) * (1.0 - mix));
  if (composite_ && spare_ != nullptr)
    spare_->setVolume(base * pictureGain(composite_->top) * (composite_->dissolve ? mix : 1.0));
}

void EditorController::stopAudio() {
  for (AudioLane &lane : lanes_) {
    if (lane.player && lane.clip) lane.player->stop();
    lane.clip = 0;
  }
}

void EditorController::play() {
  const Ticks end = project_.timeline().duration();
  if (end <= 0 || exporting())
    return;
  if (playhead_ >= end - project_.timeline().rate.frameTicks())
    setPlayheadTicks(0, false);
  shuttle_rate_ = 1.0;
  setPlaying(true);
  if (const auto clip = pictureAt(playhead_)) {
    cueViewer(*clip, clip->sourceAt(playhead_), true);
    if (const auto spec = compositeAt(playhead_))
      showComposite(*spec, true);
    else
      preCueNext();
    return;
  }
  if (preview_ != nullptr)
    preview_->pause();
  current_clip_ = 0;
  gap_origin_ = playhead_;
  gap_clock_.start();
  gap_timer_->start();
}

void EditorController::pause() {
  gap_timer_->stop();
  if (pending_cue_)
    pending_cue_->play = false;
  if (preview_ != nullptr && playing_)
    preview_->pause();
  if (composite_ && spare_ != nullptr)
    spare_->pause();
  setPlaying(false);
}

void EditorController::shuttle(int direction) {
  const Ticks frame = project_.timeline().rate.frameTicks();
  if (direction < 0) {
    stepFrames(-int(ed::kTicksPerSecond / frame));
    return;
  }
  if (direction == 0) {
    pause();
    shuttle_rate_ = 1.0;
    return;
  }
  if (!playing_) {
    play();
    return;
  }
  shuttle_rate_ = std::min(4.0, shuttle_rate_ * 2);
  if (preview_ != nullptr)
    if (const auto ref = project_.findClip(current_clip_))
      preview_->setRate(previewRate(project_.timeline().tracks[ref->track].clips[ref->index], shuttle_rate_));
}

void EditorController::togglePlay() {
  if (playing_)
    pause();
  else
    play();
}

void EditorController::setPlayhead(double seconds) {
  if (playing_)
    pause();
  setPlayheadTicks(ed::snapToFrame(seconds, project_.timeline().rate), true);
}

void EditorController::stepFrames(int frames) {
  if (playing_)
    pause();
  setPlayheadTicks(playhead_ + Ticks(frames) * project_.timeline().rate.frameTicks(), true);
}

void EditorController::jumpToEdit(int direction) {
  std::vector<Ticks> edits{0, project_.timeline().duration()};
  for (const ed::Track &track : project_.timeline().tracks)
    for (const ed::Clip &clip : track.clips) {
      edits.push_back(clip.start);
      edits.push_back(clip.end());
    }
  std::sort(edits.begin(), edits.end());
  Ticks target = playhead_;
  if (direction > 0) {
    const auto it = std::upper_bound(edits.begin(), edits.end(), playhead_);
    if (it != edits.end())
      target = *it;
  } else {
    const auto it = std::lower_bound(edits.begin(), edits.end(), playhead_);
    if (it != edits.begin())
      target = *std::prev(it);
  }
  if (playing_)
    pause();
  setPlayheadTicks(target, true);
}

void EditorController::setPlayheadTicks(Ticks ticks, bool seekViewer) {
  ticks = std::clamp<Ticks>(ticks, 0, project_.timeline().duration());
  if (ticks != playhead_) {
    playhead_ = ticks;
    emit playheadChanged();
    updateOverlays();
    // A keyed placement moves with the playhead.
    if (const auto ref = project_.findClip(current_clip_)) {
      const auto &keys = project_.timeline().tracks[ref->track].clips[ref->index].keys;
      if (!keys[std::size_t(ed::KeyParam::PosX)].empty() || !keys[std::size_t(ed::KeyParam::PosY)].empty() ||
          !keys[std::size_t(ed::KeyParam::Scale)].empty())
        emit placementChanged();
    }
  }
  if (playing_)
    followAudio();
  updateMeter();
  if (!seekViewer)
    return;
  if (const auto clip = pictureAt(playhead_))
    cueViewer(*clip, clip->sourceAt(playhead_), false);
  else if (preview_ && current_clip_) {
    current_clip_ = 0;
    pending_cue_.reset();
    preview_->stop();
    emit previewPlayerChanged();
    emit placementChanged();
  }
  // Paused on a composite: its top, paused on the same instant.
  if (const auto spec = compositeAt(playhead_)) {
    showComposite(*spec, false);
  } else {
    if (composite_) {
      composite_.reset();
      emit compositeChanged();
    }
    releaseSpare();
  }
}


// ---------------------------------------------------------------------------
// Clip properties
// ---------------------------------------------------------------------------

namespace {
ed::Ticks secondsToTicks(double seconds) {
  if (!std::isfinite(seconds) || seconds <= 0)
    return 0;
  return ed::Ticks(std::llround(std::min(seconds, 36000.0) * double(ed::kTicksPerSecond)));
}
std::int32_t unitToFixed(double value, double lo, double hi) {
  if (!std::isfinite(value))
    value = 0;
  return std::int32_t(std::lround(std::clamp(value, lo, hi) * ed::kPlacementUnity));
}
} // namespace

bool EditorController::setClipSound(int clipId, double gainDb, double fadeIn, double fadeOut) {
  if (!editable(std::uint32_t(clipId)) || !std::isfinite(gainDb))
    return false;
  const auto gain = std::int32_t(std::lround(std::clamp(gainDb, -60.0, 12.0) * 100));
  if (!project_.setClipSound(std::uint32_t(clipId), gain, secondsToTicks(fadeIn), secondsToTicks(fadeOut))) {
    setStatus(QStringLiteral("The fades are longer than the clip."));
    return false;
  }
  edited();
  return true;
}

bool EditorController::setClipSpeed(int clipId, double percent) {
  if (!editable(std::uint32_t(clipId)) || !std::isfinite(percent))
    return false;
  // On the engine's 1/64 grid (the preview plays exactly the export's speed).
  const auto speed = std::int32_t(std::lround(std::clamp(percent, 25.0, 400.0) / 100.0 * ed::kSpeedUnity));
  if (!project_.setClipSpeed(std::uint32_t(clipId), speed)) {
    setStatus(QStringLiteral("At that speed the clip would overlap the next one."));
    return false;
  }
  edited();
  if (!playing_)
    setPlayheadTicks(playhead_, true);
  return true;
}

bool EditorController::setClipPlacement(int clipId, double x, double y, double scale, double opacity) {
  if (!editable(std::uint32_t(clipId)))
    return false;
  if (!project_.setClipPlacement(std::uint32_t(clipId), unitToFixed(x, -1, 1), unitToFixed(y, -1, 1),
                                 unitToFixed(scale, 0.05, 4), unitToFixed(opacity, 0, 1))) {
    setStatus(QStringLiteral("Position, scale and opacity apply to clips on V2 and above."));
    return false;
  }
  edited();
  return true;
}

bool EditorController::setClipEffects(int clipId, const QVariantMap &map) {
  const auto ref = project_.findClip(std::uint32_t(clipId));
  if (!ref || !editable(std::uint32_t(clipId)))
    return false;
  ed::ClipEffects fx = project_.timeline().tracks[ref->track].clips[ref->index].effects;
  const auto number = [&map](const char *key, double scale, std::int32_t lo, std::int32_t hi, std::int32_t &field) {
    if (!map.contains(QLatin1String(key)))
      return;
    const double v = map.value(QLatin1String(key)).toDouble();
    if (std::isfinite(v))
      field = std::int32_t(std::lround(std::clamp(v * scale, double(lo), double(hi))));
  };
  number("exposure", 100, -400, 400, fx.exposure_cev);
  number("contrast", 1, 0, 200, fx.contrast);
  number("saturation", 1, 0, 200, fx.saturation);
  number("temperature", 1, -100, 100, fx.temperature);
  number("cropL", 100, 0, 4500, fx.crop_l);
  number("cropT", 100, 0, 4500, fx.crop_t);
  number("cropR", 100, 0, 4500, fx.crop_r);
  number("cropB", 100, 0, 4500, fx.crop_b);
  number("rotation", 100, -18000, 18000, fx.rotation_cdeg);
  if (map.contains(QStringLiteral("flipH")))
    fx.flip_h = map.value(QStringLiteral("flipH")).toBool();
  if (map.contains(QStringLiteral("flipV")))
    fx.flip_v = map.value(QStringLiteral("flipV")).toBool();
  if (!project_.setClipEffects(std::uint32_t(clipId), fx)) {
    setStatus(QStringLiteral("Effects apply to pictures only."));
    return false;
  }
  edited();
  return true;
}

namespace {
// The clip-relative key time for the playhead, snapped to a frame and kept
// on the clip.
ed::Ticks keyTime(const ed::Timeline &t, const ed::Clip &clip, ed::Ticks playhead) {
  const ed::Ticks frame = t.rate.frameTicks();
  const ed::Ticks local = std::clamp(playhead - clip.start, ed::Ticks{0}, clip.duration());
  return std::min(clip.duration(), (local + frame / 2) / frame * frame);
}
} // namespace

bool EditorController::toggleKeyframe(int clipId, const QString &param) {
  const KeyName *k = keyName(param);
  const auto ref = project_.findClip(std::uint32_t(clipId));
  if (k == nullptr || !ref || !editable(std::uint32_t(clipId)))
    return false;
  const ed::Clip clip = project_.timeline().tracks[ref->track].clips[ref->index];
  const Ticks at = keyTime(project_.timeline(), clip, playhead_);
  const bool removed = project_.removeKeyframe(clip.id, k->param, at);
  if (!removed &&
      !project_.setKeyframe(clip.id, k->param,
                            {at, std::int32_t(std::lround(ed::keyedAt(clip, k->param, at))), false})) {
    setStatus(QStringLiteral("Picture keyframes apply to clips on V2 and above."));
    return false;
  }
  edited();
  return true;
}

bool EditorController::setKeyframeEase(int clipId, const QString &param, double atSeconds, bool ease) {
  const KeyName *k = keyName(param);
  const auto ref = project_.findClip(std::uint32_t(clipId));
  if (k == nullptr || !ref || !editable(std::uint32_t(clipId)))
    return false;
  for (ed::Keyframe key : project_.timeline().tracks[ref->track].clips[ref->index].keys[std::size_t(k->param)])
    if (std::abs(ed::toSeconds(key.at) - atSeconds) < 1e-6) {
      key.ease = ease;
      if (!project_.setKeyframe(std::uint32_t(clipId), k->param, key))
        return false;
      edited();
      return true;
    }
  return false;
}

bool EditorController::moveKeyframe(int clipId, const QString &param, double fromSeconds, double toSeconds) {
  const KeyName *k = keyName(param);
  const auto ref = project_.findClip(std::uint32_t(clipId));
  if (k == nullptr || !ref || !editable(std::uint32_t(clipId)))
    return false;
  const ed::Clip &clip = project_.timeline().tracks[ref->track].clips[ref->index];
  for (const ed::Keyframe &key : clip.keys[std::size_t(k->param)])
    if (std::abs(ed::toSeconds(key.at) - fromSeconds) < 1e-6) {
      const Ticks to = keyTime(project_.timeline(), clip, clip.start + secondsToTicks(toSeconds));
      if (!project_.moveKeyframe(clip.id, k->param, key.at, to))
        return false;
      edited();
      return true;
    }
  return false;
}

bool EditorController::setKeyedValue(int clipId, const QString &param, double value) {
  const KeyName *k = keyName(param);
  const auto ref = project_.findClip(std::uint32_t(clipId));
  if (k == nullptr || !ref || !editable(std::uint32_t(clipId)) || !std::isfinite(value))
    return false;
  const ed::Clip &clip = project_.timeline().tracks[ref->track].clips[ref->index];
  const Ticks at = keyTime(project_.timeline(), clip, playhead_);
  bool ease = false;
  for (const ed::Keyframe &key : clip.keys[std::size_t(k->param)])
    if (key.at == at)
      ease = key.ease;
  if (!project_.setKeyframe(clip.id, k->param, {at, std::int32_t(std::lround(value / k->factor)), ease})) {
    setStatus(QStringLiteral("That value is out of range."));
    return false;
  }
  edited();
  return true;
}

double EditorController::keyedValue(int clipId, const QString &param) const {
  const KeyName *k = keyName(param);
  const auto ref = project_.findClip(std::uint32_t(clipId));
  if (k == nullptr || !ref)
    return 0;
  const ed::Clip &clip = project_.timeline().tracks[ref->track].clips[ref->index];
  return ed::keyedAt(clip, k->param, std::clamp(playhead_ - clip.start, Ticks{0}, clip.duration())) * k->factor;
}

bool EditorController::hasKeyAtPlayhead(int clipId, const QString &param) const {
  const KeyName *k = keyName(param);
  const auto ref = project_.findClip(std::uint32_t(clipId));
  if (k == nullptr || !ref)
    return false;
  const ed::Clip &clip = project_.timeline().tracks[ref->track].clips[ref->index];
  const Ticks at = keyTime(project_.timeline(), clip, playhead_);
  for (const ed::Keyframe &key : clip.keys[std::size_t(k->param)])
    if (key.at == at)
      return true;
  return false;
}

bool EditorController::slipClip(int clipId, double deltaSeconds) {
  if (!editable(std::uint32_t(clipId)))
    return false;
  const Ticks d = ed::snapToFrame(deltaSeconds, project_.timeline().rate);
  if (d == 0 || !project_.slip(std::uint32_t(clipId), d)) {
    setStatus(QStringLiteral("The source has no more media that way."));
    return false;
  }
  edited();
  setPlayheadTicks(playhead_, !playing_);
  return true;
}

bool EditorController::slideClip(int clipId, double deltaSeconds) {
  if (!editable(std::uint32_t(clipId)))
    return false;
  const Ticks d = ed::snapToFrame(deltaSeconds, project_.timeline().rate);
  if (d == 0 || !project_.slide(std::uint32_t(clipId), d)) {
    setStatus(QStringLiteral("A neighbour has no more media to give."));
    return false;
  }
  edited();
  return true;
}

bool EditorController::rollEdit(int leftClipId, double deltaSeconds) {
  if (!editable(std::uint32_t(leftClipId)))
    return false;
  const Ticks d = ed::snapToFrame(deltaSeconds, project_.timeline().rate);
  if (d == 0 || !project_.roll(std::uint32_t(leftClipId), d)) {
    setStatus(QStringLiteral("Rolling needs two touching clips with media to spare."));
    return false;
  }
  edited();
  return true;
}

bool EditorController::rippleTrim(int clipId, bool head, double deltaSeconds) {
  if (!editable(std::uint32_t(clipId)))
    return false;
  const Ticks d = ed::snapToFrame(deltaSeconds, project_.timeline().rate);
  const bool ok = d != 0 && (head ? project_.rippleTrimStart(std::uint32_t(clipId), d)
                                  : project_.rippleTrimEnd(std::uint32_t(clipId), d));
  if (!ok)
    return false;
  edited();
  return true;
}

bool EditorController::toggleMarker(bool onClip) {
  const ed::Timeline &t = project_.timeline();
  const Ticks at = ed::snapToFrame(ed::toSeconds(playhead_), t.rate);
  if (onClip) {
    const auto ref = project_.findClip(selected_);
    if (!ref)
      return false;
    const ed::Clip &clip = t.tracks[ref->track].clips[ref->index];
    if (at < clip.start || at > clip.end())
      return false;
    const bool ok = project_.removeClipMarker(clip.id, at - clip.start) ||
                    project_.setClipMarker(clip.id, {at - clip.start, 3, std::string()});
    if (ok)
      edited();
    return ok;
  }
  const bool ok = project_.removeMarker(at) ||
                  project_.setMarker({at, 0, "Marker " + std::to_string(t.markers.size() + 1)});
  if (ok)
    edited();
  return ok;
}

bool EditorController::setMarker(double atSeconds, int colour, const QString &name) {
  const bool ok = project_.setMarker({ed::snapToFrame(atSeconds, project_.timeline().rate),
                                      std::uint8_t(std::clamp(colour, 0, 7)), name.left(256).toStdString()});
  if (ok)
    edited();
  return ok;
}

bool EditorController::removeMarker(double atSeconds) {
  const bool ok = project_.removeMarker(ed::snapToFrame(atSeconds, project_.timeline().rate));
  if (ok)
    edited();
  return ok;
}

QVariantList EditorController::markers() const {
  const ed::Timeline &t = project_.timeline();
  std::vector<std::pair<Ticks, QVariantMap>> all;
  for (const ed::Marker &m : t.markers)
    all.push_back({m.at, QVariantMap{{QStringLiteral("at"), ed::toSeconds(m.at)}, {QStringLiteral("colour"), int(m.colour)},
                                     {QStringLiteral("name"), fromUtf8(m.name)}, {QStringLiteral("clip"), 0}}});
  for (const ed::Track &track : t.tracks)
    for (const ed::Clip &clip : track.clips)
      for (const ed::Marker &m : clip.markers)
        all.push_back({clip.start + m.at,
                       QVariantMap{{QStringLiteral("at"), ed::toSeconds(clip.start + m.at)},
                                   {QStringLiteral("colour"), int(m.colour)},
                                   {QStringLiteral("name"), m.name.empty() ? displayName(*t.findMedia(clip.media))
                                                                           : fromUtf8(m.name)},
                                   {QStringLiteral("clip"), int(clip.id)}}});
  std::stable_sort(all.begin(), all.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
  QVariantList out;
  for (auto &[at, map] : all)
    out.append(map);
  return out;
}

void EditorController::goToMarker(int direction) {
  std::optional<Ticks> target;
  for (const QVariant &m : markers()) {
    const Ticks at = ed::snapToFrame(m.toMap().value(QStringLiteral("at")).toDouble(), project_.timeline().rate);
    if (direction > 0 && at > playhead_ && (!target || at < *target))
      target = at;
    if (direction < 0 && at < playhead_ && (!target || at > *target))
      target = at;
  }
  if (!target)
    return;
  if (playing_)
    pause();
  setPlayheadTicks(*target, true);
}

bool EditorController::setClipLabel(int clipId, int label) {
  if (!editable(std::uint32_t(clipId)) || !project_.setClipLabel(std::uint32_t(clipId), std::uint8_t(std::clamp(label, 0, 7))))
    return false;
  edited();
  return true;
}

bool EditorController::removeTrack(int track) {
  if (track < 0 || !trackEditable(std::size_t(track)) || !project_.removeTrack(std::size_t(track))) {
    setStatus(QStringLiteral("The last track of a kind stays."));
    return false;
  }
  edited();
  return true;
}

bool EditorController::moveTrack(int from, int to) {
  if (from < 0 || to < 0 || !project_.moveTrack(std::size_t(from), std::size_t(to))) {
    setStatus(QStringLiteral("That track cannot move there."));
    return false;
  }
  edited();
  return true;
}

void EditorController::setTarget(int track) {
  const auto &tracks = project_.timeline().tracks;
  if (track < 0 || std::size_t(track) >= tracks.size())
    return;
  int &target = tracks[std::size_t(track)].kind == ed::TrackKind::Video ? target_video_ : target_audio_;
  if (target == track)
    return;
  target = track;
  emit targetsChanged();
}

void EditorController::importAndPlace(const QList<QUrl> &files, int track, double seconds) {
  Ticks at = ed::snapToFrame(seconds, project_.timeline().rate);
  for (const QUrl &file : files) {
    if (!file.isLocalFile())
      continue;
    const QString path = QFileInfo(file.toLocalFile()).absoluteFilePath();
    // Already in the bin: placed at once; otherwise once its probe lands.
    const std::string utf8 = path.toUtf8().toStdString();
    bool known = false;
    for (const ed::Media &m : project_.timeline().media)
      if (m.path == utf8) {
        known = true;
        dropMedia(int(m.id), track, ed::toSeconds(at));
        at += m.duration;
      }
    if (!known) {
      pending_places_.insert(path, {track, at});
      importMedia(file, false);
    }
  }
}

QVariantList EditorController::layerEffects() const {
  const ed::Timeline &t = project_.timeline();
  QVariantList out;
  for (PlayerController *session : sessions_) {
    std::uint32_t id = 0;
    if (session != nullptr && session == preview_)
      id = current_clip_;
    else if (session != nullptr && session == spare_ && composite_)
      id = composite_->top;
    const auto ref = project_.findClip(id);
    if (!ref) {
      out.append(QVariantMap{});
      continue;
    }
    const ed::Clip &clip = t.tracks[ref->track].clips[ref->index];
    const ed::Media *m = t.findMedia(clip.media);
    const ed::ClipEffects &fx = clip.effects;
    if (!fx.any() || m == nullptr) {
      out.append(QVariantMap{});
      continue;
    }
    out.append(QVariantMap{{QStringLiteral("srcW"), m->width}, {QStringLiteral("srcH"), m->height},
                           {QStringLiteral("exposure"), fx.exposure_cev}, {QStringLiteral("contrast"), fx.contrast},
                           {QStringLiteral("saturation"), fx.saturation}, {QStringLiteral("temperature"), fx.temperature},
                           {QStringLiteral("crop"), QVariantList{fx.crop_l, fx.crop_t, fx.crop_r, fx.crop_b}},
                           {QStringLiteral("rotation"), fx.rotation_cdeg}, {QStringLiteral("flipH"), fx.flip_h},
                           {QStringLiteral("flipV"), fx.flip_v}});
  }
  return out;
}

bool EditorController::linkSelection() {
  const ed::Timeline &t = project_.timeline();
  std::uint32_t video = 0, audio = 0;
  for (const std::uint32_t id : selection_)
    if (const auto ref = project_.findClip(id))
      (t.tracks[ref->track].kind == ed::TrackKind::Video ? video : audio) = id;
  if (video == 0 || audio == 0 || !project_.link(video, audio)) {
    setStatus(QStringLiteral("Select one picture and one sound clip of the same source, lined up, to link."));
    return false;
  }
  edited();
  return true;
}

bool EditorController::unlinkSelection() {
  bool any = false;
  for (const std::uint32_t id : std::vector<std::uint32_t>(selection_))
    any |= project_.unlink(id);
  if (any)
    edited();
  return any;
}

bool EditorController::addTitle() {
  ed::Title look;
  look.text = "Title";
  look.size = std::max(24, project_.timeline().height / 12);
  const auto media = project_.addTitle(look, 0);
  if (!media)
    return false;
  // On the top video track, or a new one when V1 is the only one (a title
  // usually lies over a picture).
  const auto topVideo = [this]() -> std::optional<std::size_t> {
    const auto &tracks = project_.timeline().tracks;
    std::optional<std::size_t> top, count;
    std::size_t n = 0;
    for (std::size_t i = 0; i < tracks.size(); ++i)
      if (tracks[i].kind == ed::TrackKind::Video) {
        top = i;
        ++n;
      }
    count = n;
    return *count >= 2 ? top : std::nullopt;
  };
  std::size_t steps = 1;
  auto track = topVideo();
  if (!track && project_.addTrack(ed::TrackKind::Video)) {
    ++steps;
    track = topVideo();
  }
  const Ticks length = 3 * ed::kTicksPerSecond;
  std::optional<std::uint32_t> clip;
  if (track)
    clip = project_.overwriteClip(*track, *media, 0, length, playhead_);
  if (clip) {
    const Ticks fade = ed::snapToFrame(0.5, project_.timeline().rate);
    project_.setClipSound(*clip, 0, fade, fade);
    steps += 2;
    selection_.assign(1, *clip);
    selected_ = *clip;
    emit selectionChanged();
  emit selectionInfoChanged();
  }
  project_.squash(steps);
  edited();
  return clip.has_value();
}

bool EditorController::setTitle(int mediaId, const QVariantMap &look) {
  const ed::Media *m = project_.timeline().findMedia(std::uint32_t(mediaId));
  if (m == nullptr || !m->title)
    return false;
  ed::Title t = *m->title;
  if (look.contains(QStringLiteral("text")))
    t.text = look.value(QStringLiteral("text")).toString().left(2000).toStdString();
  if (look.contains(QStringLiteral("font")))
    t.font = look.value(QStringLiteral("font")).toString().left(200).toStdString();
  if (look.contains(QStringLiteral("size")))
    t.size = std::clamp(look.value(QStringLiteral("size")).toInt(), 8, 1000);
  if (look.contains(QStringLiteral("color"))) {
    const QColor c(look.value(QStringLiteral("color")).toString());
    if (c.isValid())
      t.rgba = (std::uint32_t(c.red()) << 24) | (std::uint32_t(c.green()) << 16) | (std::uint32_t(c.blue()) << 8) |
               std::uint32_t(c.alpha());
  }
  if (look.contains(QStringLiteral("align")))
    t.align = ed::TitleAlign(std::clamp(look.value(QStringLiteral("align")).toInt(), 0, 2));
  if (look.contains(QStringLiteral("place")))
    t.place = ed::TitlePlace(std::clamp(look.value(QStringLiteral("place")).toInt(), 0, 2));
  if (!project_.setTitle(std::uint32_t(mediaId), std::move(t)))
    return false;
  edited();
  return true;
}

QStringList EditorController::fontFamilies() const { return QFontDatabase::families(); }

// A title as the export sees it: drawn once, here, by Qt into a transparent
// PNG at the output size, which the export loops as a still and the preview
// shows over the viewer -- one bitmap, so the two are identical (ffmpeg's
// drawtext would rasterise with FreeType and its own font lookup, which can
// never match Qt's shaping and font fallback, and our LGPL FFmpeg is built
// without it). Text is laid out inside the title-safe area (the frame's
// central 80%), with a soft shadow so it reads over any picture.
QString EditorController::titleImage(const ed::Media &media) {
  if (!media.title)
    return {};
  const ed::Timeline &t = project_.timeline();
  const ed::Title &look = *media.title;
  QCryptographicHash hash(QCryptographicHash::Sha1);
  hash.addData(QByteArray::fromStdString(look.text + '\x1f' + look.font));
  hash.addData(QByteArray::number(look.size) + ':' + QByteArray::number(look.rgba) + ':' +
               QByteArray::number(int(look.align)) + ':' + QByteArray::number(int(look.place)) + ':' +
               QByteArray::number(t.width) + 'x' + QByteArray::number(t.height) + ":v1");
  const QString dir = autosaveDirectory() + QStringLiteral("/../Editor Titles");
  QDir().mkpath(dir);
  const QString path = QDir::cleanPath(dir + QStringLiteral("/") + QString::fromLatin1(hash.result().toHex()) +
                                       QStringLiteral(".png"));
  if (QFileInfo::exists(path))
    return path;
  QImage image(t.width, t.height, QImage::Format_ARGB32_Premultiplied);
  image.fill(Qt::transparent);
  {
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setRenderHint(QPainter::TextAntialiasing);
    QFont font = look.font.empty() ? QFontDatabase::systemFont(QFontDatabase::TitleFont)
                                   : QFont(QString::fromStdString(look.font));
    font.setPixelSize(look.size);
    font.setWeight(QFont::DemiBold);
    painter.setFont(font);
    const QRectF safe(t.width * 0.1, t.height * 0.1, t.width * 0.8, t.height * 0.8);
    const int horizontal = look.align == ed::TitleAlign::Left    ? Qt::AlignLeft
                           : look.align == ed::TitleAlign::Right ? Qt::AlignRight
                                                                 : Qt::AlignHCenter;
    const int vertical = look.place == ed::TitlePlace::Top      ? Qt::AlignTop
                         : look.place == ed::TitlePlace::Middle ? Qt::AlignVCenter
                                                                : Qt::AlignBottom;
    const QString text = QString::fromStdString(look.text);
    const int flags = horizontal | vertical | Qt::TextWordWrap;
    const qreal shadow = std::max(1.0, look.size / 24.0);
    painter.setPen(QColor(0, 0, 0, 150));
    painter.drawText(safe.translated(shadow, shadow), flags, text);
    painter.setPen(QColor(int(look.rgba >> 24), int((look.rgba >> 16) & 0xff), int((look.rgba >> 8) & 0xff),
                          int(look.rgba & 0xff)));
    painter.drawText(safe, flags, text);
  }
  QSaveFile out(path);
  if (!out.open(QIODevice::WriteOnly) || !image.save(&out, "PNG") || !out.commit())
    return {};
  return path;
}

double EditorController::titleOpacity(int clipId, double seconds) const {
  const auto* clip = project_.clip(std::uint32_t(clipId));
  if (!clip) return 0;
  return wam_clip_gain(seconds - ed::toSeconds(clip->start), ed::toSeconds(clip->duration()),
                       ed::toSeconds(clip->fade_in), ed::toSeconds(clip->fade_out), 0);
}

void EditorController::updateOverlays() {
  const auto& t = project_.timeline();
  decltype(title_ids_) ids{};
  std::size_t count = 0;
  for (const auto& track : t.tracks) {
    if (track.kind != ed::TrackKind::Video || track.flags.hidden) continue;
    const auto* clip = track.clipAt(playhead_);
    const auto* media = clip ? t.findMedia(clip->media) : nullptr;
    if (media && media->isTitle()) ids[count++] = clip->id;
  }
  if (title_revision_ == project_.revision() && ids == title_ids_) return;
  title_revision_ = project_.revision();
  title_ids_ = ids;
  QVariantList overlays;
  for (std::size_t i = 0; i < count; ++i) {
    const auto* clip = project_.clip(ids[i]);
    const QString path = titleImage(*t.findMedia(clip->media));
    if (!path.isEmpty()) overlays.append(QVariantMap{{"id", int(clip->id)}, {"source", QUrl::fromLocalFile(path)}});
  }
  if (overlays != title_overlays_) {
    title_overlays_ = std::move(overlays);
    emit overlayChanged();
  }
}

// From the cached 100-per-second peaks of every clip heard at the playhead,
// each at its gain and fades, summed as amplitudes (a ceiling for the real
// mix, which can only be quieter where sources cancel). Instant attack and
// a 20 dB/s fall, by the Rust core.
void EditorController::updateMeter() {
  double input = -90.0;
  if (playing_) {
    const ed::Timeline &t = project_.timeline();
    double amplitude = 0.0;
    for (std::size_t i = 0; i < t.tracks.size(); ++i)
      if (const auto* active = t.tracks[i].clipAt(playhead_)) {
        const auto& clip = *active;
        const bool video = t.tracks[i].kind == ed::TrackKind::Video;
        if (video && clip.link != 0)
          continue;  // heard through its linked sound clip
        const QByteArray *peaks = art_->peaks(clip.media);
        if (peaks == nullptr || peaks->isEmpty())
          continue;
        const std::int64_t at =
            clip.sourceAt(playhead_) * EditorMediaArt::kPeaksPerSecond / ed::kTicksPerSecond;
        const std::int64_t count = std::int64_t(peaks->size() / 2);
        const std::int64_t from = std::clamp<std::int64_t>(at - 2, 0, count);
        const std::int64_t to = std::clamp<std::int64_t>(at + 3, 0, count);
        if (to <= from)
          continue;
        const double db = wam_peak_dbfs(reinterpret_cast<const std::uint8_t*>(peaks->constData()) + from * 2, std::size_t(to - from), soundGain(clip, i));
        if (db > -90.0)
          amplitude += std::pow(10.0, db / 20.0);
      }
    if (amplitude > 0)
      input = std::max(-90.0, 20.0 * std::log10(amplitude));
  }
  const double dt = meter_clock_.isValid() ? double(meter_clock_.restart()) / 1000.0 : 0.0;
  if (!meter_clock_.isValid())
    meter_clock_.start();
  const double shown = playing_ ? wam_meter_step(meter_db_, input, dt, 20.0) : -90.0;
  if (std::abs(shown - meter_db_) < 0.05)
    return;
  meter_db_ = shown;
  emit meterChanged();
}

// ---------------------------------------------------------------------------
// Robustness: relink, collect, autosave
// ---------------------------------------------------------------------------

void EditorController::relinkMedia(int mediaId, const QUrl &file) {
  const ed::Media *m = project_.timeline().findMedia(std::uint32_t(mediaId));
  if (m == nullptr || m->isTitle() || !file.isLocalFile())
    return;
  const QString path = QFileInfo(file.toLocalFile()).absoluteFilePath();
  QString error;
  const auto ffprobe = resolveTool("FFprobe", "ffprobe", &error);
  if (ffprobe.empty()) {
    setStatus(error);
    return;
  }
  const ed::Media before = *m;
  QPointer<EditorController> self(this);
  enqueueProbe(ed::buildStreamProbe(ffprobe, filesystemPath(path)), 4 << 20,
           [self, before, path](std::optional<QByteArray> output) {
    if (!self)
      return;
    std::optional<ed::SourceFacts> facts;
    if (output)
      facts = ed::parseStreamProbe(std::string_view(output->constData(), size_t(output->size())));
    const QString name = QFileInfo(path).fileName();
    // The same kinds of stream, and long enough for every clip using it.
    if (!facts || facts->has_video != before.has_video || facts->has_audio != before.has_audio ||
        !self->project_.relinkMedia(before.id, path.toUtf8().toStdString(), facts->duration)) {
      self->setStatus(QStringLiteral("%1 cannot stand in for %2: it lacks a stream or is too short.")
                          .arg(name, displayName(before)));
      emit self->importFinished(path, false);
      return;
    }
    self->facts_[before.id] = *facts;
    if (const ed::Media *m = self->project_.timeline().findMedia(before.id))
      self->requestArt(*m);
    if (facts->has_video)
      self->probeKeyframes(before.id, path);
    self->edited();
    self->setStatus(QStringLiteral("Relinked %1.").arg(name));
    emit self->importFinished(path, true);
  });
}

void EditorController::collectFiles(const QUrl &folder) {
  if (!folder.isLocalFile())
    return;
  const QDir target(folder.toLocalFile());
  if (!target.exists() && !QDir().mkpath(target.absolutePath())) {
    setStatus(QStringLiteral("Could not create that folder."));
    return;
  }
  // KNOWN CEILING: copies on this thread; fine for a hand-cut project's
  // handful of sources, a progress sheet would want a worker for large ones.
  int copied = 0;
  for (const ed::Media &m : std::vector<ed::Media>(project_.timeline().media)) {
    if (m.isTitle())
      continue;
    const QFileInfo source(fromUtf8(m.path));
    if (!source.isFile())
      continue;
    QString name = source.fileName();
    for (int n = 2; QFileInfo::exists(target.filePath(name)) &&
                    QFileInfo(target.filePath(name)).canonicalFilePath() != source.canonicalFilePath();
         ++n)
      name = QStringLiteral("%1 %2.%3").arg(source.completeBaseName()).arg(n).arg(source.suffix());
    const QString destination = target.filePath(name);
    if (QFileInfo(destination).canonicalFilePath() != source.canonicalFilePath() &&
        !QFile::copy(source.absoluteFilePath(), destination)) {
      setStatus(QStringLiteral("Could not copy %1.").arg(source.fileName()));
      return;
    }
    if (project_.relinkMedia(m.id, QFileInfo(destination).absoluteFilePath().toUtf8().toStdString(), m.duration))
      ++copied;
  }
  if (copied > 1)
    project_.squash(std::size_t(copied));
  edited();
  setStatus(QStringLiteral("Collected %1 source file(s) into %2.").arg(copied).arg(target.dirName()));
}

namespace {
// "; not carried: a; b" for the status line, or nothing.
QString droppedSuffix(const ed::Dropped &dropped) {
  QStringList lines;
  for (const std::string &line : dropped)
    lines.append(QString::fromStdString(line));
  return lines.isEmpty() ? QString() : QStringLiteral("; not carried: ") + lines.join(QStringLiteral("; "));
}
}  // namespace

bool EditorController::exportInterchange(const QUrl &file) {
  if (!file.isLocalFile())
    return false;
  const QString path = file.toLocalFile();
  const bool xml = path.endsWith(QLatin1String(".fcpxml"), Qt::CaseInsensitive);
  ed::Dropped dropped;
  const std::string text = xml ? ed::toFcpxml(project_.timeline(), projectName().toStdString(), &dropped)
                               : ed::toEdl(project_.timeline(), projectName().toStdString(), &dropped);
  QSaveFile out(path);
  if (!out.open(QIODevice::WriteOnly) || out.write(text.data(), qint64(text.size())) != qint64(text.size()) ||
      !out.commit()) {
    setStatus(QStringLiteral("Could not write %1.").arg(QFileInfo(path).fileName()));
    return false;
  }
  setStatus(QStringLiteral("Wrote %1%2.").arg(QFileInfo(path).fileName(), droppedSuffix(dropped)));
  return true;
}

bool EditorController::importInterchange(const QUrl &file) {
  QFile in(file.toLocalFile());
  if (!file.isLocalFile() || !in.open(QIODevice::ReadOnly) || in.size() > (16 << 20)) {
    setStatus(QStringLiteral("Could not read that file."));
    return false;
  }
  const QByteArray bytes = in.readAll();
  const std::string_view text(bytes.constData(), std::size_t(bytes.size()));
  std::string error;
  ed::Dropped dropped;
  const bool xml = file.toLocalFile().endsWith(QLatin1String(".fcpxml"), Qt::CaseInsensitive) ||
                   text.find("<fcpxml") != std::string_view::npos;
  const auto timeline = xml ? ed::fromFcpxml(text, project_.timeline(), &dropped, &error)
                            : ed::fromEdl(text, project_.timeline(), project_.timeline().rate, &dropped, &error);
  if (!timeline) {
    setStatus(QStringLiteral("That edit list could not be used (%1).").arg(fromUtf8(error)));
    return false;
  }
  pause();
  project_.reset(std::move(*timeline));
  saved_ = ed::emptyTimeline();  // unsaved until saved
  edited();
  reprobeSources();
  interchange_dropped_.clear();
  for (const std::string &line : dropped)
    interchange_dropped_.append(QString::fromStdString(line));
  // Always notified, so the window shows the list after every import that
  // left something out, even the same list twice.
  emit interchangeDroppedChanged();
  setStatus(QStringLiteral("Imported %1%2.").arg(file.fileName(), droppedSuffix(dropped)));
  return true;
}

bool EditorController::archiveProject(const QUrl &folder) {
  if (!folder.isLocalFile())
    return false;
  collectFiles(folder);
  const QString name = (project_path_.isEmpty() ? QStringLiteral("Untitled") : projectName()) + QStringLiteral(".wamedit");
  return saveProjectAs(QUrl::fromLocalFile(QDir(folder.toLocalFile()).filePath(name)));
}

QString EditorController::autosaveDirectory() {
#if defined(Q_OS_MACOS)
  return QDir::homePath() + QStringLiteral("/Library/Application Support/WAM/Editor Autosave");
#else
  return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/Editor Autosave");
#endif
}

void EditorController::autosave() {
  if (project_.revision() == autosaved_revision_ || !dirty() || recovery_available_)
    return;
  const QString dir = autosaveDirectory();
  QDir().mkpath(dir);
  QSaveFile out(dir + QStringLiteral("/autosave.wamedit"));
  const std::string text = ed::serialize(project_.timeline());
  if (!out.open(QIODevice::WriteOnly) || out.write(text.data(), qint64(text.size())) != qint64(text.size()) ||
      !out.commit()) {
    autosave_timer_->start();  // Retry a transient write failure.
    return;
  }
  QSaveFile origin(dir + QStringLiteral("/autosave.origin"));
  if (origin.open(QIODevice::WriteOnly)) {
    origin.write(project_path_.toUtf8());
    origin.commit();
  }
  autosaved_revision_ = project_.revision();
}

void EditorController::clearAutosave() {
  autosave_timer_->stop();
  QFile::remove(autosaveDirectory() + QStringLiteral("/autosave.wamedit"));
  QFile::remove(autosaveDirectory() + QStringLiteral("/autosave.origin"));
  autosaved_revision_ = project_.revision();
}

void EditorController::recoverAutosave() {
  const QString dir = autosaveDirectory();
  QFile in(dir + QStringLiteral("/autosave.wamedit"));
  if (!in.open(QIODevice::ReadOnly)) {
    discardAutosave();
    return;
  }
  const QByteArray bytes = in.read(qint64(ed::kMaximumProjectBytes) + 1);
  std::string error;
  auto timeline = ed::parse(std::string_view(bytes.constData(), size_t(bytes.size())), &error);
  QFile origin(dir + QStringLiteral("/autosave.origin"));
  const QString path = origin.open(QIODevice::ReadOnly) ? QString::fromUtf8(origin.readAll()) : QString();
  recovery_available_ = false;
  emit recoveryChanged();
  if (!timeline) {
    setStatus(QStringLiteral("The autosave could not be read (%1).").arg(fromUtf8(error)));
    clearAutosave();
    return;
  }
  newProject();
  project_.reset(std::move(*timeline));
  // Unsaved until saved: the recovered edits are not in any project file.
  saved_ = ed::emptyTimeline();
  project_path_ = path;
  edited();
  reprobeSources();
  setStatus(QStringLiteral("Recovered unsaved changes. Save to keep them."));
}

void EditorController::discardAutosave() {
  recovery_available_ = false;
  emit recoveryChanged();
  clearAutosave();
}

int EditorController::clipAt(int track, double seconds, double tolerance) const {
  const auto &tracks = project_.timeline().tracks;
  if (track < 0 || std::size_t(track) >= tracks.size() || !std::isfinite(seconds) || !std::isfinite(tolerance))
    return 0;
  const auto &clips = tracks[std::size_t(track)].clips;
  const Ticks at = Ticks(std::llround(seconds * double(ed::kTicksPerSecond)));
  const Ticks slack = Ticks(std::llround(std::clamp(tolerance, 0.0, 3600.0) * double(ed::kTicksPerSecond)));
  // Clips are sorted and disjoint: the first ending after `at` is under it
  // or the nearest one after; the one before it the nearest before.
  const auto it = std::upper_bound(clips.begin(), clips.end(), at,
                                   [](Ticks t, const ed::Clip &c) { return t < c.end(); });
  if (it != clips.end() && it->start <= at)
    return int(it->id);
  const Ticks after = it != clips.end() ? it->start - at : kMaximumSlack;
  const Ticks before = it != clips.begin() ? at - std::prev(it)->end() : kMaximumSlack;
  if (std::min(after, before) > slack)
    return 0;
  return int(after <= before ? it->id : std::prev(it)->id);
}

QVariantList EditorController::selectedBlocks(int track, double from, double to) const {
  QVariantList blocks;
  for (const auto id : selection_) {
    const auto ref = project_.findClip(id);
    if (!ref || int(ref->track) != track) continue;
    const auto& c = project_.timeline().tracks[ref->track].clips[ref->index];
    if (ed::toSeconds(c.end()) >= from && ed::toSeconds(c.start) <= to)
      blocks << ed::toSeconds(c.start) << ed::toSeconds(c.duration());
  }
  return blocks;
}

QVariantList EditorController::clipSpan(int clipId) const {
  const auto ref = project_.findClip(std::uint32_t(clipId));
  if (!ref)
    return {};
  const ed::Clip &c = project_.timeline().tracks[ref->track].clips[ref->index];
  return {ed::toSeconds(c.start), ed::toSeconds(c.end())};
}

// ---------------------------------------------------------------------------
// The two-up trim view
// ---------------------------------------------------------------------------

QVariantMap EditorController::trimView() const {
  if (!trim_view_)
    return {{QStringLiteral("active"), false}};
  return {{QStringLiteral("active"), true},
          {QStringLiteral("left"), trim_view_->left},
          {QStringLiteral("right"), trim_view_->right},
          {QStringLiteral("leftName"), trim_view_->left_name},
          {QStringLiteral("rightName"), trim_view_->right_name},
          {QStringLiteral("leftAt"), trim_view_->left_at},
          {QStringLiteral("rightAt"), trim_view_->right_at},
          {QStringLiteral("top"), spare_ == sessions_[1] ? 1 : 0}};
}

void EditorController::showTrimView(int clipId, bool leading, double deltaSeconds, bool roll) {
  const ed::Timeline &t = project_.timeline();
  const auto ref = project_.findClip(std::uint32_t(clipId));
  if (!ref || t.tracks[ref->track].kind != ed::TrackKind::Video || ensureViewer() == nullptr || spare_ == nullptr) {
    endTrimView();
    return;
  }
  const ed::Track &track = t.tracks[ref->track];
  const ed::Clip c = track.clips[ref->index];
  const Ticks frame = t.rate.frameTicks();
  const Ticks delta = ed::snapToFrame(std::abs(deltaSeconds), t.rate) * (deltaSeconds < 0 ? -1 : 1);
  // The clips touching this edge (a gap shows as black).
  std::optional<ed::Clip> before, after;
  for (const ed::Clip &other : track.clips) {
    if (other.end() == c.start)
      before = other;
    if (other.start == c.end())
      after = other;
  }
  std::optional<std::pair<ed::Clip, Ticks>> out, in;  // clip, source time shown
  const auto lastFrame = [&](const ed::Clip &clip, Ticks end) { return clip.sourceAt(std::max(clip.start, end - frame)); };
  if (leading) {
    in = {{c, c.sourceAt(c.start + delta)}};
    if (before)
      out = {{*before, lastFrame(*before, before->end() + (roll ? delta : 0))}};
  } else {
    out = {{c, lastFrame(c, c.end() + delta)}};
    if (after)
      in = {{*after, after->sourceAt(after->start + (roll ? delta : 0))}};
  }
  if (playing_)
    pause();
  if (composite_) {
    composite_.reset();
    emit compositeChanged();
  }
  const auto clampSource = [&](const ed::Clip &clip, Ticks at) {
    const ed::Media *m = t.findMedia(clip.media);
    return std::clamp<Ticks>(at, 0, m != nullptr ? std::max<Ticks>(0, m->duration - frame) : at);
  };
  TrimView view;
  if (out) {
    const Ticks at = clampSource(out->first, out->second);
    cueViewer(out->first, at, false);
    view.left = true;
    view.left_at = ed::toSeconds(at);
    if (const ed::Media *m = t.findMedia(out->first.media))
      view.left_name = displayName(*m);
  }
  if (in) {
    const Ticks at = clampSource(in->first, in->second);
    cueSpare(in->first, at, true);
    view.right = true;
    view.right_at = ed::toSeconds(at);
    if (const ed::Media *m = project_.timeline().findMedia(in->first.media))
      view.right_name = displayName(*m);
  }
  trim_view_ = view;
  emit trimViewChanged();
}

void EditorController::endTrimView() {
  if (!trim_view_)
    return;
  trim_view_.reset();
  emit trimViewChanged();
  setPlayheadTicks(playhead_, true);
}

// ---------------------------------------------------------------------------
// The Source monitor and three-point editing
// ---------------------------------------------------------------------------

QString EditorController::sourceName() const {
  const ed::Media *m = project_.timeline().findMedia(source_media_);
  return m != nullptr ? displayName(*m) : QString();
}

bool EditorController::sourceHasVideo() const {
  const ed::Media *m = project_.timeline().findMedia(source_media_);
  return m != nullptr && m->has_video;
}

bool EditorController::sourceHasAudio() const {
  const ed::Media *m = project_.timeline().findMedia(source_media_);
  return m != nullptr && m->has_audio;
}

double EditorController::sourceDuration() const {
  const ed::Media *m = project_.timeline().findMedia(source_media_);
  return m != nullptr ? ed::toSeconds(m->duration) : 0.0;
}

// The source position on the project's frame grid, in source ticks (a seek
// still waiting for the open counts as where it is going).
EditorController::Ticks EditorController::sourceTicks() const {
  if (source_seek_)
    return *source_seek_;
  if (source_ == nullptr || source_media_ == 0)
    return 0;
  const ed::Media *m = project_.timeline().findMedia(source_media_);
  const Ticks at = ed::snapToFrame(source_->position(), project_.timeline().rate);
  return m != nullptr ? std::clamp<Ticks>(at, 0, m->duration) : at;
}

double EditorController::sourcePosition() const { return ed::toSeconds(sourceTicks()); }
bool EditorController::sourcePlaying() const { return source_ != nullptr && source_->playing(); }
double EditorController::sourceIn() const { return source_in_ ? ed::toSeconds(*source_in_) : -1.0; }
double EditorController::sourceOut() const { return source_out_ ? ed::toSeconds(*source_out_) : -1.0; }

void EditorController::setSourceTakesVideo(bool take) {
  if (take == source_takes_video_)
    return;
  source_takes_video_ = take;
  emit sourceMarksChanged();
}

void EditorController::setSourceTakesAudio(bool take) {
  if (take == source_takes_audio_)
    return;
  source_takes_audio_ = take;
  emit sourceMarksChanged();
}

void EditorController::setSourceActive(bool active) {
  active = active && source_media_ != 0;
  if (active == source_active_)
    return;
  source_active_ = active;
  // One monitor plays at a time: showing one stops the other.
  if (active && playing_)
    pause();
  if (!active && source_ != nullptr && source_->playing())
    source_->pause();
  emit sourceChanged();
  // Back on the program: it shows the frame under the playhead again.
  if (!active)
    setPlayheadTicks(playhead_, true);
}

bool EditorController::loadSource(int mediaId) {
  const ed::Media *m = project_.timeline().findMedia(std::uint32_t(mediaId));
  if (m == nullptr)
    return false;
  if (m->isTitle()) {
    setStatus(QStringLiteral("A title has no source to mark: place it, then edit its look in the inspector."));
    return false;
  }
  if (source_ == nullptr) {
    if (!windows_.reservePreviewSession()) {
      setStatus(QStringLiteral("Close a player window to use the Source monitor: the session limit is reached."));
      return false;
    }
    source_ = new PlayerController(this);
    source_->bindSettings(windows_.settings(), false);
    source_->setVolume(windows_.settings().initialVolume());
    connect(source_, &PlayerController::positionChanged, this, [this] {
      if (!source_seek_)
        emit sourcePositionChanged();
    });
    connect(source_, &PlayerController::playingChanged, this, &EditorController::sourcePositionChanged);
    // The compatibility route ignores openAt's start: seek once it lands.
    for (auto signal : {&PlayerController::durationChanged, &PlayerController::hasMediaChanged,
                        &PlayerController::loadingChanged})
      connect(source_, signal, this, [this] {
        if (!source_seek_ || !source_->hasMedia() || source_->loading() || source_->duration() <= 0.0)
          return;
        const Ticks at = *source_seek_;
        source_seek_.reset();
        if (!source_->playingNatively())
          source_->seekTo(ed::toSeconds(at));
        emit sourcePositionChanged();
      });
  }
  // Each source keeps its marks and position (as editors do).
  if (source_media_ != 0)
    source_memory_[source_media_] = SourceMemory{source_in_, source_out_, sourceTicks()};
  const SourceMemory memory = source_memory_[m->id];
  if (source_media_ != m->id) {
    // A new source is taken whole (picture and sound) until told otherwise.
    source_takes_video_ = source_takes_audio_ = true;
  }
  source_media_ = m->id;
  requestArt(*m);
  source_in_ = memory.in;
  source_out_ = memory.out;
  const QUrl url = QUrl::fromLocalFile(fromUtf8(m->path));
  source_seek_ = memory.position;
  if (source_->source() == url && source_->hasMedia()) {
    source_->pause();
    source_->seekTo(ed::toSeconds(memory.position));
    source_seek_.reset();
  } else if (!source_->openAt(url, ed::toSeconds(memory.position), true)) {
    static_cast<void>(source_->open(url));
    source_->pause();
  }
  source_active_ = false;  // so setSourceActive pauses the program
  emit sourceChanged();
  emit sourceMarksChanged();
  emit sourcePositionChanged();
  setSourceActive(true);
  setStatus(QStringLiteral("%1 in the Source monitor: mark In and Out (I, O), then Insert (,) or Overwrite (.).")
                .arg(displayName(*m)));
  return true;
}

void EditorController::sourceTogglePlay() {
  if (source_ == nullptr || source_media_ == 0)
    return;
  if (source_->playing()) {
    source_->pause();
    return;
  }
  if (playing_)
    pause();
  if (source_->rate() != 1.0)
    source_->setRate(1.0);
  source_->play();
}

void EditorController::sourceShuttle(int direction) {
  if (source_ == nullptr || source_media_ == 0)
    return;
  if (direction == 0) {
    source_->pause();
    source_->setRate(1.0);
  } else if (direction < 0) {
    source_->pause();
    sourceSeek(sourcePosition() - 1.0);
  } else if (!source_->playing()) {
    sourceTogglePlay();
  } else {
    source_->setRate(std::min(4.0, source_->rate() * 2));
  }
}

void EditorController::sourceStep(int frames) {
  if (source_ == nullptr || source_media_ == 0)
    return;
  source_->pause();
  sourceSeek(ed::toSeconds(sourceTicks() + Ticks(frames) * project_.timeline().rate.frameTicks()));
}

void EditorController::sourceSeek(double seconds) {
  if (source_ == nullptr || source_media_ == 0)
    return;
  const Ticks at = std::clamp<Ticks>(ed::snapToFrame(seconds, project_.timeline().rate), 0,
                                     ed::snapToFrame(sourceDuration(), project_.timeline().rate));
  if (source_seek_) {
    source_seek_ = at;  // still opening: lands there
  } else {
    source_->seekTo(ed::toSeconds(at));
  }
  emit sourcePositionChanged();
}

void EditorController::sourceMarkIn() {
  if (source_media_ == 0)
    return;
  source_in_ = sourceTicks();
  if (source_out_ && *source_out_ <= *source_in_)
    source_out_.reset();
  emit sourceMarksChanged();
}

void EditorController::sourceMarkOut() {
  if (source_media_ == 0)
    return;
  source_out_ = sourceTicks();
  if (source_in_ && *source_in_ >= *source_out_)
    source_in_.reset();
  emit sourceMarksChanged();
}

void EditorController::sourceClearMarks() {
  source_in_.reset();
  source_out_.reset();
  emit sourceMarksChanged();
}

void EditorController::sourceGoToMark(int which) {
  if (const auto &mark = which == 0 ? source_in_ : source_out_) {
    if (source_ != nullptr)
      source_->pause();
    sourceSeek(ed::toSeconds(*mark));
  }
}

std::optional<std::uint32_t> EditorController::placeSource(Ticks in, Ticks out, Ticks at, std::int32_t speed,
                                                           bool overwrite, int video_track, int audio_track) {
  const ed::Timeline &t = project_.timeline();
  const ed::Media *m = t.findMedia(source_media_);
  if (m == nullptr)
    return std::nullopt;
  // The targeted track of a kind (else its first unlocked one), or none.
  const auto pick = [&](ed::TrackKind kind, int wanted) -> std::optional<std::size_t> {
    if (wanted >= 0 && std::size_t(wanted) < t.tracks.size() && t.tracks[std::size_t(wanted)].kind == kind)
      return std::size_t(wanted);
    for (std::size_t i = 0; i < t.tracks.size(); ++i)
      if (t.tracks[i].kind == kind && !t.tracks[i].flags.locked)
        return i;
    return std::nullopt;
  };
  const bool take_video = m->has_video && source_takes_video_;
  const bool take_audio = m->has_audio && source_takes_audio_;
  if (!take_video && !take_audio) {
    setStatus(QStringLiteral("Nothing to place: turn on the source's picture (V) or sound (A)."));
    return std::nullopt;
  }
  const auto video = take_video ? pick(ed::TrackKind::Video, video_track >= 0 ? video_track : target_video_) : std::nullopt;
  const auto audio = take_audio ? pick(ed::TrackKind::Audio, audio_track >= 0 ? audio_track : target_audio_) : std::nullopt;
  if ((take_video && !video) || (take_audio && !audio)) {
    setStatus(QStringLiteral("There is no track for the source's %1.").arg(take_video && !video ? "picture" : "sound"));
    return std::nullopt;
  }
  for (const auto &track : {video, audio})
    if (track && !trackEditable(*track))
      return std::nullopt;
  std::vector<std::size_t> tracks;
  for (const auto &track : {video, audio})
    if (track)
      tracks.push_back(*track);
  const auto ids = overwrite ? project_.overwriteClips(tracks, m->id, in, out, at, speed)
                             : project_.insertClips(tracks, m->id, in, out, at, speed);
  if (!ids) {
    setStatus(QStringLiteral("That edit does not fit there."));
    return std::nullopt;
  }
  return ids->front();
}

bool EditorController::sourceEdit(bool overwrite, bool fit) {
  const ed::Media *m = project_.timeline().findMedia(source_media_);
  if (m == nullptr) {
    setStatus(QStringLiteral("Open a source first: double-click an item in the bin."));
    return false;
  }
  const QString name = displayName(*m);  // `m` does not outlive the edit
  const auto mark = [](const std::optional<Ticks> &t) { return t ? *t : Ticks{-1}; };
  std::int64_t edit[5] = {};
  const std::int32_t refused = wam_three_point(mark(source_in_), mark(source_out_), mark(mark_in_), mark(mark_out_),
                                               m->duration, playhead_, fit, edit);
  if (refused != 0) {
    switch (refused) {
    case WAM_THREE_POINT_FOUR_POINTS:
      setStatus(QStringLiteral("Four points are marked and their lengths differ: clear one (⌥X on the timeline "
                               "or the source), or use Fit to Fill (⇧F) to retime the source."));
      break;
    case WAM_THREE_POINT_SOURCE_TOO_SHORT:
      setStatus(QStringLiteral("The source has too little media for that range."));
      break;
    case WAM_THREE_POINT_BEFORE_START:
      setStatus(QStringLiteral("Backtimed from the timeline Out, the clip would start before zero."));
      break;
    case WAM_THREE_POINT_SPEED_OUT_OF_RANGE:
      setStatus(QStringLiteral("Fit to Fill would need a speed outside 25–400 %."));
      break;
    default:
      setStatus(QStringLiteral("Mark an In before the Out."));
      break;
    }
    return false;
  }
  const auto id = placeSource(edit[0], edit[1], edit[2], std::int32_t(edit[4]), overwrite, -1, -1);
  if (!id)
    return false;
  selection_.assign(1, *id);
  selected_ = *id;
  emit selectionChanged();
  // The timeline range is used up; the playhead waits after the edit, so
  // the next one follows it.
  const bool had_marks = mark_in_ || mark_out_;
  mark_in_.reset();
  mark_out_.reset();
  if (had_marks)
    emit marksChanged();
  edited();
  setPlayheadTicks(edit[2] + edit[3], !source_active_);
  setStatus(QStringLiteral("%1 %2 at %3%4.")
                .arg(overwrite ? QStringLiteral("Overwrote") : QStringLiteral("Inserted"), name)
                .arg(ed::toSeconds(edit[2]), 0, 'f', 2)
                .arg(edit[4] != ed::kSpeedUnity ? QStringLiteral(", fitted at %1 %").arg(edit[4] * 100 / 64) : QString()));
  return true;
}

bool EditorController::dropSource(int track, double seconds) {
  const ed::Timeline &t = project_.timeline();
  const ed::Media *m = t.findMedia(source_media_);
  if (m == nullptr || track < 0 || std::size_t(track) >= t.tracks.size())
    return false;
  const Ticks in = source_in_.value_or(0);
  const Ticks out = source_out_.value_or(m->duration);
  if (in >= out)
    return false;
  const bool video = t.tracks[std::size_t(track)].kind == ed::TrackKind::Video;
  const auto id = placeSource(in, out, ed::snapToFrame(seconds, t.rate), ed::kSpeedUnity, overwrite_,
                              video ? track : -1, video ? -1 : track);
  if (!id)
    return false;
  selection_.assign(1, *id);
  selected_ = *id;
  emit selectionChanged();
  edited();
  return true;
}

} // namespace wam::qt
