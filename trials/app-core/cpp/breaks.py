#!/usr/bin/env python3
"""Breaks the C++ core on purpose, one place at a time, and sees who notices.

breaks.py <build folder of run.sh> [<another core>.dylib] [words of a name]
EXPLORE=<explore> breaks.py <build folder> [words of a name]

Every break has to be noticed by the scenes, the walks or the recordings (in
../tapes). One that is not is tried in step with the other core, if
there is one, and listed apart. With EXPLORE only that judges, which knows
nothing of lists, queues and jobs.
"""
import concurrent.futures
import os
import pathlib
import shutil
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]
OUT = pathlib.Path(sys.argv[1]).resolve()
OTHER = next((a for a in sys.argv[2:] if a.endswith('.dylib')), None)
ONLY = [a for a in sys.argv[2:] if not a.endswith('.dylib')]

# rule, file, what is there, what is put there
BREAKS = [
    ('1 a file does not want to play', 'motion.hpp', 'Play play{Play::On};', 'Play play{Play::Off};'),
    ('1 the same file again keeps the delay', 'file.hpp', 'text_delay = delay(memory.text_delay, 60).value_or(0);', 'text_delay = delay(memory.text_delay, 60).value_or(0) / 2;'),
    ('2 a report of an old session counts', 'core.cpp', 'return !file_ || !file_->session || file_->session->number != e.session;', 'return !file_;'),
    ('3 a place in the first 5 s is one', 'core.cpp', 'resume >= 5 ? resume', 'resume >= 1 ? resume'),
    ('4 a place at the end is kept', 'file.hpp', 'start > end() - 5) {', 'start > end() - 0.5) {'),
    ('4 it is not told that it resumed', 'file.hpp', '} else news.tell(message::Resumed{start});', '}'),
    ('5 a seek while opening is taken for done', 'motion.hpp', 'if (!go_ || go_->to != at) return false;', 'if (!go_) return false;'),
    ('6 another device is not worth a session', 'file.hpp', 'return wanted.device != session->told.device || other_track;', 'return other_track;'),
    ('6 a live engine is opened again', 'file.hpp', 'if (!session->live || known().live) return false;', 'if (!session->live) return false;'),
    ('7 opens again under the finger', 'motion.hpp', 'go_ = Go{rest(), 0, numbers.next()};', 'go_ = Go{here(), 0, numbers.next()};'),
    ('7 opens again at what was heard', 'motion.hpp', 'go_ = Go{rest(), 0, numbers.next()};', 'go_ = Go{heard, 0, numbers.next()};'),
    ('8 a failure is not told', 'core.cpp', 'news.tell(message::OpenFailed{source, e.reason});', ''),
    ('9 an engine that takes over is not given the seek', 'file.hpp', 'session->live = Live{.audio = asked};', 'session->live = session->live.value_or(Live{}), session->live->audio = asked;'),
    ('9 a step goes out again', 'motion.hpp', 'void takenOver() { if (go_) go_->step = 0; }', 'void takenOver() {}'),
    ('9 a takeover does not say where it is', 'file.hpp', 'goesOn(e.at, 0, rate, numbers, news);\n      return;', 'return;'),
    ('10 an entry keeps the edit', 'file.hpp', 'fresh.picture = picture;', 'fresh.picture = picture, fresh.edit = edit;'),
    ('10 off does not stay off', 'file.hpp', 'if (tracks.isOff()) fresh.tracks.choose(std::nullopt);', ''),
    ('10 an entry keeps the lists', 'file.hpp', 'fresh.picture = picture;', 'fresh.picture = picture, fresh.tracks.kept.read = tracks.kept.read;'),
    ('12 Pause does nothing', 'core.cpp', '[&](const event::Pause&) { file.motion.pause(); },', '[&](const event::Pause&) {},'),
    ('13 a drag does not pause', 'core.cpp', 'return {!file.motion.isOn() || file.motion.isDragged(),', 'return {!file.motion.isOn(),'),
    ('15 Play near the end goes on', 'file.hpp', 'return motion.heard >= stop - std::max(0.05, motion.left);', 'return motion.heard >= stop;'),
    ('15 the shorter of sound and picture', 'file.hpp', 'last >= end() - 0.25', 'last >= end() - 0.1'),
    ('15 a long sound counts as the end', 'file.hpp', 'last >= end() - 0.25', 'last >= end() - 25'),
    ('15 a loop is forgotten at the end', 'file.hpp', 'if (isAtEnd()) seek(takenBack(here()).value_or(Place()), numbers);', 'if (isAtEnd()) seek(Place(), numbers);'),
    ('17 a target beyond the end', 'file.hpp', 'void seek(Place to, Numbers& numbers) { motion.seek(to.within(end()), numbers); }', 'void seek(Place to, Numbers& numbers) { motion.seek(to, numbers); }'),
    ('17 any answer ends the wait', 'motion.hpp', 'go_->wish == by.go && seek == by.seek', 'go_->wish == by.go'),
    ('18 a skip counts from what was heard', 'core.cpp', 'Place::from(file.here() + e.by)', 'Place::from(file.motion.heard + e.by)'),
    ('19 a seek that fails waits for ever', 'core.cpp', '[&](const event::SeekFailed& e) { file.motion.answered(live, e.seek); },', '[](const event::SeekFailed&) {},'),
    ('19 an older answer does not say where it is', 'core.cpp', 'file.motion.answered(live, e.seek); file.hear(e.seconds, 0, news);', 'if (live.seek == e.seek) file.motion.answered(live, e.seek), file.hear(e.seconds, 0, news);'),
    ('20 a step moves here', 'motion.hpp', 'setOff(rest(), direction, numbers);', 'setOff(heard, direction, numbers);'),
    ('21 a step while playing steps', 'file.hpp', 'if (motion.isOn()) motion.pause(); else if (isReady())', 'if (motion.isOn()) motion.pause(); if (isReady())'),
    ('22 two previews', 'motion.hpp', '!drag_ || live.preview || drag_->wish', '!drag_ || drag_->wish'),
    ('22 the newest picture is forgotten', 'motion.hpp', 'drag_->wish == live.drag) return', 'live.drag != 0) return'),
    ('23 a drag that is called off seeks', 'file.hpp', 'if (!to) return motion.callOff();', 'if (!to) return seek(here(), numbers);'),
    ('23 the end of no drag seeks', 'file.hpp', 'if (!motion.isDragged()) return;', ''),
    ('24 a seek leaves the drag on', 'motion.hpp', '    drag_.reset();\n    if (isOver()) play', '    if (isOver()) play'),
    ('26 a chapter too far back', 'file.hpp', 'chapters[*at] <= 2 ?', 'chapters[*at] <= 3 ?'),
    ('26 a chapter is not told', 'file.hpp', 'news.tell(message::Chapter{static_cast<std::uint32_t>(at)});', ''),
    ('20 an end is where the last picture was', 'file.hpp', 'motion.heard = Place::from(at).value_or(motion.heard).within(end());', ''),
    ('27 an end while a seek waits', 'file.hpp', '|| !motion.isSteady() || motion.isOver()) return;', '|| motion.isOver()) return;'),
    ('27 an end that came under a finger is forgotten', 'file.hpp', 'if (motion.stand == Motion::Stand::No) {', 'if (motion.isSteady()) {'),
    ('27 an end that counted goes back again', 'file.hpp', 'if (again || !motion.isOn())', 'if (!motion.isOn())'),
    ('27 a seek that left the end behind', 'file.hpp', '      motion.stand = Motion::Stand::No;\n', ''),
    ('27 the queue comes before the loop', 'file.hpp', 'if (const auto back = takenBack(motion.last)) return', 'if (const auto back = takenBack(motion.last); back && !queue.next(at_end)) return'),
    ('28 a short loop', 'looping.hpp', 'b - a < 0.1 - 1e-9', 'b - a < 0.01'),
    ('29 a start keeps an end before it', 'looping.hpp', '*loop->b_ > at ? between(at', '*loop->b_ >= at - 1 ? between(at'),
    ('30 a new loop does not play', 'file.hpp', 'if (made->isWhole() && !made->isAround(here())) seek(made->a(), numbers);', ''),
    ('31 a jump over the end goes back', 'looping.hpp', '&& now - heard <= std::max(1.0, rate)', ''),
    ('31 a loop to the end does not wait', 'looping.hpp', '&& !isToEnd(end)) return a_;', ') return a_;'),
    ('31 a paused file goes round', 'file.hpp', 'looping && motion.isOn() && motion.isSteady()', 'looping && motion.isSteady()'),
    ('32 repeats over a loop', 'core.cpp', 'queue_.repeatsEntry(prefs_.at_end) && !loops', 'queue_.repeatsEntry(prefs_.at_end)'),
    ('33 a remembered loop is not told', 'file.hpp', 'news.tell(message::Loop{LoopChange::Kept});', '{}'),
    ('34 Volume does not unmute', 'core.cpp', 'volume_ = *to; muted_ = false;', 'volume_ = *to;'),
    ('34 a rate that is no 1/64', 'core.cpp', 'std::round(*inside * 64) / 64', '*inside'),
    ('35 a lower maximum is not told', 'core.cpp', 'news.tell(message::VolumeLowered{});', ''),
    ('36 the same file is read again', 'core.cpp', '    if (e.source.local) {\n      const auto* beside', '    }\n  {\n    if (e.source.local) {\n      const auto* beside'),
    ('37 what was read counts first', 'tracks.hpp', 'return listed ? *listed : kept.read;', 'return listed && kept.read.audio.empty() ? *listed : kept.read;'),
    ("37 mpv's list outlives it", 'file.hpp', 'if (e.facts.engine == Engine::Native) tracks.listed.reset();', ''),
    ('38 a file is listed twice', 'tracks.hpp', 'if (each.key == key) { each.exact |= exact; return; }', 'if (each.key == key && each.exact) return;'),
    ('39 rank does not count', 'tracks.hpp', '(std::uint64_t{each.rank} << 1)', '0'),
    ('39 default before forced', 'tracks.hpp', 'each.forced ? 0 : each.default_ ? 1 : 2', 'each.default_ ? 0 : each.forced ? 1 : 2'),
    ('40 a track that is no default', 'tracks.hpp', 'each->default_ == own->default_ && each->rank', 'each->rank'),
    ('40 an automatic refusal is told', 'tracks.hpp', 'if (!audio_) return automatic_audio_.reset();', 'if (!audio_) return news.tell(message::AudioRefused{*wish}), automatic_audio_.reset();'),
    ('41 a remembered track waits for the list', 'tracks.hpp', 'if (audio_ && audio_->id != 0) return audio_->id;', ''),
    ('42 what was shown last is forgotten', 'tracks.hpp', 'if (last_shown_ && isListed(*last_shown_)) return last_shown_;', ''),
    ('43b the choice before does not come back', 'tracks.hpp', '    kept.drop(key);\n    std::erase_if(picks_, [&](const Pick& each) { return each.key == key; });', '    kept.drop(key);'),
    ('43c a refusal is told before the list is there', 'tracks.hpp', 'if (!among(*audio_, lists().audio)) return;', ''),
    ('43c a refusal is not told', 'tracks.hpp', 'news.tell(message::AudioRefused{*wish});', ''),
    ('43c an older answer is a refusal', 'core.cpp', 'if (wanted.audio != session.told.audio) live->audio.reset();', ''),
    ('43d an answer to an older wish is not written down', 'core.cpp', 'live.audio = e.asked;', 'if (e.asked == file.session->told.audio) live.audio = e.asked;'),
    ('43e a delay that is no millisecond', 'file.hpp', 'std::round(*inside * 1000) / 1000 + 0.0', '*inside'),
    ('43e an engine that cannot is told a delay', 'file.hpp', 'return known().delays_audio ? audio_delay : 0;', 'return audio_delay;'),
    ("44 a folder's neighbour plays unasked", 'queue.hpp', 'return isByHand() || at_end == AtEnd::Next ||', 'return true || at_end == AtEnd::Next ||'),
    ('45 a list that comes too late', 'queue.hpp', 'if (isByHand() || list_.size() != 1 ||', 'if (list_.size() != 1 ||'),
    ('46 the end does not wait for the list', 'file.hpp', 'queue.waits(at_end) ? Motion::Play::OverForList : Motion::Play::Over', 'Motion::Play::Over'),
    ('46 a command in between', 'motion.hpp', 'void pause() { play = isOver() ? Play::Over : Play::Off; }', 'void pause() { if (!isOver()) play = Play::Off; }'),
    ('47 a queue by hand repeats one', 'queue.hpp', 'at_end == AtEnd::Loop && !(isByHand() && list_.size() > 1)', 'at_end == AtEnd::Loop'),
    ('47 the setting does not win again', 'core.cpp', 'prefs_.at_end = e.at_end; queue_.mode.reset();', 'prefs_.at_end = e.at_end;'),
    ('48 the ends do not join', 'queue.hpp', 'return repeat(at_end) == Repeat::All && list_.size() > 1;', 'return repeat(at_end) == Repeat::All && list_.size() > 99;'),
    ('49 files of an entry are left out', 'queue.hpp', 'return answers && text != text_.end() ? text->second', 'return answers && text == text_.end() ? std::vector<std::string>{}'),
    ('50 the next folder is not asked for', 'queue.hpp', 'if (!folders_.empty()) news.say(effect::ListFolder{folders_.front(), false});', ''),
    ('50 a new queue keeps the folders', 'queue.hpp', '    hand_ = hand;\n    folders_.clear();', '    hand_ = hand;'),
    ('51 the one that takes its place is not asked for', 'queue.hpp', 'if (was_current) goTo(current(), news);', ''),
    ('52 a queue from last time stays', 'queue.hpp', 'at >= 0 && hand_ != Hand::Restored', 'at >= 0'),
    ('53 a change is not saved', 'core.cpp', 'before->memory != now->memory', 'before->memory.text != now->memory.text'),
    ('53 opening a new entry saves', 'file.hpp', '    fresh.session = std::move(session);', '    fresh.session = std::move(session);\n    fresh.begun = begun;'),
    ('54 the volume comes back unasked', 'core.cpp', 'if (memory && prefs_.remember_volume && memory->volume)', 'if (memory && memory->volume)'),
    ('54 the rotation comes back unasked', 'file.hpp', 'if (rotation && memory.turned)', 'if (memory.turned)'),
    ('55 the place of an older WAM', 'tracks.hpp', 'if (stored.id != 0 ? id(list[i]) == stored.id : i == stored.place)', 'if (id(list[i]) == stored.id)'),
    ('55 a made track is stored as none', 'tracks.hpp', 'if (!made->path.empty()) return textmemory::Beside{made->path};', ''),
    ('56 the last 5 s are a place', 'file.hpp', '(end() > 0 && here() > end() - 5) || motion.isOver()', 'motion.isOver()'),
    ('57 turns do not swap the sides', 'file.hpp', 'return picture.turns % 2 == 0 ?', 'return picture.turns % 4 == 0 || picture.turns % 4 == 3 ?'),
    ('58 the out point stays', 'file.hpp', 'if (to && from >= *to) to.reset();', ''),
    ('58 a crop outside the picture', 'file.hpp', 'within(wanted.x, 0, 1 - *width)', 'within(wanted.x, 0, 1)'),
    ('59 a turned file copies', 'file.hpp', '&& picture.turns == 0 && !picture.flip_h', '&& !picture.flip_h'),
    ("59 the file's own turn is forgotten", 'file.hpp', '(stored.turns % 2 + picture.turns) % 2 == 1', 'picture.turns % 2 == 1'),
    ('60 an obstacle does not stand in the way', 'core.cpp', 'if (const auto obstacle = file_->exportObstacle(format_)) return refuse(news, *obstacle);', ''),
    ('61 a closed panel is not forgotten', 'core.cpp', '[&](const event::AskedNowhere&) { asked_ = {}; },', '[](const event::AskedNowhere&) {},'),
    ('62 captions do not appear', 'core.cpp', 'if (std::exchange(promise->offer, false) &&', 'if (std::exchange(promise->offer, false) && e.complete &&'),
    ('62 a choice since then does not win', 'core.cpp', 'for (Promise& each : job_->makes) each.offer = false;', '{}'),
    ('63 it translates again', 'core.cpp', 'if (each.of == track.key && each.language == to) return', 'if (each.of == track.key && each.language == to && !each.complete) return'),
    ('63 live captions are translated', 'core.cpp', 'if (key->origin == Origin::Captions) return why::LiveCaptions{};', ''),
    ('64 what was not finished stays', 'core.cpp', 'made != tracks.kept.added.end() && made->complete) continue;', 'made != tracks.kept.added.end()) continue;'),
    ('65 a translation goes on', 'core.cpp', 'if (job_->kind == JobKind::Translation && !job_->ending) endJob(news);', ''),
    ('65 a translation is told to end twice', 'core.cpp', '&& !job_->ending)', ')'),
    ('65 captions of a file that was left are gone', 'core.cpp', 'return store(job_->away, std::move(made));', 'return;'),
    ('62 captions of one video under another', 'core.cpp', 'job_->past = past;', ''),
    ('66 a language for every track', 'core.cpp', 'file.tracks.spoken[file.tracks.plays.value_or(0)] = e.code;', 'file.tracks.spoken[1] = e.code;'),
    ('67 a question twice', 'core.cpp', 'asked.push_back(e.question);', ''),
    ('67 another job ends this one', 'core.cpp', 'return !job_ || job_->number != e.job;', 'return !job_;'),
    ('68 it stays on after it has stopped a file', 'file.hpp', 'if (std::exchange(stop_after, false))', 'if (stop_after)'),
    ('68 it waits for a list after all', 'file.hpp', 'if (std::exchange(stop_after, false)) { motion.play = Motion::Play::Over; return; }', 'if (std::exchange(stop_after, false)) { motion.play = queue.waits(at_end) ? Motion::Play::OverForList : Motion::Play::Over; return; }'),
    ('68a a new entry ends it', 'file.hpp', '    fresh.stop_after = stop_after;\n', ''),
    ('68b the engine repeats by itself', 'core.cpp', '&& !loops && !file.stop_after}', '&& !loops}'),
    ('E13 a new length is not taken', 'file.hpp', 'facts->duration = duration;', ''),
    ('E13 here stays beyond a shorter end', 'motion.hpp', 'heard = heard.within(end);', ''),
    ('E13 a finger beyond a shorter end gets no picture', 'motion.hpp', 'if (drag_) dragTo(drag_->to.within(end), numbers);', 'if (drag_) drag_->to = drag_->to.within(end);'),
    ('56 a film that has ended is remembered', 'file.hpp', ' || motion.isOver();', ';'),
    ('25 starting over takes the finger off', 'file.hpp', 'motion.startOver(numbers);', 'seek(Place(), numbers);'),
    ('5 a place beyond the end is taken for the remembered one', 'file.hpp', 'motion.started(session->start);  // before', 'motion.started((motion.cut(end(), numbers), session->start.within(end())));  // before'),
    ('order: paused after the preview', 'core.cpp', 'if (auto go = file.motion.moveDue(*live, session.number, numbers_)) out.push_back(std::move(*go));', 'if (auto p = file.motion.previewDue(*live, session.number, numbers_)) out.push_back(std::move(*p));\n  if (auto go = file.motion.moveDue(*live, session.number, numbers_)) out.push_back(std::move(*go));'),
    ('order: Apply with nothing new', 'core.cpp', 'if (wanted != session.told) {', 'if (true) {'),
]

flags = ['-std=c++20', '-O1', '-fPIC', '-isystem', str(OUT / 'messages'), f'-I{HERE.parent}', f'-I{REPO}/src']


def run(*command, **options):
    return subprocess.run([str(c) for c in command], capture_output=True, text=True, stdin=subprocess.DEVNULL, **options)


def attempt(item):
    at, (name, file, old, new) = item
    here = OUT / 'breaks' / str(at)
    shutil.rmtree(here, ignore_errors=True)
    here.mkdir(parents=True)
    for source in HERE.glob('*.?pp'):
        shutil.copy(source, here)
    text = (here / file).read_text()
    if text.count(old) != 1:
        return name, f'the place is there {text.count(old)} times', ''
    (here / file).write_text(text.replace(old, new))
    built = run('nice', '-n', '10', 'c++', *flags, f'-I{here}', '-shared', here / 'core.cpp', here / 'seam.cpp', REPO / 'src/play_queue.cpp', OUT / 'libcodec.a', '-o', here / 'core.dylib')
    if built.returncode != 0:
        errors = [line for line in built.stderr.splitlines() if 'error' in line]
        return name, 'does not compile', errors[0][-160:] if errors else ''
    who = 'nobody'
    if explore := os.environ.get('EXPLORE'):
        said = run('nice', '-n', '10', explore, here / 'core.dylib', timeout=900)
        shutil.rmtree(here)
        return name, 'the explorer' if said.returncode else who, said.stdout.strip()[:120]
    tapes = [f'tape={tape}' for tape in sorted((HERE.parent / 'tapes').glob('*.tape'))]
    for walks, other in [('4000', None), (None, None), ('60000', None)] + ([('4000', OTHER)] if OTHER else []):
        if walks is None:
            said = run('nice', '-n', '10', OUT / 'check', here / 'core.dylib', *tapes, timeout=900)
            if said.returncode != 0:
                shutil.rmtree(here)
                if said.returncode != 1:
                    sys.exit(f'the recordings cannot be read: {said.stderr}')
                wrong = [line for line in said.stdout.splitlines() if '.tape: ' in line and not line.endswith(', 0 answers part')]
                return name, 'recordings', ', '.join(line.split('/')[-1].split(':')[0] for line in wrong)[:100]
            continue
        said = run('nice', '-n', '10', OUT / 'check', here / 'core.dylib', f'walks={walks}', *([f'like={other}'] if other else []), timeout=900)
        if said.returncode != 0:
            lines = said.stdout.splitlines()
            scenes = sum(line.startswith('rule ') for line in lines)
            walked = [line.split(': ', 1)[1] for line in lines if line[:1].isdigit() and ' walks, first ' in line]
            who = 'step only' if other else f'{scenes} scenes, {len(walked)} by walks'
            shutil.rmtree(here)
            return name, who, walked[0][:80] if walked else next((line for line in lines if line.startswith('rule ')), f'it ended with {said.returncode}')[:80]
    shutil.rmtree(here)
    return name, who, ''


chosen = [b for b in BREAKS if not ONLY or any(word in b[0] for word in ONLY)]
with concurrent.futures.ThreadPoolExecutor(int(os.environ.get('JOBS', '3'))) as pool:
    answers = list(pool.map(attempt, enumerate(chosen)))
for answer in answers:
    print('%-52s %-28s %s' % answer)
count = lambda what: sum(what in who for _, who, _ in answers)
print(f"{len(answers)} breaks, {count('scenes')} noticed by scenes and walks, {count('recordings')} by recordings, {count('explorer')} by the explorer, {count('step only')} only in step with the other core, {count('nobody')} by nobody, {count('compile')} do not compile, {count('times')} not found")
