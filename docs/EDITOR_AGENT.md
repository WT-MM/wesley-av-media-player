# Driving the open timeline

Open **View > Terminal**, or hold **Control** and press the grave-accent key. The resizable dock starts a login shell in the saved project’s directory. An untitled project starts in your home directory. Drag the top edge to resize. **Float** moves the live session into a separate window. **Dock** returns it below the timeline. Hide and reopen the dock to return to the same process. After the shell exits, **Restart** starts in the current project’s folder.

## Quick start for an agent

Run these commands inside the dock. A CLI agent launched there inherits the same environment.

```sh
wamctl help --json
wamctl summary
wamctl tracks
wamctl clips
wamctl add-marker '{"at":2,"name":"Review cut","colour":4}'
wamctl markers
wamctl undo
```

Read the summary for the project path, format, duration, available sources and export queue. Read the tracks to resolve names such as V1 to stable numeric IDs. Clip positions and durations are timeline seconds. Clip `in` and `out` refer to source seconds, with an exclusive out point. Placement and navigation round to project frames. Selection returns clip IDs, including selected linked partners.

A successful command prints `{"ok":true,"result":...}` and exits zero. An editor refusal prints a structured error such as `{"ok":false,"error":{"code":"missing_clip","message":"Unknown clip ID"}}` and exits nonzero. Validate the result of every command. A connection loss after sending a write leaves its outcome uncertain. Read back the relevant state before retrying.

### Commands

Pass one JSON object after the command. Commands with no arguments accept an omitted object. `wamctl help --json` provides the machine-readable signatures, types and property ranges offline.

| Command | Arguments | Result or effect |
| --- | --- | --- |
| `summary` | | Project name, path, format, counts, duration, save and history state, sources, export jobs |
| `tracks` | | Track IDs, names, kinds, locks, switches and clip counts |
| `clips` | Optional `track` ID | Clips with IDs, source and track IDs, timeline and source ranges, linked partner and editable properties |
| `markers` | | Timeline and clip markers ordered by timeline time. A zero `clip` denotes a timeline marker |
| `playhead`, `selection` | | Current time or selected clip IDs |
| `seek` | `at` | Pause and seek within the timeline |
| `select` | `ids` | Replace the selection. An empty array clears it |
| `add-marker` | `at`, optional `name` and `colour` (0–7) | Create a timeline marker. An occupied frame returns an error |
| `insert-clip` | `source`, `track`, `at` | Ripple-insert a bin source using the editor’s drop path and linked-audio rules. Returns the new primary clip ID |
| `move-clip` | `id`, `track`, `at` | Place an existing clip on a compatible track at an absolute timeline position |
| `trim-clip` | `id`, `edge` (`start` or `end`), `at` | Move one edge to an absolute timeline position |
| `delete-clip` | `id`, optional `ripple` | Lift the clip and its linked partner. Set `ripple` to true to close the deleted span |
| `set-clip-property` | `id`, `property`, `value` | Set label, speed, gain, fade length, position, scale or opacity under the inspector’s model constraints |
| `undo`, `redo` | | Traverse one step in the shared editor history |
| `save` | Optional absolute `path` ending in `.wamedit` | Atomically save to the current or requested project file |
| `export-start` | Absolute `path` for a new file ending in `summary.exportSuffix` | Submit the whole timeline using the current editor preset. Poll `summary.exports` for completion or failure |

### Undo and file outputs

Each successful edit, agent navigation command, save checkpoint and export submission adds one entry to the editor’s existing bounded undo history. Timeline commands made in the UI interleave with agent commands. Undo and Redo traverse this history from either interface. Rejected arguments and refused edits leave the project, selection and history intact.

Undoing **save** restores the previous project path and saved-state checkpoint, including the dirty indicator. Redo reinstates the checkpoint. The bytes already written stay on disk. Undoing **export-start** withdraws its queue entry and cancels a running render. A completed output stays on disk. Redo requeues unfinished work from the original project snapshot, or restores the receipt for a completed render. Clearing a finished receipt in the UI also clears the receipt that Undo could withdraw.

### Two worked examples

Both examples use Python 3 and the bundled client. Run each code block in the terminal. The scripts stop at the first refused edit. Earlier successful edits remain individually undoable.

**Close gaps on V1.** Move clips from left to right, accumulating each clip’s timeline duration. With retimed footage, use the first frame at or after the preceding clip’s end.

```sh
python3 - <<'PY'
import json, math, subprocess

def ctl(command, **args):
    p = subprocess.run(["wamctl", command, json.dumps(args)], capture_output=True, text=True)
    reply = json.loads(p.stdout)
    if not reply["ok"]:
        raise SystemExit(reply["error"])
    return reply["result"]

v1 = next(t["id"] for t in ctl("tracks") if t["name"] == "V1")
frame = ctl("summary")["frameDuration"]
next_frame = 0
for clip in ctl("clips", track=v1):
    start = next_frame * frame
    if clip["position"] > start + 1e-8:
        ctl("move-clip", id=clip["id"], track=v1, at=start)
    else:
        start = clip["position"]
    next_frame = math.ceil((start + clip["duration"]) / frame - 1e-8)
PY
```

**Add a marker at every cut on V1.** A cut here is a boundary where two clips touch. The script skips gaps and existing timeline markers, so it can be repeated.

```sh
python3 - <<'PY'
import json, subprocess

def ctl(command, **args):
    p = subprocess.run(["wamctl", command, json.dumps(args)], capture_output=True, text=True)
    reply = json.loads(p.stdout)
    if not reply["ok"]:
        raise SystemExit(reply["error"])
    return reply["result"]

v1 = next(t["id"] for t in ctl("tracks") if t["name"] == "V1")
frame = ctl("summary")["frameDuration"]
clips = ctl("clips", track=v1)
occupied = {round(m["at"] / frame) for m in ctl("markers") if m["clip"] == 0}
for left, right in zip(clips, clips[1:]):
    at = right["position"]
    index = round(at / frame)
    if abs(left["position"] + left["duration"] - at) < 1e-8 and index not in occupied:
        ctl("add-marker", at=at, name=f"Cut to clip {right['id']}", colour=4)
        occupied.add(index)
PY
```

## Transport and terminal implementation

The first open creates one local Unix-domain listener for this editor instance. The socket lives in a private mode-0700 directory and has mode 0600. The shell receives the path in `WAM_EDITOR_SOCKET` and the bundled client’s directory on `PATH`. To use the client from a second shell under the same account, copy those values from the dock. The endpoint always follows the project currently open in that instance. Closing the editor window retains the project and shell. Quitting WAM releases the PTY and removes the endpoint.

Each client connects once, writes UTF-8 JSON followed by a newline, reads one newline-terminated JSON reply, and disconnects. A request has exactly two fields, for example `{"command":"clips","args":{"track":2}}`. Requests are limited to 64 KiB. The editor validates arguments and executes each request on its UI thread. A multi-command script can interleave with another client or the UI.

The Rust core uses `libc 0.2.177` for the Unix PTY and `vt100 0.16.2` for its `vte`-based parser, primary and alternate grids, terminal attributes and bounded scrollback. Both dependencies and their transitive sources are pinned and vendored beside the crate. CMake builds offline. The Qt item watches the nonblocking PTY descriptor and keeps a separate scene-graph texture per visible row. Only changed rows repaint. The cursor is steady, with no blink timer.

Scrollback holds 1,000 rows. Drag to select text. Copy uses Command-C on macOS or Ctrl-Shift-C on Linux. Without a selection it copies the visible grid. Paste uses Command-V or Ctrl-Shift-V and honors bracketed paste. The wheel scrolls history, sends wheel reports to SGR-mouse TUIs, or navigates an alternate-screen application. Physical Ctrl-C reaches the foreground process. The prototype targets Unix desktops and has been exercised on macOS.
