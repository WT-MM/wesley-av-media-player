#!/usr/bin/env python3
"""The messages of CONTRACT.md. Writes messages.hpp and messages.blood.

Wire format, which is what Blood's `@derive(bind.Pack)` gives: an enum is one
byte, its place in the list, then its fields; u32 and u64 are ULEB128; f64 is 8
bytes, little-endian; bool and Option are one byte 0 or 1, then the value; str
and Vec are a count, then the bytes or items; a struct is its fields in order.
"""
import re
import sys
from pathlib import Path

SCHEMA = r'''
// --- Files and tracks
struct Source { name: str, local: bool, folder: bool }   // folder: its neighbours may follow it
enum Origin { File, Beside, Made, Captions }
struct TrackKey { origin: Origin, id: u64, path: str }   // id: File and Made; path: Beside
struct AudioTrack { id: u64, default: bool, rank: u32, language: str }
struct TextTrack { key: TrackKey, default: bool, forced: bool, for_deaf: bool, bitmap: bool, rank: u32, language: str }
struct BesideFile { path: str, exact: bool }
struct Span { a: f64, b: f64 }
enum Loop { None, From { a: f64 }, Between { a: f64, b: f64 } }
struct TrackPlace { id: u64, place: u32 }                // id 0: an older WAM wrote it
enum TextMemory { Unset, Off, File { track: TrackPlace }, Beside { path: str }, Captions }
struct Turned { turns: u32, flip_h: bool, flip_v: bool }
struct Memory { audio: Option<TrackPlace>, text: TextMemory, text_delay: f64, loop: Option<Span>, volume: Option<f64>, rate: Option<f64>, turned: Option<Turned> }

// --- What an engine is told
struct Device { id: u32, pinned: bool, name: str }
struct Picture { turns: u32, flip_h: bool, flip_v: bool, deinterlace: bool }
struct Settings { paused: bool, volume: f64, muted: bool, rate: f64, keep_pitch: bool, audio: Option<u64>, device: Device, text: Option<TrackKey>, text_delay: f64, audio_delay: f64, picture: Picture, repeat: bool }

// --- What an engine is
enum Engine { Native, Mpv }
struct Facts { engine: Engine, duration: f64, last: f64, width: f64, height: f64, stored_width: u32, stored_height: u32, turns: u32, hdr: bool, audio: Option<u64>, audio_asked: Option<u64>, live: bool, delays_audio: bool, deinterlaces: bool, repeats: bool }

// --- Export, captions, translation
enum Format { Mp4H264, Mp4Hevc, WebmVp9, MkvCopy, Gif }
struct Crop { x: f64, y: f64, width: f64, height: f64 }
struct ExportOrder { source: Source, from: f64, to: f64, speed: f64, keep_pitch: bool, crop: Crop, picture: Picture, format: Format, audio: Option<u64> }
struct CaptionOrder { source: Source, duration: f64, audio: Option<u64>, language: str, translate_to: str }
struct TranslateOrder { source: Source, text: TrackKey, language: str, to: str }
enum JobEnd { Done { path: str }, Cancelled, Failed { reason: str } }
enum Question { Engine, LanguagePack }
enum AtEnd { Stop, Next, Loop }
enum Repeat { Off, One, All }
struct Prefs { at_end: AtEnd, keep_pitch: bool, maximum_volume: f64, remember_volume: bool, remember_rate: bool, remember_rotation: bool, captions_for_deaf: bool, translate_to: str, translates: bool }
struct QueueEntry { name: str, text: Vec<str> }          // text: subtitle files dropped with it

// --- In
enum Event {
  // The window and its file
  Open { source: Source, memory: Option<Memory>, resume: f64, text: Vec<str> }
  Close
  Checkpoint
  // Transport
  Play
  Pause
  Toggle
  Seek { to: f64 }
  Skip { by: f64 }
  Step { direction: i32 }
  Drag { to: f64 }
  DragEnd { to: Option<f64> }
  GoChapter { index: u32 }
  NextChapter
  PreviousChapter
  // Levels
  Volume { to: f64 }
  Mute { on: bool }
  Rate { to: f64 }
  // Tracks
  ChooseAudio { id: u64 }
  ChooseText { key: Option<TrackKey> }
  ToggleText
  AddText { path: str }
  TextDelay { to: f64 }
  AudioDelay { to: f64 }
  // Picture
  Turn { quarters: i32 }
  Flip { horizontal: bool }
  ResetPicture
  Deinterlace { on: bool }
  // Loop
  LoopKey
  LoopPoint { end: bool, at: f64 }
  LoopRange { a: f64, b: f64 }
  ClearLoop
  // Quick Edit
  EditFrom { to: f64 }
  EditTo { to: f64 }
  EditCrop { crop: Crop }
  EditSpeed { to: f64 }
  EditPitch { keep: bool }
  EditFormat { format: Format }
  // Queue
  Next
  Previous
  Jump { index: u32 }
  QueueOpen { entries: Vec<QueueEntry> }
  QueueAdd { names: Vec<str> }
  QueueFolder { path: str }
  QueueMove { from: u32, to: u32 }
  QueueRemove { index: u32 }
  QueueClear
  QueueShuffle { seed: u64 }
  QueueRepeat { mode: Repeat }
  QueueRestore { names: Vec<str>, current: u32 }
  StopAfter { on: bool }
  // Jobs
  AskExport
  ExportTo { path: str }
  AskCaptions
  CaptionsTo { path: str }
  AskedNowhere
  Translate { to: str }
  CaptionLanguage { code: str }
  CancelJob
  // The app
  Prefs { prefs: Prefs }
  AtEndChosen { at_end: AtEnd }
  Device { device: Device }
  // Answers to effects
  Tracks { source: str, known: bool, audio: Vec<AudioTrack>, text: Vec<TextTrack>, chapters: Vec<f64> }
  Beside { source: str, files: Vec<BesideFile> }
  Folder { path: str, names: Vec<str> }
  TextUnreadable { key: TrackKey }
  MadeTrack { job: u64, track: u64, path: str, language: str, complete: bool }
  JobHeard { job: u64, language: str }
  JobAsks { job: u64, question: Question }
  JobEnded { job: u64, end: JobEnd }
  // Engine reports
  Opened { session: u64, entry: u32, at: f64, facts: Facts }
  Listed { session: u64, audio: Vec<AudioTrack>, text: Vec<TextTrack>, chapters: Vec<f64> }
  AudioIs { session: u64, asked: Option<u64>, id: Option<u64> }
  SawCaptions { session: u64 }
  At { session: u64, seconds: f64, left: f64 }
  SeekDone { session: u64, seek: u64, seconds: f64 }
  SeekFailed { session: u64, seek: u64 }
  PreviewDone { session: u64, seek: u64 }
  Ended { session: u64, at: f64 }
  Length { session: u64, duration: f64 }
  Failed { session: u64, reason: str }
}

// --- Out
enum LoopChange { Cleared, Started, Set, TooShort, Kept }
enum Why { NoFile, Busy, EmptySelection, TooLarge { width: u32, height: u32, limit: u32 }, NoText, Bitmap, LiveCaptions, NoTranslator, SameLanguage }
enum Message {
  OpenFailed { source: str, reason: str }
  Resumed { seconds: f64 }
  Loop { change: LoopChange }
  AudioNow { id: u64 }
  AudioRefused { id: u64 }
  TextUnreadable { key: TrackKey }
  VolumeLowered
  Refused { why: Why }
  Chapter { index: u32 }
  JobEnded { source: str, here: bool, end: JobEnd }
}
enum Effect {
  // To the engine, in this order
  StopSession
  OpenSession { session: u64, source: Source, at: f64, settings: Settings }
  Seek { session: u64, seek: u64, to: f64 }
  Step { session: u64, seek: u64, direction: i32 }
  Apply { session: u64, settings: Settings }
  Preview { session: u64, seek: u64, to: f64 }
  // To the rest of the app
  SaveMemory { source: str, memory: Memory }
  SavePosition { source: str, seconds: Option<f64> }
  OpenEntry { name: str }
  ReadTracks { source: str }
  ReadBeside { source: str, also: str }
  ListFolder { path: str, neighbours: bool }
  AskWhere { captions: bool }
  StartExport { job: u64, order: ExportOrder, path: str }
  StartCaptions { job: u64, track: u64, translated: Option<u64>, order: CaptionOrder, path: str }
  StartTranslation { job: u64, track: u64, order: TranslateOrder }
  CancelJob { job: u64 }
  Ask { job: u64, question: Question }
  Tell { message: Message }
}

// --- What QML shows
enum Phase { Opening, Reopening, Ready }
enum JobKind { Export, Captions, Translation }
struct Shown {
  source: Source, phase: Phase, engine: Option<Engine>, entry: u32
  playing: bool, ended: bool, stop_after: bool, position: f64, duration: f64, width: f64, height: f64, hdr: bool
  audio: Option<u64>, audio_wanted: Option<u64>, audio_tracks: Vec<AudioTrack>
  text: Option<TrackKey>, text_tracks: Vec<TextTrack>, text_delay: f64
  audio_delay: f64, can_delay_audio: bool, can_deinterlace: bool
  chapters: Vec<f64>, chapter: Option<u32>, loop: Loop, picture: Picture
  edit_from: f64, edit_to: Option<f64>, edit_speed: f64, edit_pitch: bool, crop: Crop, copies: bool, obstacle: Option<Why>
  caption_language: str, heard_language: str, translate_obstacle: Option<Why>
}
struct View {
  file: Option<Shown>, volume: f64, muted: bool, rate: f64, format: Format
  queue: Vec<str>, current: u32, next: bool, previous: bool, repeat: Repeat, folder_queue: bool, listing: bool
  job: Option<JobKind>, asking: bool
}
'''

CPP = {'u32': 'std::uint32_t', 'i32': 'std::int32_t', 'u64': 'std::uint64_t', 'f64': 'double', 'bool': 'bool', 'str': 'std::string'}
KEYWORDS = {'default', 'from'}  # not allowed as a field in C++, or in Blood


def parse(text):
    text = re.sub(r'//[^\n]*', '', text)
    items = []
    for kind, name, body in re.findall(r'(struct|enum) (\w+) \{((?:[^{}]|\{[^{}]*\})*)\}', text):
        if kind == 'struct':
            items.append((kind, name, fields(body)))
        else:
            variants = [(v, fields(f) if f else []) for v, f in re.findall(r'(\w+)(?: \{([^{}]*)\})?', body)]
            items.append((kind, name, variants))
    return items


def fields(body):
    return re.findall(r'(\w+): ([\w<>]+)', body)


def cpp_type(t):
    m = re.fullmatch(r'(Vec|Option)<(.+)>', t)
    if m:
        return ('std::vector<' if m[1] == 'Vec' else 'std::optional<') + cpp_type(m[2]) + '>'
    return CPP.get(t, t)


def cpp_name(n):
    return n + '_' if n == 'default' else n


def write_cpp(items):
    out = ['// Written by schema.py. Do not edit.', '#pragma once', '', '#include <cstdint>', '#include <optional>',
           '#include <string>', '#include <variant>', '#include <vector>', '', 'namespace app_core {', '']
    plain = {n for k, n, v in items if k == 'enum' and not any(f for _, f in v)}
    zero = lambda t: '{}' if t not in ('std::string',) and not t.startswith('std::vector') and not t.startswith('std::optional') else ''

    def struct(name, fs, indent=''):
        body = [f'{indent}  {cpp_type(t)} {cpp_name(n)}{zero(cpp_type(t))};' for n, t in fs]
        members = ', '.join(cpp_name(n) for n, _ in fs)
        each = [f'{indent}  template <class F> static void each(F&& f) {{ f(' + ', '.join(f'"{n}", &{name}::{cpp_name(n)}' for n, _ in fs) + '); }' if fs
                else f'{indent}  template <class F> static void each(F&& f) {{ f(); }}']
        return [f'{indent}struct {name} {{'] + body + [f'{indent}  bool operator==(const {name}&) const = default;'] + each + [f'{indent}}};']

    for kind, name, body in items:
        if kind == 'struct':
            out += struct(name, body)
        elif name in plain:
            out += [f'enum class {name} : std::uint8_t {{ ' + ', '.join(v for v, _ in body) + ' };',
                    f'inline constexpr const char* const k{name}Names[] = {{' + ', '.join(f'"{v}"' for v, _ in body) + '};',
                    f'inline auto names({name}) {{ return std::span(k{name}Names); }}']
        else:
            out += [f'namespace {name.lower()} {{']
            for v, fs in body:
                # A variant may have the name of the struct it carries.
                out += struct(v, [(n, '::app_core::' + t if t == v else t) for n, t in fs])
            out += [f'}}  // namespace {name.lower()}', f'struct {name} {{',
                    '  using Value = std::variant<' + ', '.join(f'{name.lower()}::{v}' for v, _ in body) + '>;', '  Value value;',
                    f'  {name}() = default;',
                    f'  template <class T> requires std::is_constructible_v<Value, T> {name}(T v) : value(std::move(v)) {{}}  // NOLINT: a variant of it',
                    f'  bool operator==(const {name}&) const = default;',
                    '  static constexpr const char* const kNames[] = {' + ', '.join(f'"{v}"' for v, _ in body) + '};', '};']
        out.append('')
    out += ['// The place of a variant in its list.', 'template <class T, class V> constexpr std::size_t indexOf = [] {',
            '  return []<class... A>(std::variant<A...>*) {', '    std::size_t at = 0, found = 0;',
            '    ((std::is_same_v<A, V> ? found = at++ : at++), ...);', '    return found;',
            '  }(static_cast<typename T::Value*>(nullptr));', '}();', '']
    out.append('}  // namespace app_core')
    text = '\n'.join(out) + '\n'
    return text.replace('#include <optional>', '#include <optional>\n#include <span>').replace('#include <string>', '#include <string>\n#include <type_traits>\n#include <utility>')


def write_blood(items):
    keep = {'default': 'is_default', 'from': 'start', 'loop': 'repeats', 'move': 'shift'}
    rename = lambda n: keep.get(n, n)
    out = ['/// Written by schema.py. Do not edit.', 'namespace core', '']
    for kind, name, body in items:
        head = '@derive(Eq, bind.Pack) pub '
        fs = lambda f: ', '.join(f'{rename(n)}: {t}' for n, t in f)
        if kind == 'struct':
            out.append(f'{head}struct {name} {{ {fs(body)} }}')
        else:
            out.append(f'{head}enum {name} {{')
            out += [f'    {v}' + (f' {{ {fs(f)} }}' if f else '') for v, f in body]
            out.append('}')
        out.append('')
    return '\n'.join(out)


if __name__ == '__main__':
    here = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).parent
    items = parse(SCHEMA)
    (here / 'messages.hpp').write_text(write_cpp(items))
    (here / 'messages.blood').write_text(write_blood(items))
    for kind, name, body in items:
        if name in ('Event', 'Effect', 'Message', 'Shown', 'View'):
            print(name, len(body))
