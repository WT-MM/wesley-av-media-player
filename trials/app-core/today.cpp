// Today's controllers behind app_core.h: the real PlayerController and
// PlayQueueController of this tree over a recording native engine, which
// reports in the order that native_playback_owner.mm does. Only the native
// route; jobs are not started. Readers' answers come from events, never from a
// disk. The resume is window_manager.cpp's, copied, since that needs a window.
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QtQml>
#include <QtQuick>

#include <algorithm>
#include <any>
#include <array>
#include <bitset>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <list>
#include <map>
#include <mutex>
#include <optional>
#include <queue>
#include <regex>
#include <set>
#include <shared_mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <variant>

#define private public  // NOLINT: an adapter for a trial, and nothing of the app may change for it
#define protected public  // NOLINT
#include "qt/app_settings.hpp"
#include "qt/chapter_list.hpp"
#include "qt/play_queue_controller.hpp"
#include "qt/player_controller.hpp"
#undef private
#undef protected

#include "app_core.h"
#include "codec.hpp"

namespace {

using namespace app_core;
using wam::qt::NativeEngine;
using wam::qt::PlayerController;
using wam::qt::SubtitleSources;

QGuiApplication& application() {
  static int count = 1;
  static char name[] = "today";
  static char* words[] = {name, nullptr};
  static QGuiApplication app = [] { qputenv("QT_QPA_PLATFORM", "offscreen"); qInstallMessageHandler([](QtMsgType, const QMessageLogContext&, const QString&) {}); return QGuiApplication(count, words); }();
  return app;
}

// The engine of a window: takes everything, and remembers what it was told.
class Engine final : public NativeEngine {
 public:
  explicit Engine(const PlayerController& player) : player_(player) {}

  struct Asked { std::uint64_t gesture, request; double target; bool step; };
  std::optional<Asked> seek, preview;
  std::uint64_t opens{0};
  double opened_at{0};
  bool paused{true}, muted{false}, pitch{true}, stepping{false}, stopped{false};
  bool up{false}, ready{false};  // opened, and it has reported so
  double gain{1}, rate{1};
  std::optional<std::uint64_t> audio;
  OutputDevice device;
  QUrl source;
  std::shared_ptr<wam::media::MediaSourceDescriptor> descriptor;
  std::uint32_t calls{0}, same{0};  // all, and those that changed nothing

  template <class T> bool take(T& kept, T value) { return ++calls, same += kept == value ? 1 : 0, kept = value, true; }

  bool open(const QUrl& url, double at, bool start_paused, std::optional<std::uint64_t> preferred) override {
    ++calls, ++opens, source = url, opened_at = at, paused = start_paused, audio = preferred, device = player_.nativeOutput();
    descriptor.reset(), seek.reset(), preview.reset();
    up = true, ready = false;
    return true;
  }
  bool stop() override { return up = ready = false, stopped = true; }
  PauseDisposition setPaused(bool value) override { return up ? (take(paused, value), PauseDisposition::NativeHandled) : PauseDisposition::NotOwned; }
  PreviewHandoffDisposition preparePreviewHandoff() override { return ++calls, ready ? PreviewHandoffDisposition::Prepared : PreviewHandoffDisposition::Deferred; }
  PreviewDisposition previewFrame(double target, std::uint64_t gesture, std::uint64_t request) override { return ready ? (++calls, preview = {gesture, request, target, false}, PreviewDisposition::Accepted) : PreviewDisposition::NotOwned; }
  SeekDisposition commitSeek(double target, std::uint64_t gesture, std::uint64_t request, bool then_paused) override {
    if (!ready) return SeekDisposition::NotOwned;  // the router, before a file is prepared
    return ++calls, paused = then_paused, seek = {gesture, request, target, stepping}, SeekDisposition::NativeHandled;
  }
  bool setGain(float value) override { return take(gain, static_cast<double>(value)); }
  bool setMuted(bool value) override { return take(muted, value); }
  bool setRate(double value) override { return take(rate, value); }
  bool setPreservePitch(bool value) override { return take(pitch, value); }
  bool nativeOwnsTransport() const noexcept override { return up; }
  bool needsFallbackRenderContext() const noexcept override { return false; }
  bool acceptsFallbackPlaybackEvents() const noexcept override { return false; }
  QString playbackFailureText(const QString& text) const override { return text; }
  VideoFrameTask captureVideoFrame(QString*) override { return {}; }
  std::shared_ptr<const wam::media::MediaSourceDescriptor> mediaDescriptor() const override { return descriptor; }
  QString fallbackReason() const override { return {}; }
  wam::qt::AudioTrackProbe audioTrackProbe() const noexcept override { return nullptr; }
  OutputDevice sessionOutput() const noexcept override { return device; }
  void attachSurface(wam::qt::MpvVideoItem*) noexcept override {}
  void detachSurface(wam::qt::MpvVideoItem*) noexcept override {}
  void fallbackOpenSucceeded(std::uint64_t, std::uint64_t, std::uint64_t) override {}
  void fallbackOpenFailed(std::uint64_t, std::uint64_t, std::uint64_t) override {}
  void fallbackStopCommandReply(std::uint64_t, int) override {}
  void fallbackIdleChanged(bool) override {}
  void fallbackRenderStateChanged() override {}
  void fallbackPlaybackFailed() override {}
  void beginFallbackEventDrain() noexcept override {}
  void endFallbackEventDrain() override {}
  void noteFallbackSeek(bool) noexcept override {}
  void notePreviewDemanded(std::uint64_t, std::uint64_t, double, bool) noexcept override {}

 private:
  const PlayerController& player_;
};

class Today {
 public:
  Today()
      : app_(application()), folder_(QDir::currentPath() + "/today-XXXXXX"), store_(folder_.filePath("state.tsv").toStdString()), settings_(store_) {
    auto engine = std::make_unique<Engine>(player_);
    engine_ = engine.get();
    player_.native_ = std::move(engine);
    player_.bindSettings(settings_);
    QObject::connect(&player_, &PlayerController::fileMemoryChanged, [this] {
      const auto memory = player_.fileMemory();
      settings_.rememberFileMemory(player_.source(), memory);
      said_.push_back(effect::SaveMemory{name(player_.source()), fromToday(memory)});
    });
    QObject::connect(&player_, &PlayerController::volumeClamped, [this] { tell(message::VolumeLowered{}); });
    QObject::connect(&player_, &PlayerController::loopRestored, [this] { tell(message::Loop{LoopChange::Kept}); });
    QObject::connect(&player_, &PlayerController::seekRequested, [this] { resume_.reset(); });
    QObject::connect(&player_, &PlayerController::lastErrorChanged, [this] {
      if (!player_.lastError().isEmpty()) tell(message::OpenFailed{name(QUrl::fromLocalFile(failing_)), player_.lastError().toStdString()});
    });
    QObject::connect(&player_, &PlayerController::lastNoticeChanged, [this] {
      const QString& notice = player_.lastNotice();
      if (notice.startsWith("Could not switch")) tell(message::AudioRefused{chosen_});
      if (notice.startsWith("This file has no subtitles")) tell(message::Refused{why::NoText{}});
      if (notice.contains("folder")) tell(message::Refused{why::Busy{}});
    });
    QObject::connect(&player_, &PlayerController::activeAudioTrackChanged, [this] {
      const int active = player_.activeAudioTrack();
      if (chosen_ != 0 && active >= 0 && player_.audioTrackNativeId(active) == chosen_ && !player_.audioTrackSwitching()) tell(message::AudioNow{std::exchange(chosen_, 0)});
    });
    settle();
    said_.clear();
  }

  Effects send(const Event& event) {
    said_.clear();
    std::visit([&](const auto& each) { on(each); }, event.value);
    settle();
    return std::move(said_);
  }

  void calls(std::uint32_t* all, std::uint32_t* same) const { *all = engine_->calls, *same = engine_->same; }

  [[nodiscard]] View view() {
    View view;
    view.volume = player_.volume();
    view.muted = player_.muted();
    view.rate = player_.rate();
    view.format = static_cast<Format>(player_.exportFormat());
    for (const auto& entry : queue_.queue().entries()) view.queue.push_back(name(entry));
    view.current = static_cast<std::uint32_t>(std::max(queue_.currentIndex(), 0));
    view.next = queue_.canNext();
    view.previous = queue_.canPrevious();
    view.repeat = static_cast<Repeat>(queue_.repeatMode());
    view.folder_queue = !queue_.isExplicit();
    view.listing = queue_.scanning();
    if (!player_.hasMedia()) return view;
    Shown& file = view.file.emplace();
    file.source = source(name(player_.source()));
    file.phase = !player_.loading() ? Phase::Ready : opened_ ? Phase::Reopening : Phase::Opening;
    if (opened_) file.engine = app_core::Engine::Native, file.entry = 1;
    file.playing = player_.playing();
    file.ended = player_.eof_reached_;
    file.position = player_.position();
    file.duration = player_.duration();
    file.width = player_.videoDisplaySize().width();
    file.height = player_.videoDisplaySize().height();
    const int active = player_.activeAudioTrack();
    if (active >= 0) file.audio = player_.audioTrackNativeId(active);
    file.audio_wanted = engine_->audio;
    for (const auto& each : player_.audio_list_->tracks()) file.audio_tracks.push_back({each.nativeId, each.defaultFlag, 1000, each.language});
    file.text = shownText();
    for (const auto& each : player_.subtitles_->sources()) file.text_tracks.push_back({key(each), each.defaultFlag, each.forcedFlag, false, false, 1000, each.language.toStdString()});
    file.text_delay = player_.subtitleDelay();
    file.chapters = player_.chapters_->starts();
    if (player_.currentChapter() >= 0) file.chapter = static_cast<std::uint32_t>(player_.currentChapter());
    if (player_.loopEnd() >= 0) file.loop = loop::Between{player_.loopStart(), player_.loopEnd()};
    else if (player_.loopStart() >= 0) file.loop = loop::From{player_.loopStart()};
    file.picture = picture();
    file.edit_from = player_.trimIn();
    if (player_.trimOut() < player_.duration()) file.edit_to = player_.trimOut();
    file.edit_speed = player_.exportSpeed();
    file.edit_pitch = player_.exportPreservePitch();
    file.crop = {player_.cropX(), player_.cropY(), player_.cropWidth(), player_.cropHeight()};
    file.copies = player_.exportStreamCopies();
    if (!player_.exportObstacle().isEmpty()) file.obstacle = obstacle(player_.exportObstacle());
    if (player_.duration() > 0 && player_.trimOut() <= player_.trimIn() + 0.001) file.obstacle = why::EmptySelection{};
    file.caption_language = player_.captionLanguage().toStdString();
    return view;
  }

 private:
  // ---- Names, tracks and memories

  // "This picture is 7680 × 4320, and the H.264 encoder takes at most 4096 ..."
  static Why obstacle(const QString& sentence) {
    static const QRegularExpression pattern("(\\d+) × (\\d+).*at most (\\d+)");
    const auto match = pattern.match(sentence);
    return why::TooLarge{match.captured(1).toUInt(), match.captured(2).toUInt(), match.captured(3).toUInt()};
  }
  QString path(const std::string& name) const { return folder_.path() + QString::fromStdString(name); }
  QUrl url(const std::string& name) const { return name.starts_with('/') ? QUrl::fromLocalFile(path(name)) : QUrl(QString::fromStdString(name)); }
  std::string name(const std::string& path) const {
    const std::string root = folder_.path().toStdString();
    return path.starts_with(root) ? path.substr(root.size()) : path;
  }
  std::string name(const QUrl& url) const { return url.isLocalFile() ? name(url.toLocalFile().toStdString()) : url.toString().toStdString(); }
  static Source source(const std::string& name) { return {name, name.starts_with('/'), name.starts_with('/')}; }
  void make(const std::string& name) const {
    if (!name.starts_with('/')) return;
    const QString file = path(name);
    QDir().mkpath(QFileInfo(file).path());
    QFile out(file);
    if (!out.exists() && out.open(QIODevice::WriteOnly) && SubtitleSources::isSubtitleFileName(file.toStdString())) out.write("1\n00:00:01,000 --> 00:00:02,000\nx\n");
  }

  TrackKey key(const SubtitleSources::Source& each) const {
    if (each.origin == SubtitleSources::Origin::Embedded) return each.matroskaTrack != 0 ? TrackKey{Origin::File, each.matroskaTrack, ""} : TrackKey{Origin::Captions, 0, ""};
    return {Origin::Beside, 0, name(each.filePath.string())};
  }
  std::optional<TrackKey> shownText() const {
    const auto* active = player_.subtitles_->find(player_.activeSubtitleTrack());
    return active && player_.captionsVisible() ? std::optional(key(*active)) : std::nullopt;
  }
  Picture picture() const { return {static_cast<std::uint32_t>(player_.videoRotation() / 90 % 4), player_.videoFlipHorizontal(), player_.videoFlipVertical(), player_.deinterlace()}; }

  using Kind = wam::FileMemory::Subtitle;
  Memory fromToday(const wam::FileMemory& memory) const {
    Memory out{std::nullopt, textmemory::Unset{}, memory.subtitle_delay, std::nullopt, std::nullopt, std::nullopt, std::nullopt};
    if (memory.audio_track >= 0) out.audio = TrackPlace{memory.audio_native_id, static_cast<std::uint32_t>(memory.audio_track)};
    if (memory.subtitle == Kind::Off) out.text = textmemory::Off{};
    if (memory.subtitle == Kind::Embedded) out.text = textmemory::File{{0, static_cast<std::uint32_t>(memory.subtitle_index)}};
    if (memory.subtitle == Kind::ClosedCaptions) out.text = textmemory::Captions{};
    if (memory.subtitle == Kind::File) {
      const bool whole = memory.subtitle_file.starts_with('/');
      out.text = textmemory::Beside{whole ? name(memory.subtitle_file) : name(QFileInfo(player_.source().toLocalFile()).path().toStdString() + "/" + memory.subtitle_file)};
    }
    if (memory.loop_start >= 0) out.loop = Span{memory.loop_start, memory.loop_end};
    if (memory.volume >= 0) out.volume = memory.volume / 100.0;
    if (memory.speed > 0) out.rate = memory.speed;
    out.turned = Turned{static_cast<std::uint32_t>(memory.rotation / 90 % 4), memory.flip_horizontal, memory.flip_vertical};
    return out;
  }
  wam::FileMemory toToday(const Memory& memory) const {
    wam::FileMemory out;
    if (memory.audio) out.audio_track = static_cast<int>(memory.audio->place), out.audio_native_id = memory.audio->id;
    std::visit([&]<class M>(const M& each) {
      if constexpr (std::is_same_v<M, textmemory::Off>) out.subtitle = Kind::Off;
      if constexpr (std::is_same_v<M, textmemory::File>) out.subtitle = Kind::Embedded, out.subtitle_index = static_cast<int>(each.track.place);
      if constexpr (std::is_same_v<M, textmemory::Captions>) out.subtitle = Kind::ClosedCaptions;
      if constexpr (std::is_same_v<M, textmemory::Beside>) out.subtitle = Kind::File, out.subtitle_file = path(each.path).toStdString();
    }, memory.text.value);
    out.subtitle_delay = memory.text_delay;
    if (memory.loop) out.loop_start = memory.loop->a, out.loop_end = memory.loop->b;
    if (memory.volume) out.volume = static_cast<int>(std::lround(*memory.volume * 100));
    if (memory.rate) out.speed = *memory.rate;
    if (memory.turned) out.rotation = static_cast<int>(memory.turned->turns) * 90, out.flip_horizontal = memory.turned->flip_h, out.flip_vertical = memory.turned->flip_v;
    return out;
  }
  // A rank that the person reads is the system's own language here.
  static std::string tongue(std::uint32_t rank, const std::string& language) {
    const auto mine = QLocale::system().uiLanguages();
    return rank < 1000 && !mine.isEmpty() ? mine.front().toStdString() : language;
  }

  // ---- After every event

  void tell(Message message) { said_.push_back(effect::Tell{std::move(message)}); }

  // The engine confirms play and pause some time later; here at once, so the
  // difference AtOnce does not show in every scene.
  void acknowledge() {
    if (!opened_ || player_.loading() || player_.nativeSeekInFlight() || engine_->paused == acknowledged_) return;
    acknowledged_ = engine_->paused;
    player_.updatePause(acknowledged_);
    player_.updateIdle(false);
    player_.updateEof(false);
  }

  void settle() {
    // Readers answer through events.
    player_.subtitle_read_.cancel();
    player_.audio_list_->read_.cancel();
    queue_.sibling_read_.cancel();
    queue_.folder_read_.cancel();
    for (int i = 0; i != 4; ++i) app_.sendPostedEvents(), app_.processEvents(), acknowledge();
    if (queue_.sibling_pending_ && listing_ != *queue_.queue_.currentEntry()) said_.push_back(effect::ListFolder{name(listing_ = *queue_.queue_.currentEntry()), true});
    if (!queue_.sibling_pending_) listing_.clear();
    const std::string folder = queue_.folders_.empty() ? "" : queue_.folders_.front().string();
    if (folder != adding_ && !folder.empty()) said_.push_back(effect::ListFolder{name(folder), false});
    adding_ = folder;
    Effects engine;
    if (std::exchange(engine_->stopped, false) && session_ != 0) engine.push_back(effect::StopSession{}), session_ = 0;
    const Settings now = settings();
    if (engine_->opens != opens_) {
      opens_ = engine_->opens;
      player_.prepareRoutedOpenIntent(engine_->source);  // the owner, after its preflight
      held_ = effect::OpenSession{session_ = ++numbers_, source(name(engine_->source)), engine_->opened_at, now};
      told_ = now;
      if (expected_ != held_->source.name) said_.push_back(effect::OpenEntry{held_->source.name}); else engine.push_back(*std::exchange(held_, std::nullopt));
    }
    if (const auto& seek = engine_->seek; seek && seek->request != seek_.request) {
      seek_ = *seek, seek_number_ = ++numbers_;
      if (seek->step) engine.push_back(effect::Step{session_, seek_number_, direction_}); else engine.push_back(effect::Seek{session_, seek_number_, seek->target});
    }
    if (session_ != 0 && opened_ && now != told_) engine.push_back(effect::Apply{session_, told_ = now});
    if (const auto& preview = engine_->preview; preview && preview->request != preview_.request) preview_ = *preview, engine.push_back(effect::Preview{session_, preview_number_ = ++numbers_, preview->target});
    engine.insert(engine.end(), std::make_move_iterator(said_.begin()), std::make_move_iterator(said_.end()));
    said_ = std::move(engine);
  }

  Settings settings() const {
    Settings out{engine_->paused, player_.volume(), player_.muted(), engine_->rate, engine_->pitch, engine_->audio, {engine_->device.device, engine_->device.pinned, device_},
                 shownText(), player_.subtitleDelay(), player_.audioDelay(), picture(), player_.repeats_file_ && !(player_.loopEnd() >= 0)};
    return out;
  }

  // ---- window_manager.cpp: applyPendingResume and what calls it

  void resume() {
    if (!resume_ || player_.loading() || player_.duration() <= 0 || !player_.playing() || player_.position() <= 0) return;
    const double to = *std::exchange(resume_, std::nullopt);
    if (to < 5 || to >= player_.duration() - 5) return void(said_.push_back(effect::SavePosition{name(player_.source()), std::nullopt}));
    player_.seekTo(to);
    resuming_ = to;
  }
  void moved() {
    if (player_.loading() || player_.position() <= 0) return;
    if (resuming_ && player_.position() >= *resuming_ - 0.5) tell(message::Resumed{*std::exchange(resuming_, std::nullopt)});
    resume();
    if (!resume_ && !resuming_) player_.announceRestoredLoop();
  }

  // ---- Commands

  void on(const event::Open& e) {
    make(e.source.name);
    expected_ = e.source.name;
    failing_ = path(e.source.name);
    if (held_ && held_->source.name == e.source.name) {  // the queue has opened it already
      said_.push_back(*std::exchange(held_, std::nullopt));
    } else {
      if (e.memory) settings_.rememberFileMemory(url(e.source.name), toToday(*e.memory));
      opened_ = false;
      QList<QUrl> files{url(e.source.name)};
      for (const auto& each : e.text) make(each), files.push_back(url(each));
      static_cast<void>(files.size() == 1 ? player_.open(files.front()) : player_.openDropped(files));
    }
    resume_ = std::isfinite(e.resume) && e.resume >= 5 ? std::optional(e.resume) : std::nullopt;
    resuming_.reset();
  }
  void on(const event::Close&) {
    if (!player_.hasMedia()) return;
    player_.stop(), player_.finishStopUi(false), opened_ = false;
  }
  void on(const event::Checkpoint&) {}
  void on(const event::Play&) { player_.play(); }
  void on(const event::Pause&) { player_.pause(); }
  void on(const event::Toggle&) { player_.togglePlayPause(); }
  void on(const event::Seek& e) { player_.seekTo(e.to); }
  void on(const event::Skip& e) { player_.seekRelative(e.by); }
  void on(const event::Step& e) { engine_->stepping = true, direction_ = e.direction > 0 ? 1 : -1, player_.stepFrame(e.direction), engine_->stepping = false; }
  void on(const event::Drag& e) {
    if (!std::exchange(dragging_, true)) player_.beginScrub();
    player_.previewSeekTo(e.to);
  }
  void on(const event::DragEnd& e) { dragging_ = false, player_.endScrub(e.to.value_or(player_.position())); }
  void on(const event::GoChapter& e) { chapter(player_.seekToChapter(static_cast<int>(std::min<std::uint32_t>(e.index, INT32_MAX)))); }
  void on(const event::NextChapter&) { chapter(player_.nextChapter()); }
  void on(const event::PreviousChapter&) { chapter(player_.previousChapter()); }
  void chapter(int went) { if (went >= 0) tell(message::Chapter{static_cast<std::uint32_t>(went)}); }
  void on(const event::Volume& e) { player_.setVolume(e.to); }
  void on(const event::Mute& e) { player_.setMuted(e.on); }
  void on(const event::Rate& e) { player_.setRate(e.to); }
  void on(const event::ChooseAudio& e) {
    for (std::size_t i = 0; i != player_.audio_tracks_.size(); ++i) if (player_.audio_tracks_[i].nativeId == e.id) return chosen_ = e.id, player_.selectAudioTrack(static_cast<int>(i));
  }
  void on(const event::ChooseText& e) {
    if (!e.key) return player_.selectSubtitleTrack(-1);
    for (const auto& each : player_.subtitles_->sources()) if (key(each) == *e.key) return player_.selectSubtitleTrack(each.id);
  }
  void on(const event::ToggleText&) { player_.toggleCaptions(); }
  void on(const event::AddText& e) { make(e.path), static_cast<void>(player_.loadSubtitleFile(url(e.path))); }
  void on(const event::TextDelay& e) { player_.setSubtitleDelay(e.to); }
  void on(const event::AudioDelay& e) { player_.setAudioDelay(e.to); }
  void on(const event::Turn& e) { player_.rotateVideo(e.quarters); }
  void on(const event::Flip& e) { player_.flipVideo(e.horizontal); }
  void on(const event::ResetPicture&) { player_.resetVideoTransform(); }
  void on(const event::Deinterlace& e) { player_.setDeinterlace(e.on); }
  void on(const event::LoopKey&) { looped(player_.cycleAbLoop()); }
  void on(const event::LoopPoint& e) { looped(player_.setLoopPoint(e.end, e.at)); }
  void on(const event::LoopRange& e) { looped(player_.setLoop(e.a, e.b)); }
  void on(const event::ClearLoop&) { const bool any = player_.loopStart() >= 0; player_.clearAbLoop(); if (any) looped(0); }
  void looped(int what) { if (player_.hasMedia()) tell(message::Loop{static_cast<LoopChange>(what)}); }
  void on(const event::EditFrom& e) { player_.setTrimIn(e.to); }
  void on(const event::EditTo& e) { player_.setTrimOut(e.to); }
  void on(const event::EditCrop& e) { player_.setCrop(e.crop.x, e.crop.y, e.crop.width, e.crop.height); }
  void on(const event::EditSpeed& e) { player_.setExportSpeed(e.to); }
  void on(const event::EditPitch& e) { player_.setExportPreservePitch(e.keep); }
  void on(const event::EditFormat& e) { player_.setExportFormat(static_cast<int>(e.format)); }

  // ---- Queue

  void on(const event::StopAfter&) {}  // today has no such thing
  void on(const event::Next&) { expected_.clear(), static_cast<void>(queue_.next()); }
  void on(const event::Previous&) { expected_.clear(), static_cast<void>(queue_.previous()); }
  void on(const event::Jump& e) { expected_.clear(), static_cast<void>(queue_.jumpTo(static_cast<int>(std::min<std::uint32_t>(e.index, INT32_MAX)))); }
  void on(const event::QueueOpen& e) {
    QList<QUrl> files;
    for (const auto& each : e.entries) { make(each.name), files.push_back(url(each.name)); for (const auto& text : each.text) make(text), files.push_back(url(text)); }
    expected_.clear(), static_cast<void>(queue_.openUrls(files));
  }
  void on(const event::QueueAdd& e) {
    QList<QUrl> files;
    for (const auto& each : e.names) files.push_back(url(each));
    static_cast<void>(queue_.addUrls(files));
  }
  void on(const event::QueueFolder& e) { queue_.addFolder(QUrl::fromLocalFile(path(e.path))); }
  void on(const event::QueueMove& e) { static_cast<void>(queue_.move(static_cast<int>(e.from), static_cast<int>(e.to))); }
  void on(const event::QueueRemove& e) { expected_.clear(), static_cast<void>(queue_.remove(static_cast<int>(e.index))); }
  void on(const event::QueueClear&) { static_cast<void>(queue_.clear()); }
  void on(const event::QueueShuffle& e) { static_cast<void>(queue_.shuffle(static_cast<quint32>(e.seed))); }
  void on(const event::QueueRepeat& e) { queue_.setRepeatMode(static_cast<int>(e.mode)); }
  void on(const event::QueueRestore& e) {
    std::vector<std::string> names;
    for (const auto& each : e.names) names.push_back(path(each).toStdString());
    queue_.restore(std::move(names), static_cast<int>(e.current));
  }
  void on(const event::Folder& e) {
    std::vector<std::string> names;
    for (const auto& each : e.names) make(each), names.push_back(path(each).toStdString());
    const std::string wanted = path(e.path).toStdString();
    expected_.clear();
    if (queue_.sibling_pending_ && queue_.queue_.currentEntry() && *queue_.queue_.currentEntry() == wanted) {
      queue_.sibling_pending_ = false;
      queue_.adoptScan(queue_.scan_generation_, wanted, std::move(names));
    } else if (!queue_.folders_.empty() && queue_.folders_.front().string() == wanted) {  // as listNextFolder's answer
      queue_.folders_.pop_front();
      if (!queue_.folders_.empty()) queue_.listNextFolder();
      queue_.appendEntries(std::move(names));
      queue_.publish();
    }
  }

  // ---- Jobs are other people's work, and nothing of them is started here

  void on(const event::AskExport&) {}
  void on(const event::ExportTo&) {}
  void on(const event::AskCaptions&) {}
  void on(const event::CaptionsTo&) {}
  void on(const event::AskedNowhere&) {}
  void on(const event::Translate&) {}
  void on(const event::CaptionLanguage& e) { player_.setCaptionLanguage(QString::fromStdString(e.code)); }
  void on(const event::CancelJob&) {}
  void on(const event::MadeTrack&) {}
  void on(const event::JobHeard&) {}
  void on(const event::JobAsks&) {}
  void on(const event::JobEnded&) {}

  // ---- The app

  void on(const event::Prefs& e) {
    if (settings_.atEnd() != static_cast<int>(e.prefs.at_end)) settings_.setAtEnd(static_cast<int>(e.prefs.at_end));
    settings_.setPreservePitch(e.prefs.keep_pitch);
    settings_.setMaximumVolume(e.prefs.maximum_volume);
    settings_.setRememberVolume(e.prefs.remember_volume);
    settings_.setRememberSpeed(e.prefs.remember_rate);
    settings_.setRememberRotation(e.prefs.remember_rotation);
    player_.prefer_accessible_captions_ = e.prefs.captions_for_deaf;
  }
  void on(const event::AtEndChosen& e) { settings_.setAtEnd(static_cast<int>(e.at_end)); }
  void on(const event::Device& e) { expected_ = name(player_.source()), player_.setAudioOutput(QString::fromStdString(device_ = e.device.name), e.device.id); }

  // ---- Answers

  void on(const event::Tracks& e) {
    if (name(player_.source()) != e.source) return;  // not known: empty lists, as the readers give then
    auto& audio = *player_.audio_list_;
    audio.tracks_.clear();
    for (const auto& each : e.audio) audio.tracks_.push_back({each.id, tongue(each.rank, each.language), "", "aac", 2, each.default_});
    audio.ready_ = true;
    std::vector<wam::media::chapters::Chapter> chapters;
    for (const double at : e.chapters) chapters.push_back({static_cast<std::int64_t>(std::llround(at * 1e9)), ""});
    player_.chapters_->setEngineChapters(std::move(chapters));
    std::vector<SubtitleSources::Source> tracks;
    for (const auto& each : e.text) {
      auto& track = tracks.emplace_back();
      track.language = QString::fromStdString(tongue(each.rank, each.language));
      track.defaultFlag = each.default_;
      if (each.for_deaf) track.label = QStringLiteral("SDH");
      track.forcedFlag = each.forced;
      track.matroskaTrack = each.key.id;
      track.codec = wam::media::subtitles::TextCodec::SubRip;
    }
    emit audio.changed();
    player_.reading_subtitles_ = false;  // as refreshSubtitleSources' answer
    player_.listSubtitleSources(true, false, [&] { player_.subtitles_->setEmbeddedTracks(std::move(tracks)); });
    player_.noteFileMemoryChange();
    player_.discovering_sidecars_ = false;
  }
  void on(const event::Beside& e) {
    if (name(player_.source()) != e.source) return;
    for (const auto& each : e.files) make(each.path);
    player_.discovering_sidecars_ = false;
    player_.sidecars_attached_for_.clear();
    player_.attachSidecarSubtitles();
    for (int i = 0; i != 400 && player_.discovering_sidecars_; ++i) app_.processEvents(), QThread::msleep(1);
  }
  void on(const event::TextUnreadable&) {}

  // ---- What the engine says, as native_playback_owner.mm passes it on

  bool current(std::uint64_t session) const { return session != 0 && session == session_; }
  void on(const event::Opened& e) {
    if (!current(e.session)) return;
    wam::qt::NativeEngineHost& host = player_;
    auto descriptor = std::make_shared<wam::media::MediaSourceDescriptor>();
    descriptor->selectedAudio = e.facts.audio;
    if (e.facts.audio) {
      auto& sound = descriptor->tracks.emplace_back();
      sound.id = *e.facts.audio, sound.kind = wam::media::MediaTrackKind::Audio, sound.audio.emplace();
    }
    if (e.facts.stored_width != 0) {
      auto& picture = descriptor->tracks.emplace_back();
      picture.id = 1000, picture.video.emplace();
      picture.video->codedWidth = e.facts.stored_width, picture.video->codedHeight = e.facts.stored_height;
      picture.video->rotationDegrees = static_cast<decltype(picture.video->rotationDegrees)>(e.facts.turns * 90);
      descriptor->selectedVideo = picture.id;
    }
    engine_->descriptor = std::move(descriptor);
    host.updateSource(engine_->source);
    host.updateMediaTitle(QFileInfo(engine_->source.toLocalFile()).fileName());
    host.updateNativeSeekCeiling(e.facts.last);
    host.updateDuration(e.facts.duration);
    host.updateVideoFacts({static_cast<std::int64_t>(e.facts.width), 1}, {static_cast<std::int64_t>(e.facts.height), 1}, e.facts.hdr);
    host.updatePause(true), host.updateIdle(false), host.updateEof(false);
    host.setLastError({});
    opened_ = engine_->ready = true;
    expected_ = name(engine_->source);
    host.updateLoading(false), host.updateIdle(false), host.updateEof(false);
    acknowledged_ = true;
    acknowledge();
    host.publishNativeMainPosition(e.at);
    moved();
  }
  void on(const event::Listed&) {}
  void on(const event::AudioIs&) {}
  void on(const event::Length& e) { if (current(e.session)) player_.updateDuration(e.duration); }
  void on(const event::SawCaptions& e) { if (current(e.session) && !player_.subtitles_->hasClosedCaptionsSource()) player_.subtitles_->addClosedCaptionsSource(); }
  void on(const event::At& e) {
    if (!current(e.session) || !opened_ || !std::isfinite(e.seconds)) return;
    player_.publishNativeMainPosition(e.seconds);
    if (e.left > 0) player_.publishNativeFrameGeometry(e.seconds, e.left);
    moved();
  }
  void on(const event::SeekDone& e) {
    if (!current(e.session) || e.seek != seek_number_) return;
    wam::media::native_playback::CommitReady ready{};
    ready.gesture = {seek_.gesture}, ready.request = {seek_.request}, ready.targetSeconds = seek_.target;
    player_.nativeCommitReady(ready);
    player_.updateIdle(false), player_.updateEof(false);
    player_.updatePosition(e.seconds);
    acknowledged_ = !engine_->paused;  // it lands paused, goes on, and confirms that
    acknowledge();
    moved();
  }
  void on(const event::SeekFailed& e) { if (current(e.session) && e.seek == seek_number_) player_.nativeCommitFailed(seek_.gesture, seek_.request); }
  void on(const event::PreviewDone& e) {
    if (!current(e.session) || e.seek != preview_number_) return;
    wam::media::native_playback::PreviewPresented drawn{};
    drawn.gesture = {preview_.gesture}, drawn.request = {preview_.request}, drawn.actualPresentationTimeSeconds = preview_.target;
    player_.nativePreviewPresented(drawn);
  }
  void on(const event::Ended& e) {
    if (!current(e.session) || !opened_) return;
    expected_ = name(player_.source());
    const auto opens = engine_->opens;
    player_.updatePosition(player_.duration());
    player_.updatePause(true), player_.updateIdle(true), player_.updateEof(true);
    acknowledged_ = engine_->paused = true;
    for (int i = 0; i != 4; ++i) app_.sendPostedEvents(), app_.processEvents();
    if (engine_->opens != opens) expected_.clear();
  }
  void on(const event::Failed& e) {
    if (!current(e.session)) return;
    session_ = 0;
    opened_ = engine_->up = engine_->ready = false;
    player_.failOpen(QString::fromStdString(e.reason));
  }

  QGuiApplication& app_;
  QTemporaryDir folder_;
  wam::StateStore store_;
  wam::qt::AppSettings settings_;
  PlayerController player_;
  wam::qt::PlayQueueController queue_{player_, settings_};
  Engine* engine_;
  Effects said_;
  Settings told_;
  std::string device_{"auto"}, expected_, listing_, adding_;
  QString failing_;
  std::optional<effect::OpenSession> held_;
  Engine::Asked seek_{}, preview_{};
  std::uint64_t numbers_{0}, session_{0}, opens_{0}, seek_number_{0}, preview_number_{0};
  std::optional<double> resume_, resuming_;
  bool opened_{false}, acknowledged_{true}, dragging_{false};
  std::int32_t direction_{1};
  std::uint64_t chosen_{0};  // the audio track that was asked for
};

template <class T> std::int64_t give(const T& value, std::uint8_t* into, std::size_t room) {
  const Bytes bytes = pack(value);
  if (bytes.size() > room) return -static_cast<std::int64_t>(bytes.size()) - 1;
  std::copy(bytes.begin(), bytes.end(), into);
  return static_cast<std::int64_t>(bytes.size()) + 1;
}
Today& of(std::uint64_t core) { return *reinterpret_cast<Today*>(core); }  // NOLINT: a handle

}  // namespace

extern "C" {
std::uint64_t app_core_new() { return reinterpret_cast<std::uint64_t>(new Today); }
std::int64_t app_core_send(std::uint64_t core, const std::uint8_t* event, std::size_t length, std::uint8_t* into, std::size_t room) {
  const auto read = unpack<Event>({event, length});
  return read ? give(of(core).send(*read), into, room) : APP_CORE_UNREADABLE;
}
std::int64_t app_core_show(std::uint64_t core, std::uint8_t* into, std::size_t room) { return give(of(core).view(), into, room); }
std::int32_t app_core_free(std::uint64_t core) { return delete &of(core), 1; }
// For `cost`: the calls that the engine got, and how many of them changed nothing.
void app_core_calls(std::uint64_t core, std::uint32_t* calls, std::uint32_t* same) { of(core).calls(calls, same); }
}
