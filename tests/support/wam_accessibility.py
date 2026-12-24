"""Window-agnostic accessibility checks over the `axtree` seam's records.

Every function here takes the node list of one `test_axtree` record (see
src/qt/test_seams.cpp: the window's QAccessible tree, pruned and flattened by
the Cocoa bridge's own rules) and knows nothing about which window it came
from, so the same checks run over the player, Preferences, or any window a
later branch adds (docs/ACCESSIBILITY.md, "Checking a new window").
"""
import re
import struct
import zlib
from pathlib import Path

INTERACTIVE = {'Button', 'CheckBox', 'RadioButton', 'Slider', 'SpinBox', 'ComboBox',
               'EditableText', 'PageTab', 'Link', 'MenuItem', 'ButtonMenu', 'ScrollBar'}
VALUED = {'Slider', 'SpinBox', 'ScrollBar', 'ProgressBar'}

# What VoiceOver says for each role, roughly; the transcript's vocabulary.
ROLE_WORDS = {'Button': 'button', 'CheckBox': 'checkbox', 'RadioButton': 'radio button',
              'Slider': 'slider', 'SpinBox': 'stepper', 'ComboBox': 'pop-up button',
              'Grouping': 'group', 'Graphic': 'image', 'StaticText': 'text', 'Heading': 'heading',
              'ScrollBar': 'scroll bar', 'Dialog': 'dialog', 'PopupMenu': 'menu', 'MenuItem': 'menu item',
              'EditableText': 'text field', 'PageTab': 'tab', 'Link': 'link'}


def interactive(nodes):
    return [n for n in nodes if n['role'] in INTERACTIVE]


def by_name(nodes, name):
    return next((n for n in nodes if n['name'] == name), None)


def window_problems(nodes, label):
    """Every rule a window's tree must satisfy, as a list of failures."""
    problems = []
    seen = set()
    for n in interactive(nodes):
        where = f'{label}: {n["role"]} {n["name"]!r} ({n.get("type")})'
        if not n['name'].strip():
            problems.append(f'{where} has no name')
        key = (n['container'], n['name'])
        if key in seen:
            problems.append(f'{where} repeats a name inside {n["container"]!r}')
        seen.add(key)
        if n['role'] in VALUED:
            if 'value' not in n:
                problems.append(f'{where} exposes no value')
            if n['role'] == 'Slider' and not n.get('valueText'):
                problems.append(f'{where} has no accessibleValueText (VoiceOver would read a raw number)')
            if n['role'] in ('Slider', 'SpinBox') and not {'Increase', 'Decrease'} <= set(n.get('actions', [])):
                problems.append(f'{where} lacks Increase/Decrease')
        if n['role'] in ('CheckBox', 'RadioButton') and not n['checkable']:
            problems.append(f'{where} is not checkable, so AppKit gives it no on/off value')
        if n['role'] == 'Button' and 'Press' not in n.get('actions', []):
            problems.append(f'{where} has no Press action')
    return problems


def spoken(node, mask=()):
    """One line as a screen reader would speak it: name, value, role, state."""
    parts = [node['name']] if node['name'] else []
    raw = node.get('value')
    value = node.get('valueText') or ('' if raw is None or node['role'] not in VALUED else str(raw))
    for pattern, replacement in mask:
        value = re.sub(pattern, replacement, value)
    if value:
        parts.append(value)
    parts.append(ROLE_WORDS.get(node['role'], node['role'].lower()))
    if node['role'] in ('CheckBox', 'RadioButton'):
        parts.append('checked' if node['checked'] else 'unchecked')
    if node.get('disabled'):
        parts.append('dimmed')
    return ', '.join(parts)


def transcript(nodes, mask=()):
    """The tree in reading order, indented by container depth."""
    lines = []
    for n in nodes:
        depth = n['container'].count('/')
        lines.append('  ' * depth + spoken(n, mask))
    return lines


def read_png(path):
    """8-bit RGBA/RGB PNG -> (w, h, rows of (r, g, b, a)); Qt writes these."""
    data = Path(path).read_bytes()
    pos, idat, w, h, channels = 8, b'', 0, 0, 4
    while pos < len(data):
        length, kind = struct.unpack('>I4s', data[pos:pos + 8])
        chunk = data[pos + 8:pos + 8 + length]
        if kind == b'IHDR':
            w, h, depth, colour = struct.unpack('>IIBB', chunk[:10])
            assert depth == 8 and colour in (2, 6), (depth, colour)
            channels = 4 if colour == 6 else 3
        elif kind == b'IDAT':
            idat += chunk
        pos += 12 + length
    raw, stride, prev, rows = zlib.decompress(idat), w * channels, bytearray(w * channels), []
    for y in range(h):
        f, line = raw[y * (stride + 1)], bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            left = line[i - channels] if i >= channels else 0
            up, ul = prev[i], prev[i - channels] if i >= channels else 0
            if f == 1: line[i] = (line[i] + left) & 255
            elif f == 2: line[i] = (line[i] + up) & 255
            elif f == 3: line[i] = (line[i] + (left + up) // 2) & 255
            elif f == 4:
                pp = left + up - ul
                pa, pb, pc = abs(pp - left), abs(pp - up), abs(pp - ul)
                line[i] = (line[i] + (left if pa <= pb and pa <= pc else up if pb <= pc else ul)) & 255
        rows.append([tuple(line[x * channels:(x + 1) * channels]) + ((255,) if channels == 3 else ())
                     for x in range(w)])
        prev = line
    return w, h, rows


def luminance(rgb):
    def lin(c):
        c /= 255
        return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4
    r, g, b = (lin(c) for c in rgb)
    return 0.2126 * r + 0.7152 * g + 0.0722 * b


def contrast(l1, l2):
    hi, lo = max(l1, l2), min(l1, l2)
    return (hi + 0.05) / (lo + 0.05)


def region_contrast(rows, box, under):
    """Contrast of a control's ink against its own background, with the
    window composited over a flat `under` picture. The background is the
    region's most common colour; the ink is the fifth most distant pixel
    from it, so a glyph has to put real ink down (a few stray antialiasing
    pixels cannot pass for it) while a 10pt label still counts."""
    x0, y0, x1, y1 = box
    lums = []
    for y in range(max(0, y0), min(len(rows), y1)):
        for x in range(max(0, x0), min(len(rows[0]), x1)):
            r, g, b, alpha = rows[y][x]
            k = alpha / 255
            lums.append(round(luminance(tuple(c * k + u * (1 - k) for c, u in zip((r, g, b), under))), 4))
    if not lums:
        return None
    bg = max(set(lums), key=lums.count)
    far = sorted(lums, key=lambda v: abs(v - bg))
    return contrast(bg, far[max(0, len(far) - 5)])
