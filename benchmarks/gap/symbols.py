"""symbols.py <binary>: what the executable is made of, by owner and by largest symbol."""
import collections
import re
import subprocess
import sys

text = subprocess.run('nm -nU "%s" | c++filt' % sys.argv[1], shell=True, capture_output=True, text=True).stdout
rows = [(int(l[:16], 16), l[19:]) for l in text.splitlines() if re.match(r'[0-9a-f]{16} . ', l)]
sizes = sorted(((b[0] - a[0], a[1]) for a, b in zip(rows, rows[1:]) if b[0] - a[0] < 4 << 20), reverse=True)
owners = [('QML compiled ahead of time', r'QmlCacheGenerated|qmlData|aotBuilt|qt_qml'), ('resources (qrc)', r'qt_resource|qInitResources|qrc_'), ('wam::media', r'wam::media'),
          ('wam::macos', r'wam::macos'), ('wam::qt', r'wam::qt'), ('wam other', r'wam::'), ('C++ library templates', r'std::'), ('Qt templates', r'\bQ[A-Z]\w+'), ('Objective-C', r'^[-+_]?\[|OBJC')]
total = collections.Counter()
for size, name in sizes:
    total[next((o for o, p in owners if re.search(p, name)), 'other')] += size
for owner, size in total.most_common():
    print(f'{size / 1024:9.0f} KB  {owner}')
print()
for size, name in sizes[:20]:
    print(f'{size / 1024:9.1f} KB  {name[:120]}')
