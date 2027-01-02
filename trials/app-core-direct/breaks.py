#!/usr/bin/env python3
"""Proves the harness: breaks core.cpp in one place at a time, builds it, and
expects `check` to notice. breaks.py <where run.sh built>  [walks=3000] [only=<text>]

Each break is a mistake somebody could make: a forgotten reset, a comparison
that is off by one, an answer that is taken for another one's.
"""
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

BREAKS = [
    # Sessions and reports
    ('an answer of an old session counts', 'return now && now->session == session ? now : nullptr;', 'return now;'),
    ('an old session can fail the file', 'if (!file_ || std::visit([](const auto& stage) { return stage.session; }, file_->stage) != e.session) return;', 'if (!file_) return;'),
    ('a remembered place is not opened at', 'next.resumed = std::isfinite(e.resume) && e.resume >= kMargin ? e.resume : 0;', 'next.resumed = 0;'),
    ('a place at the end is kept', 'if (duration() > 0 && file.resumed > duration() - kMargin) {', 'if (false) {'),
    ('a seek while opening is lost', '  if (was.at != was.asked) {\n    moveTo(was.at);\n  } else if', '  if'),
    ('a device chosen while opening is lost', 'if (!file.facts.live && (want.device != now->told.device || other_audio)) {', 'if (!file.facts.live && other_audio) {'),
    ('a live engine is opened again for a device', 'if (!file.facts.live && (want.device', 'if ((want.device'),
    ('a re-opening starts from the front', '      openSession(here());\n', '      openSession(0);\n'),
    ('a takeover forgets the waiting seek', 'if (now->waiting) moveTo(now->waiting->target);', 'now->waiting.reset();'),
    ('a takeover does not tell where the engine is', '    now->position = std::max(e.at, 0.0);\n', ''),
    ('a takeover never draws for the drag again', '    now->drawing = 0;\n    now->position', '    now->position'),
    ('a new entry keeps the loop', '    file.loop = {};\n    file.loop_untold = false;\n    file.edit = {};', '    file.edit = {};'),
    ('a new entry turns subtitles on again', 'if (!std::holds_alternative<Off>(file.text)) file.text = Automatic{};', 'file.text = Automatic{};'),
    ('a drag goes on in the next file', '  if (again && job_', '  next.drag = file_ ? file_->drag : std::nullopt;\n  if (again && job_'),
    ('Close leaves a translation running', "  if (job_ && job_->kind == JobKind::Translation) say(effect::CancelJob{job_->id});\n", ''),
    ('a failed file goes without a word', '  tell(message::OpenFailed{file_->source.name, e.reason});\n', ''),
    ('the end of a file is not a stop', 'std::exchange(file_->wants, false)', 'file_->wants'),
    ('Play after the end does not start over', '  if (file_->ended) return seek(start);\n', '  file_->ended = false;\n'),
    ('Play while a seek waits starts over', 'if (!now || now->waiting || file_->drag) return;\n  const double last', 'if (!now || file_->drag) return;\n  const double last'),
    ('the last picture is not the end', 'end - std::max(kAtEnd, now->left)', 'end - kAtEnd'),
    ('the shorter of sound and picture does not count', 'rested && last > 0 && duration() - last <= 0.25 ? last : duration()', 'duration()'),
    ('the engine runs during a drag', 'return {!file_->wants || file_->drag, volume_', 'return {!file_->wants, volume_'),
    # Seeking
    ('the answer to an older seek ends the wait', 'if (now->waiting && now->waiting->id == e.seek) now->left = 0, now->waiting.reset();', 'if (now->waiting) now->left = 0, now->waiting.reset();'),
    ('an older answer does not tell where the engine is', 'if (std::isfinite(e.seconds)) now->position = std::max(e.seconds, 0.0);  // an older one tells that too', 'if (std::isfinite(e.seconds) && now->waiting && now->waiting->id == e.seek) now->position = std::max(e.seconds, 0.0);'),
    ('a failed seek is waited for for ever', 'if (now && now->waiting && now->waiting->id == e.seek) now->waiting.reset();', ''),
    ('skips count from what the engine said', 'seek(here() + e.by); }', 'seek((live() ? live()->position : here()) + e.by); }'),
    ('no upper end for a seek', 'std::clamp(to, 0.0, duration() > 0 ? duration() : std::max(to, 0.0))', 'std::max(to, 0.0)'),
    ('a step while playing steps', 'if (file_->wants || !live()) return void(file_->wants = false);', 'if (!live()) return void(file_->wants = false);'),
    ('a step from the end stays ended', 'file_->wants = file_->ended = false;', 'file_->wants = false;'),
    ('a preview for every movement', 'if (file_->drag && now->drawing == 0 && file_->drag->drawn', 'if (file_->drag && file_->drag->drawn'),
    ('the same picture is drawn for ever', 'file_->drag && now->drawing == 0 && file_->drag->drawn != file_->drag->target', 'file_->drag && now->drawing == 0'),
    ('the end of a drag that is over seeks', 'if (!file_ || !file_->drag || (e.to', 'if (!file_ || (e.to'),
    ('a seek leaves the drag on', 'void Core::seek(double to) {\n  file_->drag.reset();\n', 'void Core::seek(double to) {\n'),
    ('previous chapter never goes back two', "if (at > 0 && here() - starts[static_cast<std::size_t>(at)] <= 2) --at;", ''),
    # The end and loops
    ('an end during a seek counts', 'if (!now || now->waiting || file_->drag) return;\n  const bool wanted', 'if (!now || file_->drag) return;\n  const bool wanted'),
    ('the end of a paused file goes on', '  if (!wanted) return;\n', ''),
    ('the queue goes before the loop', '  if (loopTakesBack()) return again(both(file_->loop)->a);\n  syncQueue();\n  if (queue_.endOfEntryIndex() == queue_.current() && queue_.current() >= 0) return again(0);\n  goOn();',
     '  syncQueue();\n  if (queue_.nextIndex() >= 0) return goOn();\n  if (loopTakesBack()) return again(both(file_->loop)->a);\n  if (queue_.endOfEntryIndex() == queue_.current() && queue_.current() >= 0) return again(0);\n  goOn();'),
    ('a loop stops at its end', 'file_->wants = true, seek(start);', 'seek(start);'),
    ('a seek past a loop is taken back', 'was >= loop->a && was < loop->b && now->position', 'now->position'),
    ('a loop to the end is taken back early', '&& !loopsAtEnd() && was', '&& was'),
    ('a jump over the end of a loop is taken back', '&&\n                                            now->position - was <= std::max(1.0, rate_))', ')'),
    ('a loop may be as short as you like', 'b - a < kShortestLoop - 1e-9', 'b <= a'),
    ('the engine repeats the file over a loop', 'repeats && !both(file.loop)}', 'repeats}'),
    ('a remembered loop is told at every report', '  file_->loop_untold = false;\n  tell(message::Loop{LoopChange::Kept});', '  tell(message::Loop{LoopChange::Kept});'),
    ('a loop that was changed is still told as kept', "  file_->loop = std::move(loop);\n  file_->loop_untold = false;", "  file_->loop = std::move(loop);"),
    # Levels
    ('volume stays muted', '  muted_ = false;\n', ''),
    ('a lower maximum unmutes', '  volume_ = prefs_.maximum_volume;\n  tell', '  volume_ = prefs_.maximum_volume, muted_ = false;\n  tell'),
    ('a remembered volume above the maximum', 'volume_ = std::clamp(*memory.volume, 0.0, prefs_.maximum_volume);', 'volume_ = *memory.volume;'),
    ('the remembered volume comes back unasked', 'if (prefs_.remember_volume && memory.volume)', 'if (memory.volume)'),
    ('the remembered rotation comes back unasked', 'if (prefs_.remember_rotation && memory.turned)', 'if (memory.turned)'),
    # Tracks
    ('the same file is read again', 'if (!again && e.source.local) {', 'if (e.source.local) {'),
    ("the engine's list replaces the reader's", 'if (!current(e.session) || file_->known) return;', 'if (!current(e.session)) return;'),
    ("another file's list counts", 'if (!file_ || file_->source.name != e.source || !file_->source.local || !e.known || file_->entry > 1) return;', 'if (!file_ || !file_->source.local || !e.known || file_->entry > 1) return;'),
    ('a refused track is asked for again', "      file.audio = plays ? AudioWish(TrackPlace{*plays, audioPlace()}) : AudioWish(Automatic{});\n", ''),
    ('an older answer is taken for a refusal', 'const bool newest = asked == live()->told.audio;\n', 'const bool newest = true;\n  asked = live()->told.audio;\n'),
    ('a better language is asked for without end', '  file.better_tried = true;\n', ''),
    ('a file that cannot be read stays shown', "  if (file_->text == TextWish(e.key)) file_->text = std::exchange(file_->text_before, Automatic{});\n", ''),
    ('subtitles come back as the automatic ones', 'file_->last_text && listed(*file_->last_text) ? file_->last_text : automaticText()', 'automaticText()'),
    ('automatic subtitles: the later of equals', 'if (match(each) && (!found || rank(each) < rank(*found))) found = &each;', 'if (match(each) && (!found || !(rank(*found) < rank(each)))) found = &each;'),
    ('a remembered track that is late is given up', 'else file.text = Automatic{};\n  }\n  const auto playing', 'else file.text = Automatic{};\n  }\n  if (const auto* key = std::get_if<TrackKey>(&file.text); key && !listed(*key) && file.known) file.text = Automatic{};\n  const auto playing'),
    # Queue
    ('the next one is asked for and not moved to', '  if (!queue_.jumpTo(index)) return;\n', '  if (index < 0 || index >= queue_.size()) return;\n  say(effect::OpenEntry{queue_.entries()[static_cast<std::size_t>(index)]});\n  return;\n'),
    ('a late folder list replaces a queue made by hand', 'if (by_hand_ || queue_.size() != 1 ||', 'if (queue_.size() != 1 ||'),
    ('an end that waited goes on after a command', 'if (file_ && aboutPlaying(event)) file_->goes_on = false;', ''),
    ('a new setting does not win over the choice', 'prefs_.at_end = e.at_end; repeat_.reset();', 'prefs_.at_end = e.at_end;'),
    ('the last entry can be removed', 'if (queue_.size() < 2 || e.index', 'if (e.index'),
    ('a restored queue is kept by the first file', 'const int index = answers || !restored_ ?', 'const int index = true ?'),
    ('folders are listed all at once', 'if (folders_.size() == 1) say(', 'say('),
    # Memory and position
    ('automatic subtitles are stored', 'memory.text = textMemory(file.text);', 'memory.text = text() ? textMemory(*text()) : textMemory(file.text);'),
    ('a memory for an address', 'if (const Memory now = memory(); file.source.local && now != file.saved)', 'if (const Memory now = memory(); now != file.saved)'),
    ('opening stores what it has just read', '  file_->saved = memory();\n  if (!again && e.source.local) {', '  if (!again && e.source.local) {'),
    ('the place of a file that never opened', 'if (!file_ || !file_->opened || !file_->source.local) return;', 'if (!file_ || !file_->source.local) return;'),
    ('the last 5 s are a place', 'at >= kMargin && !(duration() > 0 && at > duration() - kMargin)', 'at >= kMargin'),
    # Edit, picture, jobs
    ('an in point after the out point', '  if (edit.to && edit.from >= *edit.to) edit.to.reset();\n', ''),
    ('the sides are not turned', '% 2 != 0) std::swap(width, height);', '% 2 != 0) {}'),
    ('a second job beside the first', '  if (job_) return refuse(why::Busy{});\n  if (auto why = obstacle())', '  if (auto why = obstacle())'),
    ('the export is what is there at the end', '  const ExportOrder taken = *order;\n', '  ExportOrder taken = *order;\n  if (file_) taken.from = file_->edit.from;\n'),
    ('captions take the place of a newer choice', 'if (job_->shown.insert(e.track).second && !file_->touched_text &&', 'if (job_->shown.insert(e.track).second &&'),
    ('captions come back after they were turned off', 'if (job_->shown.insert(e.track).second && !file_->touched_text && (!translation || text())) {', 'if (job_->shown.insert(e.track), !translation || text()) {'),
    ("a failed job's track stays", '    std::erase_if(file_->added, [&](const Added& each) { return each.job == done.id && !each.complete; });\n', ''),
    ('another job ends this one', 'if (!job_ || job_->id != e.job) return;\n  const Running done', 'if (!job_) return;\n  const Running done'),
    ('a question is asked again', '!std::exchange(job_->asked[static_cast<std::size_t>(e.question)], true)', '!job_->asked[static_cast<std::size_t>(e.question)]'),
    # The effects themselves
    ('the engine runs before it has moved', "  if (out_.move) effects.push_back(std::move(*out_.move));\n  if (out_.apply) effects.push_back(std::move(*out_.apply));", "  if (out_.apply) effects.push_back(std::move(*out_.apply));\n  if (out_.move) effects.push_back(std::move(*out_.move));"),
    ('settings go out again and again', 'if (want != now->told) out_.apply', 'out_.apply'),
]


def main():
    here = Path(__file__).resolve().parent
    repo = here.parent.parent
    out = Path(sys.argv[1]).resolve()
    options = dict(word.split('=', 1) for word in sys.argv[2:])
    sources = {name: (here / name).read_text() for name in ('core.cpp', 'core.hpp')}
    work = out / 'breaks'
    work.mkdir(exist_ok=True)

    def one(item):
        number, (name, old, new) = item
        found = [each for each, source in sources.items() if old in source]
        if len(found) != 1 or sources[found[0]].count(old) != 1:
            return name, f'NOT APPLIED: in {found}', False
        folder = work / str(number)
        folder.mkdir(exist_ok=True)
        for each, source in sources.items():
            (folder / each).write_text(source.replace(old, new) if each == found[0] else source)
        library = folder / 'core.dylib'
        built = subprocess.run(['nice', '-n', '10', 'clang++', '-std=c++20', '-O1', '-w', '-dynamiclib', f'-I{folder}', f'-I{out / "messages"}', f'-I{here.parent / "app-core"}', f'-I{repo / "src"}',
                                str(folder / 'core.cpp'), str(here / 'seam.cpp'), str(repo / 'src/play_queue.cpp'), str(out / 'libcodec.a'), '-o', str(library)], stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=300)
        if built.returncode != 0:
            return name, 'DOES NOT BUILD: ' + built.stderr[:300], False
        try:
            ran = subprocess.run([str(out / 'check'), str(library), f'walks={options.get("walks", 3000)}'], stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=300)
            lines = ran.stdout.splitlines()
            scenes = sum(line.startswith('rule ') for line in lines)
            walks = [line.split(': ', 1)[1] for line in lines if ' walks, first ' in line]
            caught = ran.returncode != 0
            if ran.returncode < 0:
                walks.append(f'the check ends with signal {-ran.returncode}')
            how = f'{scenes} scenes, {len(walks)} rules in walks' + (f' ({walks[0][:60]})' if walks else '')
        except subprocess.TimeoutExpired:
            caught, how = True, 'does not come to an end'
        shutil.rmtree(folder)
        return name, how if caught else 'MISSED', caught

    chosen = [(i, b) for i, b in enumerate(BREAKS) if options.get('only', '') in b[0]]
    with ThreadPoolExecutor(3) as pool:
        results = list(pool.map(one, chosen))
    for name, how, _ in results:
        print(f'{name:58} {how}')
    missed = sum(not caught for *_, caught in results)
    print(f'{len(results)} breaks, {missed} not caught')
    return 1 if missed else 0


if __name__ == '__main__':
    sys.exit(main())
