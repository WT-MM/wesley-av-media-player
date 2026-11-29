#include "editor_controller.hpp"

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

namespace wam::qt {
namespace {

namespace ed = ::wam::editor;

// A probe that has not answered in this long is killed; a keyframe list is
// dropped (copy export then re-encodes) past this many bytes.
constexpr int kProbeTimeoutMs = 60'000;
constexpr qint64 kKeyframeProbeLimitBytes = 64 << 20;

std::filesystem::path filesystemPath(const QString &path) {
  return std::filesystem::path(path.toUtf8().toStdString());
}

QString fromUtf8(const std::string &text) { return QString::fromUtf8(text.data(), qsizetype(text.size())); }

QString displayName(const ed::Media &media) {
  return QFileInfo(fromUtf8(media.path)).fileName();
}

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
  for (PlayerController *player : {sessions_[0], sessions_[1], audio_})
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
  delete audio_;
  audio_ = nullptr;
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
  // Under the background-launch seam: to the front without activating.
  if (const TestSeams *seams = testSeams(); seams != nullptr && seams->background) {
    ::wam::macos_window_chrome::orderFrontWithoutActivating(window_);
    return;
  }
#endif
  window_->raise();
  window_->requestActivate();
}

// ---------------------------------------------------------------------------
// Model -> QML
// ---------------------------------------------------------------------------

QVariantList EditorController::tracks() const {
  QVariantList result;
  const ed::Timeline &t = project_.timeline();
  int video = 0;
  int audio = 0;
  for (std::size_t i = 0; i < t.tracks.size(); ++i) {
    const ed::Track &track = t.tracks[i];
    const bool isVideo = track.kind == ed::TrackKind::Video;
    QVariantList clips;
    for (const ed::Clip &clip : track.clips) {
      const ed::Media *media = t.findMedia(clip.media);
      clips.append(QVariantMap{{QStringLiteral("id"), int(clip.id)},
                               {QStringLiteral("mediaId"), int(clip.media)},
                               {QStringLiteral("name"), media ? displayName(*media) : QString()},
                               {QStringLiteral("start"), ed::toSeconds(clip.start)},
                               {QStringLiteral("duration"), ed::toSeconds(clip.duration())},
                               {QStringLiteral("inPoint"), ed::toSeconds(clip.in)},
                               {QStringLiteral("outPoint"), ed::toSeconds(clip.out)},
                               {QStringLiteral("sourceDuration"), media ? ed::toSeconds(media->duration) : 0.0}});
    }
    const TrackFlags flags = i < track_flags_.size() ? track_flags_[i] : TrackFlags{};
    QVariantList dissolves;
    for (const ed::Transition &transition : track.transitions)
      dissolves.append(QVariantMap{{QStringLiteral("after"), int(transition.after)},
                                   {QStringLiteral("duration"), ed::toSeconds(transition.duration)}});
    result.append(QVariantMap{
        {QStringLiteral("index"), int(i)},
        {QStringLiteral("dissolves"), dissolves},
        {QStringLiteral("locked"), flags.locked},
        {QStringLiteral("muted"), flags.muted},
        {QStringLiteral("solo"), flags.solo},
        {QStringLiteral("hidden"), flags.hidden},
        {QStringLiteral("kind"), isVideo ? QStringLiteral("video") : QStringLiteral("audio")},
        {QStringLiteral("name"), isVideo ? QStringLiteral("V%1").arg(++video) : QStringLiteral("A%1").arg(++audio)},
        {QStringLiteral("clips"), clips}});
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
                              {QStringLiteral("codec"), codecOf(m.id)}});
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
                                   [&t](std::uint32_t id) { return !t.findClip(id); });
  const bool pruned = gone != selection_.end();
  selection_.erase(gone, selection_.end());
  if (selected_ != 0 && !t.findClip(selected_))
    selected_ = selection_.empty() ? 0 : selection_.back();
  if (pruned)
    emit selectionChanged();
  // Track flags are by position; a track added or removed by undo/redo
  // shifts them, so they reset (KNOWN LIMIT: tracks have no identity yet).
  if (track_flags_.size() != t.tracks.size())
    track_flags_.assign(t.tracks.size(), TrackFlags{});
  if (current_clip_ != 0 && !t.findClip(current_clip_))
    current_clip_ = 0;
  emit timelineChanged();
  emit projectChanged();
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
  runProbe(this, ed::buildStreamProbe(ffprobe, filesystemPath(path)), 4 << 20,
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
    if (const ed::Media *m = self->project_.timeline().findMedia(*id))
      self->requestArt(*m);
    self->edited();
    self->setStatus(QStringLiteral("Imported %1.").arg(name));
    if (append)
      self->appendToTimeline(int(*id));
    if (facts->has_video)
      self->probeKeyframes(*id, path);
    emit self->importFinished(path, true);
    self->finishImport();
  });
}

void EditorController::requestArt(const ed::Media &media) {
  art_->request(media.id, fromUtf8(media.path), media.has_video, media.has_audio, ed::toSeconds(media.duration));
}

void EditorController::finishImport() {
  pending_imports_ = std::max(0, pending_imports_ - 1);
  emit pendingImportsChanged();
}

void EditorController::probeKeyframes(std::uint32_t media, const QString &path) {
  QString error;
  const auto ffprobe = resolveTool("FFprobe", "ffprobe", &error);
  if (ffprobe.empty())
    return;
  QPointer<EditorController> self(this);
  runProbe(this, ed::buildKeyframeProbe(ffprobe, filesystemPath(path)), kKeyframeProbeLimitBytes,
           [self, media](std::optional<QByteArray> output) {
    if (!self || !output)
      return;
    const auto found = self->facts_.find(media);
    if (found != self->facts_.end())
      ed::parseKeyframeProbe(std::string_view(output->constData(), size_t(output->size())), found->second);
  });
}

bool EditorController::appendToTimeline(int mediaId) {
  const ed::Timeline &t = project_.timeline();
  const ed::Media *m = t.findMedia(std::uint32_t(mediaId));
  if (m == nullptr)
    return false;
  // The first track of the kind the media has, video preferred.
  for (std::size_t i = 0; i < t.tracks.size(); ++i) {
    const bool fits = t.tracks[i].kind == ed::TrackKind::Video ? m->has_video : !m->has_video && m->has_audio;
    if (!fits)
      continue;
    const auto id = project_.appendClip(i, m->id, 0, m->duration);
    if (!id)
      return false;
    selected_ = *id;
    emit selectionChanged();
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
  for (std::size_t i = 0; i < t.tracks.size(); ++i) {
    const bool fits = t.tracks[i].kind == ed::TrackKind::Video ? m->has_video : !m->has_video && m->has_audio;
    if (!fits)
      continue;
    const auto id = project_.insertClip(i, m->id, 0, m->duration, playhead_);
    if (!id)
      return false;
    selected_ = *id;
    emit selectionChanged();
    edited();
    return true;
  }
  return false;
}

// ---------------------------------------------------------------------------
// Editing
// ---------------------------------------------------------------------------

void EditorController::select(int clipId) { selectClip(clipId, 0); }

void EditorController::selectClip(int clipId, int mode) {
  const bool exists = clipId > 0 && project_.timeline().findClip(std::uint32_t(clipId));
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
  } else if (exists && at == selection_.end()) {
    selection_.push_back(id);
  }
  selected_ = exists && std::find(selection_.begin(), selection_.end(), id) != selection_.end()
                  ? id
                  : (selection_.empty() ? 0 : selection_.back());
  emit selectionChanged();
}

void EditorController::selectAll() {
  selection_.clear();
  for (const ed::Track &track : project_.timeline().tracks)
    for (const ed::Clip &clip : track.clips)
      selection_.push_back(clip.id);
  selected_ = selection_.empty() ? 0 : selection_.back();
  emit selectionChanged();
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
}

bool EditorController::addDissolve(int clipId, double seconds) {
  if (!editable(std::uint32_t(clipId)))
    return false;
  if (!project_.addTransition(std::uint32_t(clipId), ed::snapToFrame(seconds, project_.timeline().rate))) {
    setStatus(QStringLiteral("A dissolve needs a clip right after this one on V1, and source to spare on both sides."));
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
  track_flags_.insert(track_flags_.begin() + std::ptrdiff_t(std::min(*at, track_flags_.size())), TrackFlags{});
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
  if (track < track_flags_.size() && track_flags_[track].locked) {
    setStatus(QStringLiteral("That track is locked."));
    return false;
  }
  return true;
}

bool EditorController::editable(std::uint32_t clip) {
  const auto ref = project_.timeline().findClip(clip);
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
    emit timelineChanged();
    return false;
  }
  edited();
  return true;
}

bool EditorController::removeSelection(bool ripple) {
  for (const std::uint32_t id : selection_)
    if (!editable(id))
      return false;
  if (!project_.removeClips(selection_, ripple))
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
  const auto id = overwrite_ ? project_.overwriteClip(std::size_t(track), m->id, 0, m->duration, at)
                             : project_.insertClip(std::size_t(track), m->id, 0, m->duration, at);
  if (!id)
    return false;
  selection_.assign(1, *id);
  selected_ = *id;
  emit selectionChanged();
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
  track_flags_.resize(project_.timeline().tracks.size());
  TrackFlags &f = track_flags_[std::size_t(track)];
  if (flag == QLatin1String("locked"))
    f.locked = value;
  else if (flag == QLatin1String("muted"))
    f.muted = value;
  else if (flag == QLatin1String("solo"))
    f.solo = value;
  else if (flag == QLatin1String("hidden"))
    f.hidden = value;
  else
    return;
  emit timelineChanged();
}

// What export renders: hidden video tracks and muted (or, when any audio
// track is soloed, unsoloed) audio tracks are left out.
ed::Timeline EditorController::exportedTimeline() const {
  ed::Timeline t = project_.timeline();
  bool soloed = false;
  for (std::size_t i = 0; i < t.tracks.size() && i < track_flags_.size(); ++i)
    soloed |= t.tracks[i].kind == ed::TrackKind::Audio && track_flags_[i].solo;
  for (std::size_t i = 0; i < t.tracks.size() && i < track_flags_.size(); ++i) {
    const TrackFlags &f = track_flags_[i];
    const bool audio = t.tracks[i].kind == ed::TrackKind::Audio;
    if ((!audio && f.hidden) || (audio && (f.muted || (soloed && !f.solo))))
      t.tracks[i].clips.clear();
  }
  return t;
}

bool EditorController::splitAtPlayhead() {
  // The selected clip when the playhead is inside it, else everything under
  // the playhead (Premiere's "add edit to all tracks").
  bool split = false;
  if (const auto ref = project_.timeline().findClip(selected_)) {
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
    emit timelineChanged();
    return false;
  }
  edited();
  return true;
}

bool EditorController::nudgeSelected(int direction) {
  const auto ref = project_.timeline().findClip(selected_);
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

void EditorController::undo() {
  if (project_.undo())
    edited();
}

void EditorController::redo() {
  if (project_.redo())
    edited();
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
  for (const ed::Track &track : t.tracks)
    for (const ed::Clip &clip : track.clips)
      if (int(clip.id) != excludeClip) {
        consider(clip.start);
        consider(clip.end());
      }
  return ed::toSeconds(best);
}

// ---------------------------------------------------------------------------
// Project files
// ---------------------------------------------------------------------------

void EditorController::newProject() {
  pause();
  project_.reset(ed::emptyTimeline());
  saved_ = project_.timeline();
  facts_.clear();
  project_path_.clear();
  selected_ = 0;
  selection_.clear();
  track_flags_.clear();
  mark_in_.reset();
  mark_out_.reset();
  emit marksChanged();
  art_->cancel();
  current_clip_ = 0;
  emit selectionChanged();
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
  project_.reset(*timeline);
  saved_ = project_.timeline();
  project_path_ = QFileInfo(in).absoluteFilePath();
  edited();
  // Re-probe every source: the file may have changed or gone since it was
  // saved, and stream copy needs current keyframes.
  int missing = 0;
  for (const ed::Media &m : project_.timeline().media) {
    const QString path = fromUtf8(m.path);
    if (!QFileInfo(path).isFile()) {
      ++missing;
      continue;
    }
    requestArt(m);
    QString toolError;
    const auto ffprobe = resolveTool("FFprobe", "ffprobe", &toolError);
    if (ffprobe.empty())
      break;
    const std::uint32_t id = m.id;
    QPointer<EditorController> self(this);
    runProbe(this, ed::buildStreamProbe(ffprobe, filesystemPath(path)), 4 << 20,
             [self, id, path](std::optional<QByteArray> output) {
      if (!self || !output)
        return;
      if (auto facts = ed::parseStreamProbe(std::string_view(output->constData(), size_t(output->size())))) {
        self->facts_[id] = *facts;
        if (facts->has_video)
          self->probeKeyframes(id, path);
      }
    });
  }
  setStatus(missing == 0 ? QStringLiteral("Opened %1.").arg(projectName())
                         : QStringLiteral("Opened %1; %2 source file(s) are missing.").arg(projectName()).arg(missing));
  return true;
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
  setStatus(QStringLiteral("Saved %1.").arg(QFileInfo(path).fileName()));
  return true;
}

// ---------------------------------------------------------------------------
// Export
// ---------------------------------------------------------------------------

void EditorController::setExportFormat(int format) {
  if (format < 0 || format > int(::wam::ExportFormat::MkvCopy) || format == exportFormat())
    return;
  export_format_ = static_cast<::wam::ExportFormat>(format);
  emit exportFormatChanged();
}

QString EditorController::exportSuffix() const {
  return QString::fromLatin1(::wam::exportFormatExtension(export_format_));
}

void EditorController::exportTo(const QUrl &destination, bool range) {
  if (exporting() || !destination.isLocalFile())
    return;
  QString target = destination.toLocalFile();
  if (QFileInfo(target).suffix().isEmpty())
    target += exportSuffix();
  const std::filesystem::path output = filesystemPath(QFileInfo(target).absoluteFilePath());
  for (const ed::Media &m : project_.timeline().media)
    if (QFileInfo(fromUtf8(m.path)) == QFileInfo(target)) {
      setStatus(QStringLiteral("Choose a different file name so a source is not overwritten."));
      return;
    }
  QString error;
  const auto ffmpeg = resolveTool("FFmpeg", "ffmpeg", &error);
  if (ffmpeg.empty()) {
    setStatus(error);
    return;
  }
  std::string staging_error;
  auto staging = ::wam::reserveExportStagingFile(output, &staging_error);
  if (staging.empty()) {
    setStatus(QStringLiteral("Could not prepare the export: %1").arg(fromUtf8(staging_error)));
    return;
  }
  std::filesystem::path list = staging;
  list += ".ffconcat";
  ed::Timeline source = exportedTimeline();
  if (range && mark_in_ && mark_out_)
    source = ed::extractRange(source, *mark_in_, *mark_out_);
  ed::ExportPlan plan = ed::planExport(source, facts_, export_format_, ffmpeg, staging, list);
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
  emit exportFinished(ok, message);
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
      session->bindSettings(windows_.settings());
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
  if (spare_ == nullptr || current_clip_ == 0 || disabled)
    return;
  const auto ref = project_.timeline().findClip(current_clip_);
  if (!ref)
    return;
  const ed::Clip current = project_.timeline().tracks[ref->track].clips[ref->index];
  std::vector<Ticks> edges;
  for (const ed::Track &track : project_.timeline().tracks)
    if (track.kind == ed::TrackKind::Video)
      for (const ed::Clip &clip : track.clips)
        for (const Ticks edge : {clip.start, clip.end()})
          if (edge > playhead_)
            edges.push_back(edge);
  std::sort(edges.begin(), edges.end());
  for (const Ticks edge : edges) {
    const auto next = videoClipAt(edge);
    if (!next) {
      // A gap: the clip after it is the next picture.
      const auto after = videoClipAfter(edge);
      if (!after)
        return;
      const ed::Clip target = *videoClipAt(after->start);
      if (target.id == current.id)
        return;
      const ed::Media *media = project_.timeline().findMedia(target.media);
      if (media == nullptr)
        return;
      const Ticks source = target.in + (after->start - target.start);
      if (spare_cue_ && spare_cue_->clip == target.id && spare_cue_->source == source)
        return;
      spare_cue_ = SpareCue{target.id, source, QUrl::fromLocalFile(fromUtf8(media->path)), false};
      break;
    }
    if (next->id == current.id)
      continue;
    // A split of the playing source plays straight through: no cut.
    if (next->media == current.media && next->start == current.end() && next->in == current.out)
      return;
    const ed::Media *media = project_.timeline().findMedia(next->media);
    if (media == nullptr)
      return;
    const Ticks source = next->in + (edge - next->start);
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
std::optional<ed::Clip> EditorController::videoClipAt(Ticks at) const {
  const auto &tracks = project_.timeline().tracks;
  for (std::size_t i = tracks.size(); i-- > 0;) {
    if (tracks[i].kind != ed::TrackKind::Video)
      continue;
    for (const ed::Clip &clip : tracks[i].clips)
      if (clip.start <= at && at < clip.end())
        return clip;
  }
  return std::nullopt;
}

// The earliest video clip starting at or after `at`, on any video track.
std::optional<ed::Clip> EditorController::videoClipAfter(Ticks at) const {
  std::optional<ed::Clip> best;
  for (const ed::Track &track : project_.timeline().tracks) {
    if (track.kind != ed::TrackKind::Video)
      continue;
    for (const ed::Clip &clip : track.clips)
      if (clip.start >= at && (!best || clip.start < best->start))
        best = clip;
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
  current_clip_ = clip.id;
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
  const auto ref = project_.timeline().findClip(current_clip_);
  if (!ref) {
    pause();
    return;
  }
  const ed::Clip clip = project_.timeline().tracks[ref->track].clips[ref->index];
  const double position = preview_->position();
  if (cut_pending_ && preview_->playing() &&
      position >= cut_target_ + ed::toSeconds(project_.timeline().rate.frameTicks()) / 2) {
    cut_pending_ = false;
    emit cutMeasured(cut_swapped_, double(cut_clock_.nsecsElapsed()) / 1e6);
  }
  const Ticks source = Ticks(std::llround(position * double(ed::kTicksPerSecond)));
  setPlayheadTicks(std::clamp(clip.start + (source - clip.in), clip.start, clip.end()), false);
  if (loop_ && mark_in_ && mark_out_ && playhead_ >= *mark_out_) {
    restartLoop();
    return;
  }
  // An upper track's clip starting under the playhead takes the picture.
  if (const auto top = videoClipAt(playhead_); top && top->id != clip.id && playhead_ < clip.end() - project_.timeline().rate.frameTicks()) {
    cutTo(*top, top->in + (playhead_ - top->start));
    return;
  }
  // A position is a frame's start time, so the clip's last frame reports
  // out - 1 frame (and a source's last frame is where the player halts).
  // Once it is up, hold it for one frame, then cut to whatever follows.
  const Ticks frame = project_.timeline().rate.frameTicks();
  if (source < clip.out - frame - frame / 4 || advance_pending_ == clip.id)
    return;
  advance_pending_ = clip.id;
  QTimer::singleShot(int(std::max<Ticks>(1, frame * 1000 / ed::kTicksPerSecond)), this, [this, id = clip.id] {
    if (advance_pending_ != id)
      return;
    advance_pending_ = 0;
    if (playing_ && current_clip_ == id)
      advanceFrom(id);
  });
}

void EditorController::advanceFrom(std::uint32_t id) {
  const auto ref = project_.timeline().findClip(id);
  if (!ref) {
    pause();
    return;
  }
  const ed::Clip clip = project_.timeline().tracks[ref->track].clips[ref->index];
  setPlayheadTicks(clip.end(), false);
  // Whatever picture is under the cut: a clip on this track or below.
  if (const auto under = videoClipAt(clip.end())) {
    if (under->media == clip.media && under->in == clip.out && under->start == clip.end()) {
      current_clip_ = under->id;  // a split: the source simply plays on
      return;
    }
    cutTo(*under, under->in + (clip.end() - under->start));
    return;
  }
  // No picture under the cut: a gap, or sound running past the last
  // picture -- wall-clock time until the next picture or the end.
  if (project_.timeline().duration() <= clip.end()) {
    if (loop_)
      restartLoop();
    else
      pause();
    return;
  }
  preview_->pause();
  current_clip_ = 0;
  gap_origin_ = clip.end();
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
  if (next && now >= next->start) {
    gap_timer_->stop();
    setPlayheadTicks(next->start, false);
    const auto top = videoClipAt(next->start);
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

// The first audio track's clip under the playhead plays in a second player
// whose sound the system mixes with the program's: two native audio sessions,
// no engine change. It follows the playhead (which the picture drives): it is
// opened at the right offset when the clip changes and re-seeked only if it
// drifts past 150 ms -- a preview, not a sample-accurate mix (export is).
// Muted, and not-soloed-while-another-is, tracks stay silent, as on export.
void EditorController::followAudio() {
  const ed::Timeline &t = project_.timeline();
  std::optional<ed::Clip> clip;
  bool soloed = false;
  for (std::size_t i = 0; i < t.tracks.size() && i < track_flags_.size(); ++i)
    soloed |= t.tracks[i].kind == ed::TrackKind::Audio && track_flags_[i].solo;
  for (std::size_t i = 0; i < t.tracks.size(); ++i) {
    if (t.tracks[i].kind != ed::TrackKind::Audio)
      continue;
    const TrackFlags flags = i < track_flags_.size() ? track_flags_[i] : TrackFlags{};
    if (!flags.muted && (!soloed || flags.solo))
      for (const ed::Clip &c : t.tracks[i].clips)
        if (c.start <= playhead_ && playhead_ < c.end())
          clip = c;
    break;  // the first audio track only
  }
  if (!clip) {
    stopAudio();
    return;
  }
  const ed::Media *media = t.findMedia(clip->media);
  if (media == nullptr)
    return;
  if (audio_ == nullptr) {
    if (!windows_.reservePreviewSession())
      return;
    audio_ = new PlayerController(this);
    audio_->bindSettings(windows_.settings());
    audio_->setVolume(windows_.settings().initialVolume());
    emit audioPlayerChanged();  // QML attaches its video item, synchronously
  }
  const Ticks source = clip->in + (playhead_ - clip->start);
  const QUrl url = QUrl::fromLocalFile(fromUtf8(media->path));
  if (audio_->source() == url && audio_->hasMedia() && !audio_->loading() && audio_clip_ != clip->id) {
    // Same file (a resume, or the next piece of a split): no reopen.
    audio_clip_ = clip->id;
    audio_->seekTo(ed::toSeconds(source));
    audio_->play();
    return;
  }
  if (audio_clip_ != clip->id || audio_->source() != url) {
    audio_clip_ = clip->id;
    if (!audio_->openAt(url, ed::toSeconds(source), false)) {
      static_cast<void>(audio_->open(url));
      audio_->seekTo(ed::toSeconds(source));
    }
    return;
  }
  if (!audio_->hasMedia() || audio_->loading())
    return;
  if (!audio_->playing())
    audio_->play();
  // KNOWN FLOOR (docs/EDITOR.md, "A1 sync"): this is a second native
  // session on its own clock and output unit; it runs a steady ~78 ms behind
  // the picture (measured with editorsync), and neither a start lead nor a
  // rate servo holds it within a frame -- that needs one clock for both
  // (an engine change). Only a real jump is corrected.
  if (std::abs(ed::toSeconds(source) - audio_->position()) > 0.15)
    audio_->seekTo(ed::toSeconds(source));
}

void EditorController::stopAudio() {
  if (audio_ != nullptr && audio_->playing())
    audio_->pause();
  audio_clip_ = 0;
}

void EditorController::play() {
  const Ticks end = project_.timeline().duration();
  if (end <= 0 || exporting())
    return;
  if (playhead_ >= end - project_.timeline().rate.frameTicks())
    setPlayheadTicks(0, false);
  shuttle_rate_ = 1.0;
  if (preview_ != nullptr && preview_->rate() != 1.0)
    preview_->setRate(1.0);
  setPlaying(true);
  if (const auto clip = videoClipAt(playhead_)) {
    cueViewer(*clip, clip->in + (playhead_ - clip->start), true);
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
    preview_->setRate(shuttle_rate_);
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
  }
  if (playing_)
    followAudio();
  if (!seekViewer)
    return;
  if (const auto clip = videoClipAt(playhead_))
    cueViewer(*clip, clip->in + (playhead_ - clip->start), false);
}

} // namespace wam::qt
