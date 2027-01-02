#!/usr/bin/env python3
"""Writes the synthetic seed corpus for every harness in tests/fuzz/.

    make_seeds.py <output-dir> [--ffmpeg PATH] [--ffprobe PATH]

Containers come from ffmpeg lavfi sources (tiny pictures, one second, so each
file stays well under 100 KB); Matroska layouts ffmpeg does not write (lacing,
BlockGroups with durations, PGS and VobSub tracks) and every leaf-parser input
are assembled here byte by byte. No private media is used. The output is
<output-dir>/<harness>/<seed>; see docs/FUZZING.md for what happens next.
"""
import argparse
import json
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

FUZZ = b"FUZZ"  # fuzz_support.hpp splitInput delimiter


# ---------------------------------------------------------------------------
# EBML writer (the Python twin of tests/support/ebml_builder.hpp)
# ---------------------------------------------------------------------------

def ebml_id(value):
    return value.to_bytes((value.bit_length() + 7) // 8, "big")


def ebml_size(n):
    for width in range(1, 9):
        if n < (1 << (7 * width)) - 1:  # all-ones is reserved for "unknown"
            return (n | (1 << (7 * width))).to_bytes(width, "big")
    raise ValueError(n)


def el(id_, payload):
    return ebml_id(id_) + ebml_size(len(payload)) + payload


def uint(id_, value):
    return el(id_, value.to_bytes(max(1, (value.bit_length() + 7) // 8), "big"))


def flt(id_, value):
    return el(id_, struct.pack(">d", value))


def text(id_, value):
    return el(id_, value.encode())


EBML_HEADER = el(0x1A45DFA3, uint(0x4286, 1) + uint(0x42F7, 1) + uint(0x42F2, 4) +
                 uint(0x42F3, 8) + text(0x4282, "matroska") + uint(0x4287, 4) +
                 uint(0x4285, 2))


def track_entry(number, kind, codec, private=b"", extra=b""):
    body = uint(0xD7, number) + uint(0x73C5, number) + uint(0x83, kind) + text(0x86, codec)
    if private:
        body += el(0x63A2, private)
    return el(0xAE, body + extra)


def simple_block(track, timecode, payload, flags=0x80):
    return el(0xA3, ebml_size(track) + struct.pack(">hB", timecode, flags) + payload)


def block_group(track, timecode, payload, duration):
    block = el(0xA1, ebml_size(track) + struct.pack(">hB", timecode, 0) + payload)
    return el(0xA0, block + uint(0x9B, duration))


def laced_block(track, timecode, frames, lacing):
    """SimpleBlock with Xiph (1), fixed (2) or EBML (3) lacing."""
    head = ebml_size(track) + struct.pack(">hB", timecode, 0x80 | (lacing << 1))
    head += bytes([len(frames) - 1])
    if lacing == 1:
        for frame in frames[:-1]:
            n = len(frame)
            head += b"\xff" * (n // 255) + bytes([n % 255])
    elif lacing == 3:
        head += ebml_size(len(frames[0]))
        for prev, frame in zip(frames[:-2], frames[1:-1]):
            delta = len(frame) - len(prev)
            # Signed EBML lacing value: 1-byte or 2-byte biased form.
            if -63 <= delta <= 63:
                head += bytes([0x80 | (delta + 63)])
            else:
                head += (0x4000 | (delta + 8191)).to_bytes(2, "big")
    return el(0xA3, head + b"".join(frames))


def matroska(tracks, clusters, duration_ms=1000.0, cue_track=None):
    """cue_track: also write Cues with one CuePoint per Cluster for that track."""
    info = el(0x1549A966, uint(0x2AD7B1, 1_000_000) + flt(0x4489, duration_ms) +
              text(0x4D80, "fuzz") + text(0x5741, "fuzz"))
    body = info + el(0x1654AE6B, b"".join(tracks))
    points = b""
    for timecode, data in clusters:
        points += el(0xBB, uint(0xB3, timecode) +
                     el(0xB7, uint(0xF7, cue_track or 1) + uint(0xF1, len(body))))
        body += data
    if cue_track is not None:
        body += el(0x1C53BB6B, points)
    return EBML_HEADER + el(0x18538067, body)


def indexed_subtitles(codec, blocks, private=b"", extra=b"", named=lambda i: True):
    """One subtitle track as mkvmerge writes it: every Block in the Cues, with
    its place in the Cluster, and its count in the track's tags."""
    date = 820_454_400 * 10**9
    info = el(0x1549A966, uint(0x2AD7B1, 1_000_000) + text(0x5741, "mkvmerge") + el(0x4461, date.to_bytes(8, "big")))
    tracks = el(0x1654AE6B, track_entry(1, 0x11, codec, private, extra))

    def seek_head(cues, tags):
        return el(0x114D9B74, b"".join(el(0x4DBB, el(0x53AB, ebml_id(i)) + el(0x53AC, at.to_bytes(4, "big")))
                                       for i, at in ((0x1C53BB6B, cues), (0x1254C367, tags))))

    body, points = seek_head(0, 0) + info + tracks, b""
    for i, payload in enumerate(blocks):
        head = uint(0xE7, i * 1000)
        if named(i):
            points += el(0xBB, uint(0xB3, i * 1000 + 10) +
                         el(0xB7, uint(0xF7, 1) + uint(0xF1, len(body)) + uint(0xF0, len(head))))
        body += el(0x1F43B675, head + block_group(1, 10, payload, 500))
    cues_at = len(body)
    body += el(0x1C53BB6B, points)
    tags_at = len(body)
    body += el(0x1254C367, el(0x7373, el(0x63C0, uint(0x63C5, 1)) + b"".join(
        el(0x67C8, text(0x45A3, name) + text(0x4487, value)) for name, value in (
            ("NUMBER_OF_FRAMES", str(len(blocks))),
            ("_STATISTICS_WRITING_APP", "mkvmerge"), ("_STATISTICS_WRITING_DATE_UTC", "2027-01-01 00:00:00")))))
    head = seek_head(cues_at, tags_at)
    return EBML_HEADER + el(0x18538067, head + body[len(head):])


def chapter(start_ns, title, hidden=False, enabled=True, nested=b""):
    body = uint(0x73C4, start_ns + 1) + uint(0x91, start_ns)
    if hidden:
        body += uint(0x98, 1)
    if not enabled:
        body += uint(0x4598, 0)
    return el(0xB6, body + el(0x80, el(0x85, title) + text(0x437C, "eng")) + nested)


def edition(atoms, ordered=False, default=False):
    return el(0x45B9, uint(0x45DD, int(ordered)) + uint(0x45DB, int(default)) + b"".join(atoms))


def matroska_chapters(editions):
    """A file with one text track and a Chapters element, no media."""
    body = el(0x1549A966, uint(0x2AD7B1, 1_000_000)) + el(0x1654AE6B, track_entry(1, 0x11, "S_TEXT/UTF8"))
    body += el(0x1043A770, b"".join(editions)) + el(0x1F43B675, uint(0xE7, 0))
    return EBML_HEADER + el(0x18538067, body)


def box(kind, payload):
    return struct.pack(">I", 8 + len(payload)) + kind + payload


def nero_chapters(entries, version):
    body = bytes([version, 0, 0, 0]) + (bytes(4) if version else b"") + bytes([len(entries)])
    for start, title in entries:
        body += struct.pack(">QB", start, len(title)) + title
    return box(b"ftyp", b"isom" + bytes(4)) + box(b"moov", box(b"udta", box(b"chpl", body)))


def cluster(timecode, blocks):
    return timecode, el(0x1F43B675, uint(0xE7, timecode) + b"".join(blocks))


# ---------------------------------------------------------------------------
# Bitmap subtitle payloads (ports of tests/subtitle_bitmap_test.cpp helpers)
# ---------------------------------------------------------------------------

def segment(kind, payload):
    return bytes([kind]) + struct.pack(">H", len(payload)) + payload


def pgs_show(forced=False):
    pcs = struct.pack(">HHBHBBBB", 100, 50, 0x10, 0, 0x80, 0, 0, 1)
    pcs += struct.pack(">HBBHH", 0, 0, 0x40 if forced else 0, 5, 7)
    wds = bytes([1, 0]) + struct.pack(">HHHH", 5, 7, 2, 2)
    pds = bytes([0, 0, 1, 235, 128, 128, 255, 2, 82, 240, 90, 255])
    rle = bytes([1, 1, 0, 0, 1, 1, 0, 0])
    ods = struct.pack(">HBB", 0, 0, 0xC0) + (len(rle) + 4).to_bytes(3, "big")
    ods += struct.pack(">HH", 2, 2) + rle
    return (segment(0x16, pcs) + segment(0x17, wds) + segment(0x14, pds) +
            segment(0x15, ods) + segment(0x80, b""))


def pgs_clear():
    return segment(0x16, struct.pack(">HHBHBBBB", 100, 50, 0x10, 1, 0, 0, 0, 0)) + \
        segment(0x80, b"")


def vobsub_packet(stop_delay=50, forced=False, with_stop=True):
    p = bytearray(4)
    top = len(p)
    p += bytes([0, 1, 0, 1])
    bottom = len(p)
    p += bytes([0, 2, 0, 2])
    control = len(p)
    p += b"\0\0"
    next_field = len(p)
    p += b"\0\0"
    if forced:
        p += b"\0"
    p += bytes([1, 3, 0x32, 0x10, 4, 0xFF, 0xF0, 5, 0, 0xA0, 0x0D, 1, 0x40, 0x17, 6])
    p += struct.pack(">HH", top, bottom) + b"\xff"
    second = control
    if with_stop:
        second = len(p)
        p += struct.pack(">HH", stop_delay, second) + bytes([2, 0xFF])
    p[next_field:next_field + 2] = struct.pack(">H", second)
    p[0:2] = struct.pack(">H", len(p))
    p[2:4] = struct.pack(">H", control)
    return bytes(p)


IDX = (b"# VobSub index file, v7\nsize: 720x480\norg: 0, 0\nscale: 100%, 100%\n"
       b"alpha: 100%\npalette: 000000, ffffff, ff0000, 00ff00, 0000ff, ffff00, 00ffff,"
       b" ff00ff, 808080, 404040, c0c0c0, 800000, 008000, 000080, 808000, 800080\n"
       b"langidx: 0\nid: en, index: 0\n")


# ---------------------------------------------------------------------------
# Text inputs
# ---------------------------------------------------------------------------

SRT = (b"1\n00:00:00,100 --> 00:00:00,400\n<b>Hello</b> <i>world</i>\n\n"
       b"2\r\n00:00:00,500 --> 00:00:00,900\r\n<font color=\"red\">second</font>\r\nline two\r\n\r\n"
       b"3\n00:00:00,800 --> 00:00:01,000\n{\\an8}overlap\n\n")
ASS = (b"[Script Info]\nScriptType: v4.00+\nPlayResX: 384\nPlayResY: 288\n\n"
       b"[V4+ Styles]\nFormat: Name, Fontname, Fontsize, PrimaryColour, Bold, Italic, Alignment\n"
       b"Style: Default,Arial,16,&Hffffff,0,0,2\n\n[Events]\n"
       b"Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
       b"Dialogue: 0,0:00:00.10,0:00:00.40,Default,,0,0,0,,{\\b1}Hello{\\b0}\\Nworld\n"
       b"Dialogue: 1,0:00:00.50,0:00:00.90,Default,,0,0,0,,{\\pos(10,20)\\i1}second\\hthing\n")
VTT = (b"WEBVTT\n\nNOTE a comment\n\n00:00.100 --> 00:00.400 align:start\n<v Bob>Hello</v> <c.red>world</c>\n\n"
       b"cue2\n00:00:00.500 --> 00:00:00.900\n<b>second</b> &amp; &lt;third&gt;\n\n")


def tx3g_sample(text_bytes, styles):
    out = struct.pack(">H", len(text_bytes)) + text_bytes
    if styles:
        records = b"".join(struct.pack(">HHHBBBBBB", s, e, 1, flags, 18, 255, 255, 255, 255)
                           for s, e, flags in styles)
        out += struct.pack(">I", 10 + len(records)) + b"styl" + struct.pack(">H", len(styles)) + records
    return out


# ---------------------------------------------------------------------------
# ffmpeg
# ---------------------------------------------------------------------------

VIDEO = ["-f", "lavfi", "-i", "testsrc2=size=64x48:rate=10:duration=1"]
VIDEO64 = ["-f", "lavfi", "-i", "testsrc2=size=64x64:rate=10:duration=1"]
AUDIO = ["-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000:duration=1"]
AUDIO44 = ["-f", "lavfi", "-i", "sine=frequency=440:sample_rate=44100:duration=1"]


class Tools:
    def __init__(self, ffmpeg, ffprobe, scratch):
        self.ffmpeg, self.ffprobe, self.scratch = ffmpeg, ffprobe, scratch

    def make(self, name, args):
        out = self.scratch / name
        cmd = [self.ffmpeg, "-y", "-nostdin", "-loglevel", "error", *args, str(out)]
        result = subprocess.run(cmd, capture_output=True)
        if result.returncode != 0 or not out.exists():
            print(f"skip {name}: {result.stderr.decode(errors='replace').strip()[:200]}",
                  file=sys.stderr)
            return None
        return out

    def probe(self, path, what):
        args = [self.ffprobe, "-v", "error", "-show_data", "-of", "json", str(path)]
        args += ["-show_streams"] if what == "streams" else ["-show_packets"]
        return json.loads(subprocess.run(args, capture_output=True, check=True).stdout)


def hexdump_bytes(dump):
    out = bytearray()
    for line in dump.splitlines():
        m = re.match(r"^[0-9a-f]{8}: ((?:[0-9a-f]{2,4} ?)+)", line.strip())
        if m:
            out += bytes.fromhex(m.group(1).replace(" ", ""))
    return bytes(out)


def extradata(tools, path, index):
    stream = tools.probe(path, "streams")["streams"][index]
    return hexdump_bytes(stream.get("extradata", "")), stream


def packets(tools, path, index, limit=8):
    data = tools.probe(path, "packets")["packets"]
    return [hexdump_bytes(p.get("data", "")) for p in data if p["stream_index"] == index][:limit]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("output", type=pathlib.Path)
    parser.add_argument("--ffmpeg", default=shutil.which("ffmpeg"))
    parser.add_argument("--ffprobe", default=shutil.which("ffprobe"))
    options = parser.parse_args()
    if not options.ffmpeg or not options.ffprobe:
        sys.exit("ffmpeg and ffprobe are required")
    out = options.output
    seeds = {}

    def put(harness, name, data):
        seeds.setdefault(harness, {})[name] = data

    # Scratch lives beside the output, never in a system temp directory.
    out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out, prefix=".scratch-") as scratch_dir:
        tools = Tools(options.ffmpeg, options.ffprobe, pathlib.Path(scratch_dir))
        s = tools.scratch
        (s / "in.srt").write_bytes(SRT)
        (s / "in.ass").write_bytes(ASS)
        (s / "in.vtt").write_bytes(VTT)
        (s / "chapters.txt").write_text(";FFMETADATA1\n" + "".join(
            f"[CHAPTER]\nTIMEBASE=1/1000\nSTART={start}\nEND={start + 300}\ntitle={title}\n"
            for start, title in ((0, "Opening"), (300, "Caf\u00e9 \u7ae0"), (600, "End"))))
        chapters_in = ["-i", str(s / "chapters.txt")]
        two_audio = ["-map", "0:v", "-map", "1:a", "-map", "1:a", "-metadata:s:a:0", "language=eng",
                     "-metadata:s:a:0", "title=Main", "-metadata:s:a:1", "language=fre",
                     "-metadata:s:a:1", "title=Commentary"]
        srt_in = ["-i", str(s / "in.srt")]

        x264 = ["-c:v", "libx264", "-g", "5", "-bf", "2", "-pix_fmt", "yuv420p"]
        x265 = ["-c:v", "libx265", "-x265-params", "keyint=5:log-level=none", "-pix_fmt", "yuv420p"]
        containers = {
            # name: (args, harnesses)
            "h264-aac.mkv": (VIDEO + AUDIO + x264 + ["-c:a", "aac"], "mkv"),
            "hevc-ac3.mkv": (VIDEO + AUDIO + x265 + ["-c:a", "ac3"], "mkv"),
            "vp9-opus.webm": (VIDEO + AUDIO + ["-c:v", "libvpx-vp9", "-g", "5", "-c:a", "libopus"], "mkv"),
            "vp8-vorbis.webm": (VIDEO + AUDIO + ["-c:v", "libvpx", "-g", "5", "-c:a", "vorbis",
                                                 "-strict", "-2", "-ac", "2"], "mkv"),
            "av1-opus.webm": (VIDEO64 + AUDIO + ["-c:v", "libsvtav1", "-g", "5", "-preset", "12",
                                                 "-c:a", "libopus"], "mkv"),
            "mpeg4-mp3.mkv": (VIDEO + AUDIO44 + ["-c:v", "mpeg4", "-g", "5", "-c:a", "libmp3lame"], "mkv"),
            "mpeg2-eac3.mkv": (VIDEO + AUDIO + ["-c:v", "mpeg2video", "-g", "5", "-c:a", "eac3"], "mkv"),
            "h264-flac.mkv": (VIDEO + AUDIO + x264 + ["-c:a", "flac"], "mkv"),
            "h264-pcm.mkv": (VIDEO + AUDIO + x264 + ["-c:a", "pcm_s16le"], "mkv"),
            "aac.mka": (AUDIO + ["-c:a", "aac"], "mkv"),
            "opus.mka": (AUDIO + ["-c:a", "libopus"], "mkv"),
            "h264-clusters-live.mkv": (VIDEO + AUDIO + x264 + ["-c:a", "aac", "-live", "1",
                                                              "-cluster_time_limit", "200"], "mkv"),
            "h264-cues-front.mkv": (VIDEO + AUDIO + x264 + ["-c:a", "aac", "-cues_to_front", "1",
                                                           "-cluster_time_limit", "300"], "mkv"),
            "h264-srt-ass-vtt.mkv": (VIDEO + srt_in + ["-i", str(s / "in.ass"), "-i", str(s / "in.vtt"),
                                                       "-map", "0", "-map", "1", "-map", "2", "-map", "3"]
                                     + x264 + ["-c:s:0", "srt", "-c:s:1", "ass", "-c:s:2", "webvtt"], "mkv"),
            "h264-aac.ts": (VIDEO + AUDIO + x264 + ["-c:a", "aac"], "ts"),
            "hevc-ac3.ts": (VIDEO + AUDIO + x265 + ["-c:a", "ac3"], "ts"),
            "mpeg2-mp2.ts": (VIDEO + AUDIO + ["-c:v", "mpeg2video", "-g", "5", "-c:a", "mp2"], "ts"),
            "h264-eac3.ts": (VIDEO + AUDIO + x264 + ["-c:a", "eac3"], "ts"),
            "h264-latm.ts": (VIDEO + AUDIO + x264 + ["-c:a", "aac", "-mpegts_flags", "latm"], "ts"),
            "h264-aac.m2ts": (VIDEO + AUDIO + x264 + ["-c:a", "aac", "-mpegts_m2ts_mode", "1"], "ts"),
            "mpeg4-mp3.ts": (VIDEO + AUDIO44 + ["-c:v", "mpeg4", "-g", "5", "-c:a", "libmp3lame"], "ts"),
            "aac-only.ts": (AUDIO + ["-c:a", "aac"], "ts"),
            "h264-movtext.mp4": (VIDEO + srt_in + x264 + ["-c:s", "mov_text"], "mp4"),
            "h264-movtext.mov": (VIDEO + srt_in + ["-i", str(s / "in.vtt"), "-map", "0", "-map", "1",
                                                   "-map", "2"] + x264 + ["-c:s", "mov_text"], "mp4"),
            "aac-movtext-faststart.m4a": (AUDIO + srt_in + ["-c:a", "aac", "-c:s", "mov_text",
                                                            "-movflags", "+faststart", "-f", "mp4"], "mp4"),
            "h264-movtext-frag.mp4": (VIDEO + srt_in + x264 + ["-c:s", "mov_text", "-movflags",
                                                               "frag_keyframe+empty_moov"], "mp4"),
            "chapters.mkv": (AUDIO + chapters_in + ["-map_chapters", "1", "-c:a", "aac"], "chapters"),
            "chapters.mp4": (AUDIO + chapters_in + ["-map_chapters", "1", "-c:a", "aac"], "chapters"),
            "chapters.mov": (VIDEO + chapters_in + ["-map_chapters", "1"] + x264, "chapters"),
            "tracks-aac-ac3.mkv": (VIDEO + AUDIO + two_audio + x264 + ["-c:a:0", "aac", "-c:a:1", "ac3"], "tracks"),
            "tracks-aac-ac3.ts": (VIDEO + AUDIO + two_audio + x264 + ["-c:a:0", "aac", "-c:a:1", "ac3"], "tracks"),
            "tracks-mp3-eac3.m2ts": (VIDEO + AUDIO + two_audio + x264 + [
                "-c:a:0", "libmp3lame", "-c:a:1", "eac3", "-mpegts_m2ts_mode", "1"], "tracks"),
            "tracks-aac.mp4": (VIDEO + AUDIO + two_audio + x264 + ["-c:a", "aac"], "tracks"),
            "tracks-frag.mp4": (VIDEO + AUDIO + x264 + ["-c:a", "aac", "-movflags",
                                                        "frag_keyframe+empty_moov"], "tracks"),
            "wma.asf": (AUDIO44 + ["-c:a", "wmav2", "-b:a", "32k", "-f", "asf"], None),
            # Rate, channels and bit rate pick the band layout, LSP versus VLC
            # exponents and noise coding, so each variant opens other paths.
            "wma-stereo-128k.asf": (AUDIO44 + ["-c:a", "wmav2", "-ac", "2", "-b:a", "128k", "-f", "asf"], None),
            "wma-22k-32k.asf": (AUDIO + ["-c:a", "wmav2", "-ar", "22050", "-b:a", "32k", "-f", "asf"], None),
            "wma-48k-stereo-64k.asf": (AUDIO + ["-c:a", "wmav2", "-ac", "2", "-b:a", "64k", "-f", "asf"], None),
            "adpcm_ms.wav": (AUDIO44 + ["-c:a", "adpcm_ms", "-ac", "2"], None),
            "adpcm_ima.wav": (AUDIO44 + ["-c:a", "adpcm_ima_wav", "-ac", "1"], None),
            "h264.h264": (VIDEO + x264 + ["-f", "h264"], None),
            "hevc.hevc": (VIDEO + x265 + ["-f", "hevc"], None),
            "aac.adts": (AUDIO + ["-c:a", "aac", "-f", "adts"], None),
            "aac.latm": (AUDIO + ["-c:a", "aac", "-f", "latm"], None),
            "ac3.ac3": (AUDIO + ["-c:a", "ac3", "-f", "ac3"], None),
            "eac3.eac3": (AUDIO + ["-c:a", "eac3", "-f", "eac3"], None),
            "mp3.mp3": (AUDIO44 + ["-c:a", "libmp3lame", "-f", "mp3"], None),
            "mpeg4.m4v": (VIDEO + ["-c:v", "mpeg4", "-f", "m4v"], None),
            "vp9.mp4": (VIDEO + ["-c:v", "libvpx-vp9", "-g", "5"], None),
            "av1.mp4": (VIDEO64 + ["-c:v", "libsvtav1", "-preset", "12", "-g", "5"], None),
        }
        made = {}
        for name, (args, group) in containers.items():
            path = tools.make(name, args)
            if path is None:
                continue
            made[name] = path
            data = path.read_bytes()
            if group == "mkv":
                put("matroska", name, data)
                put("matroska_subtitles", name, data)
                if "pcm" not in name and not name.endswith(".mka"):
                    put("quicklook", name, data)
            elif group == "ts":
                put("mpegts", name, data)
                put("quicklook", name, data)
                put("ts_packet", name, data[:4096])
            elif group == "mp4":
                put("mp4_subtitles", name, data)
                put("track_inventory", name, data)
            elif group == "chapters":
                put("chapters", name, data)
            if "frag" in name:
                put("fragmented_mp4", name, data)
            if group in ("ts", "tracks"):
                put("track_inventory", name, data)

        # Codec configuration records, prefixed with video_config's selector.
        selectors = {  # codec index, kind index (fuzz_video_config.cpp tables)
            "h264-aac.mkv": (0, 1), "hevc-ac3.mkv": (1, 2), "av1-opus.webm": (2, 3),
            "av1.mp4": (2, 3), "vp9.mp4": (3, 4), "mpeg4-mp3.mkv": (5, 6), "mpeg2-eac3.mkv": (6, 6),
        }
        for name, (codec, kind) in selectors.items():
            if name in made:
                record, _ = extradata(tools, made[name], 0)
                if record:
                    put("video_config", name, bytes([codec, kind]) + record)
        for name in ("vp9-opus.webm", "vp8-vorbis.webm"):
            if name in made:
                frame = packets(tools, made[name], 0, 1)
                if frame:
                    put("video_config", name + "-keyframe", bytes([3 if "vp9" in name else 4, 0]) + frame[0][:64])
        if "mpeg4.m4v" in made:
            put("video_config", "mpeg4-vol", bytes([5, 0]) + made["mpeg4.m4v"].read_bytes()[:96])

        # Audio headers, prefixed with audio_codecs' selector.
        def first_packet(name, index):
            got = packets(tools, made[name], index, 1) if name in made else []
            return got[0] if got else None

        if "h264-aac.mkv" in made:
            put("audio_codecs", "aac-asc", b"\x00" + extradata(tools, made["h264-aac.mkv"], 1)[0])
        for name, sel in (("ac3.ac3", 1), ("eac3.eac3", 1)):
            if name in made:
                data = made[name].read_bytes()
                second = data.find(b"\x0b\x77", 2)
                put("audio_codecs", name, bytes([sel]) + (data[:second * 2] if second > 0 else data[:2048]))
        if "mp3.mp3" in made:
            put("audio_codecs", "mp3", b"\x02" + made["mp3.mp3"].read_bytes()[:2048])
        if "opus.mka" in made:
            head = extradata(tools, made["opus.mka"], 0)[0]
            put("audio_codecs", "opus-head", b"\x03" + head)
            packet = first_packet("opus.mka", 0)
            if packet:
                put("audio_codecs", "opus-packet", b"\x03" + packet[:64])
        if "vp8-vorbis.webm" in made:
            put("audio_codecs", "vorbis-private", b"\x04" + extradata(tools, made["vp8-vorbis.webm"], 1)[0])
        if "h264-flac.mkv" in made:
            streaminfo = extradata(tools, made["h264-flac.mkv"], 1)[0]
            put("audio_codecs", "flac-private", b"\x05fLaC\x80" + len(streaminfo).to_bytes(3, "big") + streaminfo)
        for wma_name in [n for n in made if n.startswith("wma")]:
            record, stream = extradata(tools, made[wma_name], 0)
            rate = int(stream["sample_rate"])
            channels = int(stream["channels"])
            block = int(stream.get("block_align") or 0) or len(first_packet(wma_name, 0) or b"") or 1487
            bitrate = int(stream.get("bit_rate") or 32000)
            wfx = struct.pack("<HHIIHHH", 0x0161, channels, rate, bitrate // 8, block, 0, len(record)) + record
            put("audio_codecs", wma_name, b"\x06" + wfx)
            payloads = packets(tools, made[wma_name], 0, 6)
            put("wma", wma_name, wfx + b"".join(FUZZ + p for p in payloads))
            if len(record) >= 6:
                # flags bit 0 off: LSP exponents instead of VLC (ffmpeg never
                # encodes these, so only a flipped bit reaches that decoder).
                lsp = bytearray(wfx)
                lsp[18 + 4] &= 0xFE
                put("wma", wma_name + "-lsp", bytes(lsp) + b"".join(FUZZ + p for p in payloads))
        for name, sel in (("adpcm_ms.wav", 7), ("adpcm_ima.wav", 8)):
            if name in made:
                wav = made[name].read_bytes()
                fmt = wav.find(b"fmt ")
                fmt_size = struct.unpack("<I", wav[fmt + 4:fmt + 8])[0]
                wfx = wav[fmt + 8:fmt + 8 + fmt_size]
                data_at = wav.find(b"data")
                block = struct.unpack("<H", wfx[12:14])[0]
                blocks = wav[data_at + 8:data_at + 8 + 2 * block]
                put("audio_codecs", name, bytes([sel]) + wfx + FUZZ + blocks)

        # Elementary streams for the TS leaf parsers.
        for name in ("h264.h264", "hevc.hevc", "aac.adts", "aac.latm"):
            if name in made:
                put("ts_packet", name, made[name].read_bytes()[:4096])
        # Matroska layouts ffmpeg never writes.
        aac_asc = bytes([0x11, 0x90])  # AAC-LC 48 kHz stereo
        fake_aac = [bytes([0x21, 0x10 + i]) + bytes(20 + 3 * i) for i in range(4)]
        # A real avcC and access units, lifted from the ffmpeg-made H.264 file.
        v_avc, _ = extradata(tools, made["h264-aac.mkv"], 0)
        keyframe, *_ = packets(tools, made["h264-aac.mkv"], 0, 1)
        for lacing, label in ((1, "xiph"), (2, "fixed"), (3, "ebml")):
            frames = fake_aac if lacing != 2 else [fake_aac[0]] * 4
            put("matroska", f"laced-{label}.mkv", matroska(
                [track_entry(1, 2, "A_AAC", aac_asc, el(0xE1, flt(0xB5, 48000.0) + uint(0x9F, 2)))],
                [cluster(0, [laced_block(1, 0, frames, lacing), laced_block(1, 85, frames, lacing)])]))
        video_track = track_entry(1, 1, "V_MPEG4/ISO/AVC", v_avc,
                                  uint(0x23E383, 100_000_000) + el(0xE0, uint(0xB0, 64) + uint(0xBA, 48)))
        put("matroska", "avc-blockgroups-cues.mkv", matroska(
            [video_track],
            [cluster(0, [simple_block(1, 0, keyframe), block_group(1, 100, keyframe, 100)]),
             cluster(200, [simple_block(1, 0, keyframe)])], cue_track=1))
        put("quicklook", "avc-blockgroups-cues.mkv", seeds["matroska"]["avc-blockgroups-cues.mkv"])
        text_tracks = [track_entry(2, 0x11, "S_TEXT/UTF8"), track_entry(3, 0x11, "S_TEXT/ASS", ASS[:300]),
                       track_entry(4, 0x11, "S_TEXT/WEBVTT")]
        put("matroska_subtitles", "text-blockgroups.mkv", matroska(
            [video_track] + text_tracks,
            [cluster(0, [simple_block(1, 0, keyframe), block_group(2, 10, b"<i>hi</i>", 300),
                         block_group(3, 20, b"0,0,Default,,0,0,0,,{\\b1}hey", 300),
                         block_group(4, 30, b"<b>vtt</b>", 300), simple_block(2, 400, b"no duration")])]))
        put("matroska_subtitles", "pgs-vobsub.mkv", matroska(
            [video_track, track_entry(2, 0x11, "S_HDMV/PGS"), track_entry(3, 0x11, "S_VOBSUB", IDX)],
            [cluster(0, [simple_block(1, 0, keyframe), simple_block(2, 10, pgs_show()),
                         block_group(3, 20, vobsub_packet(), 500), simple_block(2, 600, pgs_clear()),
                         block_group(3, 700, vobsub_packet(with_stop=False), 0)])]))

    # Subtitle tracks with an index, as mkvmerge writes them: whole, with a third
    # left out, compressed, and as pictures.
    lines = [f"line {i}".encode() for i in range(6)]
    packed = el(0x6D80, el(0x6240, el(0x5034, uint(0x4254, 0))))
    put("matroska_subtitles", "indexed.mkv", indexed_subtitles("S_TEXT/UTF8", lines))
    put("matroska_subtitles", "indexed-partly.mkv", indexed_subtitles("S_TEXT/UTF8", lines, named=lambda i: i % 3))
    put("matroska_subtitles", "indexed-zlib.mkv", indexed_subtitles(
        "S_TEXT/UTF8", [zlib.compress(line) for line in lines], extra=packed))
    put("matroska_subtitles", "indexed-pgs-zlib.mkv", indexed_subtitles(
        "S_HDMV/PGS", [zlib.compress(p) for p in (pgs_show(), pgs_clear()) * 2], extra=packed))
    # What a small zlib Block can ask for: 20,000 objects that nothing shows, and
    # 255 pictures of 4096x2160.
    ods = lambda number, width, height: segment(0x15, struct.pack(">HBB", number, 0, 0xC0) +
                                                    b"\0\0\5" + struct.pack(">HH", width, height) + b"\1")
    pcs = lambda count: segment(0x16, struct.pack(">HHBHBBBB", 1920, 1080, 16, 0, 0, 0, 0, count) + bytes(8 * count))
    many = pcs(0) + b"".join(ods(number, 1, 1) for number in range(20_000))
    large = pcs(255) + segment(0x14, bytes([0, 0, 1, 235, 128, 128, 255])) + ods(0, 4096, 2160)
    put("matroska_subtitles", "pgs-epoch-objects.mkv", indexed_subtitles(
        "S_HDMV/PGS", [zlib.compress(many, 9)], extra=packed))
    put("matroska_subtitles", "pgs-composition-pixels.mkv", indexed_subtitles(
        "S_HDMV/PGS", [zlib.compress(large, 9)] * 16, extra=packed))
    put("matroska_subtitles", "indexed-vobsub.mkv", indexed_subtitles("S_VOBSUB", [vobsub_packet()] * 3, IDX))

    # Chapter layouts ffmpeg never writes.
    second = 1_000_000_000
    put("chapters", "editions.mkv", matroska_chapters([
        edition([chapter(0, b"First")]),
        edition([chapter(9 * second, b"Finale"), chapter(0, "Caf\u00e9".encode()),
                 chapter(second, b"hidden", hidden=True), chapter(2 * second, b"off", enabled=False),
                 chapter(3 * second, b"nested", nested=chapter(4 * second, b"inner"))], default=True)]))
    put("chapters", "ordered.mkv", matroska_chapters([edition([chapter(0, b"Ordered")], ordered=True)]))
    for version in (0, 1):
        put("chapters", f"nero-v{version}.mp4", nero_chapters(
            [(0, b"One"), (40_000_000, b"\xfe\xff\x00T\x00w\x00o"), (30_000_000, b"\xffbad")], version))

    # Sidecar subtitles: media stem, subtitle name, contents.
    # Numbered: two of the names differ only in case.
    for name, body in (("Movie.srt", SRT), ("movie.en.srt", SRT), ("Movie.forced.ass", ASS),
                       ("movie.pt-BR.vtt", VTT), ("movie.ssa", ASS.replace(b"V4+", b"V4")),
                       ("other.txt", SRT), ("Movie.SRT", b"\xef\xbb\xbf" + SRT)):
        put("sidecar_subtitles", f"{len(seeds.get('sidecar_subtitles', {}))}-{name}", b"Movie" + FUZZ + name.encode() + FUZZ + body)

    # Bitmap subtitle payloads.
    put("pgs", "show-clear", pgs_show() + FUZZ + pgs_clear() + FUZZ + pgs_show(True))
    put("vobsub", "idx-two-packets", IDX + FUZZ + vobsub_packet() + FUZZ +
        vobsub_packet(forced=True, with_stop=False) + FUZZ + vobsub_packet(0))
    put("vobsub", "no-idx", FUZZ + vobsub_packet())

    # Text subtitles (selector byte: fuzz_text_subtitles.cpp).
    put("text_subtitles", "srt", b"\x00" + SRT)
    put("text_subtitles", "ass", b"\x01" + ASS)
    put("text_subtitles", "vtt", b"\x02" + VTT)
    put("text_subtitles", "sidecar-srt", b"\x83" + SRT)
    put("text_subtitles", "payload", b"\x04" + b"{\\b1}bold{\\b0} <i>it</i>\\N&amp;\r\nx")
    put("text_subtitles", "tx3g", b"\x05" + tx3g_sample("Héllo wörld".encode(), [(0, 5, 1), (6, 11, 2)]))

    # Captions: an AVCC SEI NAL carrying A/53 cc_data (selector 0: 4-byte lengths).
    cc = bytes([0xFC, 0x94, 0x2C, 0xFC, 0x94, 0x20, 0xFC, 0xC8, 0xE5, 0xFC, 0xEC, 0xEC,
                0xFC, 0x6F, 0x80, 0xFC, 0x94, 0x2F, 0xFD, 0x80, 0x80])
    t35 = bytes([0xB5, 0x00, 0x31]) + b"GA94" + bytes([0x03, 0x40 | (len(cc) // 3), 0xFF]) + cc + b"\xff"
    sei = bytes([0x06, 0x04, len(t35)]) + t35 + b"\x80"
    put("captions", "a53-sei", b"\x00" + sei[1:] + FUZZ + len(sei).to_bytes(4, "big") + sei)
    put("captions", "raw-cc", b"\x08" + FUZZ + bytes(x for i in range(0, len(cc), 3)
                                                  for x in (0x04, cc[i + 1], cc[i + 2])))

    # WMV3: hand-assembled Simple-profile packets from tests/software_wmv3_test.mm.
    seq = bytes([0x00, 0x01, 0x80, 0x01])
    frames = [bytes([0x00, 0x02, 0x17, 0x80]), bytes([0x21, 0x68, 0x00]), b"\x00",
              bytes([0x00, 0x02, 0x13, 0xB8, 0x00])]
    put("wmv3", "simple-16x16", bytes([15, 15]) + seq + b"".join(FUZZ + f for f in frames))
    put("wmv3", "simple-odd", bytes([16, 8]) + seq + FUZZ + frames[0] + FUZZ + frames[1])

    # State file.
    put("state_store", "state.tsv", b"volume 0.8\nprofile 1\nrestore 1\ntheme dark\nseek_step 5\n"
        b"hugs_video 0\npreserve_pitch 1\nscroll_gestures 1\nmax_volume 1.5\n"
        b"position \"/a/b.mkv\" 12.5\nposition \"/c \\\"d\\\".mp4\" 3\n")
    put("state_store", "state-framed.tsv", b"wam-state 1\nvolume 80\nat_end 2\nremember_volume 1\n"
        b"remember_speed 1\nremember_rotation 1\noutput_device \"uid:1\" \"Speakers\"\nrecent \"/a/b.mkv\"\n"
        b"subtitle_scale 120\nsubtitle_raise 5\nremember_queue 1\nqueue_current 1\nqueue \"/a/b.mkv\"\n"
        b"queue \"/c \\\"d\\\".mp4\"\nposition \"/a/b.mkv\" 12.5\n"
        b"memory \"/a/b.mkv\" 1 4352 2 1 0.25 80 1.5 \"\"\n"
        b"loop \"/a/b.mkv\" 3.25 9.5\nrotation \"/a/b.mkv\" 90 1 0\n"
        b"memory \"/c.mkv\" -1 0 3 0 -1.5 -1 0 \"c.en.srt\"\nend-state\n")

    for harness, files in seeds.items():
        directory = out / harness
        directory.mkdir(parents=True, exist_ok=True)
        for name, data in files.items():
            (directory / name).write_bytes(data)
    total = sum(len(d) for files in seeds.values() for d in files.values())
    print(f"{sum(len(f) for f in seeds.values())} seeds, {total} bytes, in {out}")


if __name__ == "__main__":
    main()
