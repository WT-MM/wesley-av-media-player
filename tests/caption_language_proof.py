#!/usr/bin/env python3
"""The real caption engines in several languages, in one command.

    tests/caption_language_proof.py --build BUILD_DIR [--better-model FILE]

Speaks a few sentences with the system voices that are installed (`say` writes
them to a file, nothing is played), and captions each through CaptionService:
the language has to be heard, not told, and the captions are translated into
English and German as far as this Mac can. Synthetic speech is easy to
recognise, so this shows that the routes work, not how accurate they are. It
never agrees to a download. Needs macOS, whisper-cli and the base model where
WAM looks for them.
"""
import argparse
import difflib
import re
import resource
import subprocess
import sys
import tempfile
from pathlib import Path

SPEECH = {
    'en': ('Samantha', 'Good morning. Today we are going to talk about the weather. Tomorrow it will rain in the north '
                       'of the country, but in the south it will be sunny. If you plan to travel this weekend, bring an umbrella.'),
    'es': ('Mónica', 'Buenos días. Hoy vamos a hablar del tiempo. Mañana lloverá en el norte del país, pero en el sur '
                     'hará sol. Si pensáis viajar este fin de semana, llevad un paraguas.'),
    'de': ('Anna', 'Guten Morgen. Heute sprechen wir über das Wetter. Morgen wird es im Norden des Landes regnen, aber im '
                   'Süden scheint die Sonne. Wer am Wochenende verreisen möchte, sollte einen Regenschirm mitnehmen.'),
    'ru': ('Milena', 'Доброе утро. Сегодня мы поговорим о погоде. Завтра на севере страны будет дождь, но на юге будет '
                     'солнечно. Если вы собираетесь путешествовать в эти выходные, возьмите с собой зонт.'),
    'sv': ('Alva', 'God morgon. Idag ska vi prata om vädret. I morgon kommer det att regna i norra delen av landet, men i '
                   'söder blir det soligt. Om du ska resa i helgen, ta med dig ett paraply.'),
    'el': ('Melina', 'Καλημέρα. Σήμερα θα μιλήσουμε για τον καιρό. Αύριο θα βρέξει στον βορρά της χώρας, αλλά στον νότο θα '
                     'έχει ήλιο. Αν σκοπεύετε να ταξιδέψετε το σαββατοκύριακο, πάρτε μαζί σας ομπρέλα.'),
    'ja': ('Kyoko', 'おはようございます。今日は天気について話します。明日は北の方で雨が降りますが、南の方は晴れるでしょう。'),
}


def words(text):
    text = re.sub(r'[^\w\s]', ' ', text.lower())
    return list(text.replace(' ', '')) if re.search('[぀-ヿ]', text) else text.split()


def spoken(srt):
    blocks = srt.read_text('utf-8').replace('\r', '').strip().split('\n\n')
    return ' '.join(' '.join(block.split('\n')[2:]).strip() for block in blocks)


p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
p.add_argument('--build', required=True, type=Path)
p.add_argument('--better-model', type=Path)
p.add_argument('--languages', default=','.join(SPEECH))
a = p.parse_args()
tool = next(a.build.rglob('wam_caption_language_proof'))
library = a.build / 'libwam-translation.dylib'
voices = subprocess.run(['say', '-v', '?'], capture_output=True, text=True, timeout=30, stdin=subprocess.DEVNULL).stdout
failed = []
with tempfile.TemporaryDirectory(dir=a.build) as scratch:
    for language in a.languages.split(','):
        voice, text = SPEECH[language]
        if not re.search(rf'^{voice} ', voices, re.M):
            print(f'{language}: SKIPPED, the voice {voice} is not installed')
            continue
        speech = Path(scratch) / f'{language}.aiff'
        subprocess.run(['say', '-v', voice, '-o', str(speech), text], check=True, timeout=60, stdin=subprocess.DEVNULL)
        for target in ('en', 'de'):
            out = Path(scratch) / f'{language}-{target}.srt'
            run = subprocess.run([str(tool), str(speech), str(out), 'auto', target, str(a.better_model or '-'), str(library)],
                                 capture_output=True, text=True, timeout=600, stdin=subprocess.DEVNULL)
            facts = dict(part.split('=', 1) for part in run.stdout.strip().split('\t') if '=' in part)
            captions = spoken(out) if out.exists() else ''
            likeness = difflib.SequenceMatcher(None, words(text), words(captions)).ratio()
            good = run.returncode == 0 and facts.get('language') == language and likeness > 0.6
            failed += [] if good else [f'{language}>{target}']
            translated = out.with_suffix('').with_name(f'{out.stem}.{target}.srt')
            print(f'{language}>{target}: {"ok" if good else "FAILED"} heard={facts.get("language")} engine={facts.get("engine")} '
                  f'seconds={float(facts.get("seconds", 0)):.1f} same words={likeness:.0%}')
            print('   captions:', captions)
            print('   translated:', spoken(translated) if translated.exists() else facts.get('warning') or '(the same language)')
            if run.returncode:
                print('   error:', facts.get('error') or run.stderr[-500:])
    print(f'largest process: {resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss / 1e9:.2f} GB')
print('FAILED: ' + ', '.join(failed) if failed else 'every language was heard and captioned')
sys.exit(bool(failed))
