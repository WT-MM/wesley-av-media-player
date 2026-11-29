"""The editor's shortcut table, rendered from its command registry.

`render(commands)` turns a test_editor_commands record's list (the
`editorcommands` seam: EditorActions.all) into the Markdown table that
docs/EDITOR.md carries between its `shortcuts:begin` / `shortcuts:end`
markers; ui_editordocs fails when the two differ, so a key or label change
must be reflected in the user guide (paste the table it prints)."""

BEGIN = '<!-- shortcuts:begin (generated from EditorActions.all; ui_editordocs checks it) -->'
END = '<!-- shortcuts:end -->'


def render(commands):
    rows = ['| Shortcut | Command |', '| --- | --- |']
    for c in commands:
        if not c.get('key'):
            continue
        # (Escaped so a | or ` key cannot break the Markdown table.)
        key = (c.get('keyName') or c['key']).replace('|', '\\\\|').replace('`', '\\`')
        rows.append(f"| {key} | {c['text'].replace('|', '\\\\|')} |")
    return '\n'.join(rows)


def section(doc_text):
    a = doc_text.index(BEGIN) + len(BEGIN)
    b = doc_text.index(END)
    return doc_text[a:b].strip()
