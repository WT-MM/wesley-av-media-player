#!/usr/bin/env python3
"""record.py <copy of the repository>: puts the taps of recorder.hpp into it.

  git archive HEAD | tar -x -C <copy>; python3 -I record.py <copy>

Then build the app there and run it with APP_CORE_TAPE=<folder>. `check`
plays a tape: first on today.dylib with answers=<file>, which fills in what
today's controllers answer, then on a core.
"""
import re
import runpy
import shutil
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
NONE = 'std::nullopt'
NAME = '::wam::tape::Tape::name'
SESSION = '::wam::tape::Tape::only().session'


def ev(text):
    return f'::app_core::Event(::wam::tape::event::{text})'


def names(items, event):
    return f'[&] {{ std::vector<std::string> names; for (const auto &each : {items}) names.push_back({NAME}(each)); return {ev(event)}; }}()'


# file: {start of a function: the event it stands for, or NONE: then what it
# calls inside is told by nobody}
TAPS = {
    'src/qt/player_controller.cpp': {
        'void PlayerController::play()': ev('Play{}'),
        'void PlayerController::pause()': ev('Pause{}'),
        'void PlayerController::togglePlayPause()': ev('Toggle{}'),
        'void PlayerController::stop()': ev('Close{}'),
        'void PlayerController::seekTo(double seconds)': ev('Seek{seconds}'),
        'void PlayerController::seekRelative(double seconds)': ev('Skip{seconds}'),
        'void PlayerController::previewSeekTo(double seconds)': ev('Drag{seconds}'),
        'void PlayerController::setMuted(bool muted)': ev('Mute{muted}'),
        'void PlayerController::setVolume(double volume)': ev('Volume{volume}'),
        'void PlayerController::setRate(double rate)': ev('Rate{rate}'),
        'void PlayerController::setCaptionsVisible(bool visible)': f'visible != captionsVisible() ? std::optional({ev("ToggleText{}")}) : {NONE}',
        'void PlayerController::setSubtitleDelay(double seconds)': ev('TextDelay{seconds}'),
        'bool PlayerController::loadSubtitleFile(const QUrl &file)': ev(f'AddText{{{NAME}(file)}}'),
        'void PlayerController::clearAbLoop()': ev('ClearLoop{}'),
        'int PlayerController::cycleAbLoop()': ev('LoopKey{}'),
        'int PlayerController::setLoopPoint(bool end, double seconds)': ev('LoopPoint{end, seconds}'),
        'int PlayerController::setLoop(double start, double end)': ev('LoopRange{start, end}'),
        'int PlayerController::nextChapter()': ev('NextChapter{}'),
        'int PlayerController::previousChapter()': ev('PreviousChapter{}'),
        'int PlayerController::seekToChapter(int index)': ev('GoChapter{static_cast<std::uint32_t>(index)}'),
        'void PlayerController::setTrimIn(double seconds)': ev('EditFrom{seconds}'),
        'void PlayerController::setTrimOut(double seconds)': ev('EditTo{seconds}'),
        'void PlayerController::setExportSpeed(double speed)': ev('EditSpeed{speed}'),
        'void PlayerController::setExportPreservePitch(bool preserve)': ev('EditPitch{preserve}'),
        'void PlayerController::setExportFormat(int format)': ev('EditFormat{static_cast<::app_core::Format>(format)}'),
        'void PlayerController::setCrop(double x, double y, double width, double height)': ev('EditCrop{::app_core::Crop{x, y, width, height}}'),
        'void PlayerController::nativeCommitReady( const ::wam::media::native_playback::CommitReady &ready)': ev(f'SeekDone{{{SESSION}, ready.request.value, ready.targetSeconds}}'),
        'void PlayerController::nativeCommitFailed(std::uint64_t gesture, std::uint64_t request) noexcept': ev(f'SeekFailed{{{SESSION}, request}}'),
        'void PlayerController::nativePreviewPresented( const ::wam::media::native_playback::PreviewPresented &presented)': ev(f'PreviewDone{{{SESSION}, ::wam::tape::Tape::kPreviews + presented.request.value}}'),
        'void PlayerController::nativePreviewFailed( const ::wam::media::native_playback::PreviewFailed &failed)': ev(f'PreviewDone{{{SESSION}, ::wam::tape::Tape::kPreviews + failed.request.value}}'),
        'void PlayerController::publishNativeMainPosition(double position)': f'::wam::tape::Tape::only().opened ? std::optional({ev(f"At{{{SESSION}, position, nativePictureLeft()}}")}) : {NONE}',
        'void PlayerController::updateEof(bool eof_reached)': f'eof_reached && !eof_reached_ && ::wam::tape::Tape::only().opened ? std::optional({ev(f"Ended{{{SESSION}}}")}) : {NONE}',
        'void PlayerController::failOpen(const QString &error)': ev(f'Failed{{{SESSION}, "failed"}}'),
        'void PlayerController::updateSource(const QUrl &source)': NONE,
        'void PlayerController::finishStopUi(bool stop_compatibility_engine)': NONE,
        'void PlayerController::prepareRoutedOpenIntent(const QUrl &source)': NONE,
        'void PlayerController::updateDuration(double duration)': NONE,
        'void PlayerController::setMaximumVolume(double maximum)': NONE,
        'void PlayerController::bindSettings(const AppSettings &settings)': NONE,
        'void PlayerController::checkAbLoop()': NONE,
    },
    'src/qt/player_controller_audio.cpp': {
        'void PlayerController::setAudioDelay(double seconds)': ev('AudioDelay{seconds}'),
        'void PlayerController::setAudioOutput(const QString &mpvDevice, std::uint32_t nativeDevice)':
            ev('Device{::app_core::Device{nativeDevice, mpvDevice != QLatin1String("auto"), mpvDevice == QLatin1String("auto") ? "auto" : "dac"}}'),
        'void PlayerController::selectAudioTrack(int index)': f'index >= 0 && index < static_cast<int>(audio_tracks_.size()) ? std::optional({ev("ChooseAudio{::wam::tape::Tape::only().asked.emplace(nativeRouteActive() ? audio_tracks_[static_cast<std::size_t>(index)].nativeId : ::wam::tape::Tape::only().audioNumber(audio_tracks_[static_cast<std::size_t>(index)].mpvAid))}")}) : {NONE}',
    },
    'src/qt/player_controller_video_transform.cpp': {
        'void PlayerController::rotateVideo(int quarterTurns)': ev('Turn{quarterTurns}'),
        'void PlayerController::flipVideo(bool horizontal)': ev('Flip{horizontal}'),
        'void PlayerController::resetVideoTransform()': ev('ResetPicture{}'),
        'void PlayerController::setDeinterlace(bool enabled)': ev('Deinterlace{enabled}'),
    },
    'src/qt/play_queue_controller.cpp': {
        'bool PlayQueueController::next()': ev('Next{}'),
        'bool PlayQueueController::previous()': ev('Previous{}'),
        'bool PlayQueueController::jumpTo(int index)': ev('Jump{static_cast<std::uint32_t>(index)}'),
        'bool PlayQueueController::move(int from, int to)': ev('QueueMove{static_cast<std::uint32_t>(from), static_cast<std::uint32_t>(to)}'),
        'bool PlayQueueController::remove(int index)': ev('QueueRemove{static_cast<std::uint32_t>(index)}'),
        'bool PlayQueueController::clear()': ev('QueueClear{}'),
        'bool PlayQueueController::shuffle(quint32 seed)': ev('QueueShuffle{seed}'),
        'void PlayQueueController::setRepeatMode(int mode)': ev('QueueRepeat{static_cast<::app_core::Repeat>(mode)}'),
        'int PlayQueueController::addUrls(const QList<QUrl> &urls)': names('urls', 'QueueAdd{names}'),
        'void PlayQueueController::addFolder(const QUrl &folder)': ev(f'QueueFolder{{{NAME}(folder)}}'),
        'void PlayQueueController::restore(std::vector<std::string> entries, int current)': names('entries', 'QueueRestore{names, static_cast<std::uint32_t>(current)}'),
        'void PlayQueueController::adoptScan(quint64 generation, const std::string &path, std::vector<std::string> entries)': names('entries', f'Folder{{{NAME}(path), names}}'),
        'bool PlayQueueController::openUrls(const QList<QUrl> &urls)':
            f'[&] {{ std::vector<::app_core::QueueEntry> entries; for (const QUrl &each : urls) entries.push_back({{{NAME}(each), {{}}}}); return {ev("QueueOpen{entries}")}; }}()',
    },
}
SIZE = ('static_cast<double>(exact_video_display_size_.{0}.numerator) / std::max(1.0, static_cast<double>(exact_video_display_size_.{0}.denominator))')
# file: (text that is there once, where, what is put there)
PLACES = {
    'src/qt/player_controller.cpp': [
        ('bool PlayerController::open(const QUrl &source) {\n', 'after', f'''  TAPE_MINE(this) if (settings_) tape.settings({{static_cast<::app_core::AtEnd>(settings_->atEnd()), preserve_pitch_, maximum_volume_, settings_->rememberVolume(), settings_->rememberSpeed(), settings_->rememberRotation(), prefer_accessible_captions_, "", false}});
  const ::wam::tape::Tape::Opening tape_open(this, {ev('Open{::wam::tape::Tape::source(source), ::wam::tape::Tape::memory(settings_ ? settings_->fileMemory(source) : std::nullopt), 0, {}}')});
'''),
        ('    const bool accepted = native_->open(source, 0.0, false, preferred_audio);\n', 'after', '    TAPE_MINE(this) if (accepted) tape.opening(source, 0.0, preferred_audio);\n'),
        ('void PlayerController::beginScrub() {\n', 'after', f'  TAPE_MINE(this) tape.dragging = true;\n  TAPE_IN(this, {ev("Drag{position_}")});\n'),
        ('void PlayerController::endScrub(double seconds) {\n', 'after', f'''  const bool tape_drag = std::exchange(::wam::tape::Tape::only().dragging, false);
  TAPE_IN(this, tape_drag ? {ev('DragEnd{seconds}')} : {ev('Seek{seconds}')});
'''),
        ('void PlayerController::stepFrame(int direction) {\n', 'after', f'''  TAPE_IN(this, {ev('Step{direction}')});
  ::wam::tape::Tape::only().step = direction > 0 ? 1 : -1;
  const auto tape_step = qScopeGuard([] {{ ::wam::tape::Tape::only().step = 0; }});
'''),
        ('void PlayerController::selectSubtitleTrack(int id) {\n', 'after', f'''  TAPE_IN(this, [&]() -> std::optional<::app_core::Event> {{
    const auto *track = subtitles_ ? subtitles_->find(id) : nullptr;
    if (!track) return {ev('ChooseText{}')};
    if (track->generatedCues) return std::nullopt;
    if (track->closedCaptions) return {ev('ChooseText{::app_core::TrackKey{::app_core::Origin::Captions, 0, ""}}')};
    if (const std::uint64_t own = track->mpvSid && !nativeRouteActive() && track->origin == SubtitleSources::Origin::Embedded ? ::wam::tape::Tape::only().textNumber(track->mpvSid) : track->matroskaTrack ? track->matroskaTrack : track->mp4Track)
      return {ev('ChooseText{::app_core::TrackKey{::app_core::Origin::File, own, ""}}')};
    return {ev('ChooseText{::app_core::TrackKey{::app_core::Origin::Beside, 0, ' + NAME + '(track->filePath.string())}}')};
  }}());
'''),
        ('void PlayerController::updateLoading(bool loading) {\n', 'after', f'''  std::optional<::app_core::Event> tape_opened;
  TAPE_MINE(this) if (!loading && std::holds_alternative<MediaOpening>(media_phase_)) {{
    const bool tape_mpv = !nativeRouteActive();
    const auto descriptor = native_ ? native_->mediaDescriptor() : nullptr;
    const std::optional<std::uint64_t> tape_audio = descriptor && descriptor->selectedAudio ? std::optional<std::uint64_t>(*descriptor->selectedAudio) : std::nullopt;
    tape.opened = false;
    if (tape_mpv) tape.listed(mpv_.intProperty("track-list/count").value_or(0), TAPE_TRACKS(mpv_), chapters_->starts());
    tape.opened = true;
    tape_opened = {ev('Opened{tape.session, 1, position_, {tape_mpv ? ::app_core::Engine::Mpv : ::app_core::Engine::Native, duration_, native_seek_ceiling_, ' + SIZE.format('width') + ', ' + SIZE.format('height') + ', 0, 0, 0, video_hdr_, tape_mpv && tape.audioNumber(mpv_.currentTrackId("aid")) ? std::optional(tape.audioNumber(mpv_.currentTrackId("aid"))) : tape_audio, tape.asked, tape_mpv, tape_mpv, tape_mpv, tape_mpv}}')};
  }}
  TAPE_IN(this, tape_opened);
  TAPE_MINE(this) if (tape_opened && !nativeRouteActive()) tape.listed(mpv_.intProperty("track-list/count").value_or(0), TAPE_TRACKS(mpv_), chapters_->starts());
'''),
        ('void PlayerController::adoptNativeCommit(const NativeSeekIntent &intent) {\n', 'after', '  TAPE_MINE(this) tape.seek(intent.request, intent.target, tape.step);\n'),
        ('  switch (owner.previewFrame(intent.target, intent.gesture, intent.request)) {\n  case NativeEngine::PreviewDisposition::Accepted:\n', 'after', '    ::wam::tape::Tape::only().preview(intent.request, intent.target);\n'),
        ('  for (const auto &[original, place] : originals)\n    if (const auto *track', 'before', '''  TAPE_MINE(this) if (native) tape.tracks(source_, audio_list_->tracks(), subtitles_->sources(), chapters_->starts());
  TAPE_IN(this, std::nullopt);
'''),
        ('    bool selected = false;\n    for (const auto &sidecar : sidecars) {', 'before', f'''    std::vector<::app_core::BesideFile> tape_files;
    for (const auto &sidecar : sidecars) tape_files.push_back({{{NAME}(sidecar.string()), SubtitleSources::sameStem(sidecar, media)}});
    TAPE_IN(this, {ev('Beside{' + NAME + '(source_), tape_files}')});
'''),
        ('QByteArrayLiteral("relative+exact")});', 'instead', 'QByteArrayLiteral("relative+exact")}, ::wam::tape::Tape::only().tagged(::wam::tape::Tape::kSeek, std::clamp(position_ + seconds, 0.0, duration_ > 0 ? duration_ : position_ + std::abs(seconds))));'),
        ('QByteArrayLiteral("frame-back-step")});', 'instead', 'QByteArrayLiteral("frame-back-step")}, ::wam::tape::Tape::only().tagged(::wam::tape::Tape::kStep, direction));'),
        ('    subtitles_->addClosedCaptionsSource();\n', 'before', f'    TAPE_IN(this, {ev("SawCaptions{" + SESSION + "}")});\n'),
    ],
    'src/qt/mpv_engine.cpp': [
        ('  setPropertyAsync("time-pos", MPV_FORMAT_DOUBLE, &value);\n', 'instead', '''  if (const ReadyMpvClient client = readyMpvClient(core.get()))
    client.api->mpv_set_property_async(client.handle, ::wam::tape::Tape::only().tagged(::wam::tape::Tape::kSeek, target), "time-pos", MPV_FORMAT_DOUBLE, &value);
'''),
        ('  const int result = sendCommand({QByteArrayLiteral("seek"),\n', 'before', '''  static_cast<void>(::wam::tape::Tape::only().tagged(exact ? ::wam::tape::Tape::kSeek : ::wam::tape::Tape::kPreview, target));
  ::wam::tape::Tape::only().tag(reply_userdata);
'''),
        ('    if (!event || event->event_id == MPV_EVENT_NONE)\n      break;\n', 'after', '''    ::wam::tape::Tape::only().mpv(event->event_id, event->reply_userdata, event->error, [&] {
      double place = 0;
      core->api().mpv_get_property(core->handle(), "time-pos", MPV_FORMAT_DOUBLE, &place);
      return place;
    });
'''),
        ('  if (!acceptsPlaybackObservation())\n    return;\n  host_.updatePosition(value);\n', 'before', '  if (acceptsPlaybackObservation()) ::wam::tape::Tape::only().mpvAt(value);\n'),
        ('  lineage.selected_audio_track_id = audio_track_id >= 0 ? audio_track_id : -1;\n', 'after', '  ::wam::tape::Tape::only().mpvAudio(audio_track_id);\n'),
        ('      case ObservedProperty::TrackListCount:\n', 'after', '        ::wam::tape::Tape::only().listed(intProperty("track-list/count").value_or(0), TAPE_TRACKS(*this), {});\n'),
    ],
    'src/qt/player_controller_audio.cpp': [
        ('  // The new session starts paused whatever was asked of it: until it reports\n', 'before', '  TAPE_MINE(this) tape.opening(source_, at, nativeId != 0 ? std::optional(nativeId) : std::nullopt);\n'),
        ('  const std::vector<AudioTrackInfo> &file = audio_list_->tracks();\n', 'after', '''  TAPE_MINE(this) if (nativeRouteActive() && audio_list_->ready() && subtitle_list_built_ && subtitle_list_built_->source == source_) tape.tracks(source_, file, subtitles_->sources(), chapters_->starts());
'''),
    ],
}


def main():
    root = Path(sys.argv[1]).resolve()
    for name in ('codec.hpp', 'codec.cpp'):
        shutil.copy(HERE.parent / name, root / 'src' / name)
    shutil.copy(HERE / 'recorder.hpp', root / 'src/qt/recorder.hpp')
    sys.argv = ['schema.py', str(root / 'src')]
    runpy.run_path(str(HERE.parent / 'schema.py'), run_name='__main__')
    (root / 'src/messages.blood').unlink()
    for file in dict.fromkeys([*TAPS, *PLACES]):
        taps = TAPS.get(file, {})
        path = root / file
        text = path.read_text()
        for place, side, new in PLACES.get(file, []):
            if text.count(place) != 1:
                sys.exit(f'{file}: {text.count(place)} times: {place[:90]!r}')
            text = text.replace(place, {'after': place + new, 'before': new + place, 'instead': new}[side])
        who = '&player_' if 'queue' in file else 'this'
        for start, what in taps.items():
            pattern = r'\s*'.join(re.escape(word) for word in start.split()) + r'\s*\{'
            found = list(re.finditer(pattern, text))
            if len(found) != 1:
                sys.exit(f'{file}: {len(found)} times: {start}')
            at = found[0].end()
            text = text[:at] + f'\n  TAPE_IN({who}, {what});\n' + text[at:]
        first = text.index('#include ')
        path.write_text(text[:first] + '#include "qt/recorder.hpp"\n#include "qt/chapter_list.hpp"\n#include <QScopeGuard>\n' + text[first:])
    cmake = root / 'cmake/WamApp.cmake'
    text = cmake.read_text()
    assert text.count('set(WAM_APP_SOURCES\n') == 1
    cmake.write_text(text.replace('set(WAM_APP_SOURCES\n', 'set(WAM_APP_SOURCES\n  src/codec.cpp\n'))


if __name__ == '__main__':
    main()
