#!/usr/bin/env python3
"""H.264 whose frames are two field pictures each, which x264 cannot write, in a
transport stream: field_pictures.py <out.ts> <frames> <fields in a PES: 1 or 2>.

Macroblocks are uncompressed (I_PCM), so this needs no encoder: 320x192, 25
frames a second, a key frame every second. Lines of the top field are bright and
those of the bottom field dark, and a bar moves from field to field."""
import sys

WIDTH, HEIGHT = 20, 12  # macroblocks of a frame
GOP = 25


class Bits:
    def __init__(self):
        self.bytes, self.value, self.count = bytearray(), 0, 0

    def u(self, value, width):
        for i in range(width - 1, -1, -1):
            self.value, self.count = self.value << 1 | (value >> i & 1), self.count + 1
            if self.count == 8:
                self.bytes.append(self.value)
                self.value = self.count = 0

    def ue(self, *values):
        for value in values:
            self.u(0, (value + 1).bit_length() - 1)
            self.u(value + 1, (value + 1).bit_length())

    def align(self):
        while self.count:
            self.u(0, 1)

    def finish(self):
        self.u(1, 1)
        self.align()
        return bytes(self.bytes)


def nal(header, body):
    out, zeros = bytearray(b'\0\0\0\1' + bytes([header])), 0
    for byte in body:
        if zeros >= 2 and byte <= 3:
            out.append(3)
            zeros = 0
        out.append(byte)
        zeros = zeros + 1 if byte == 0 else 0
    return bytes(out)


def parameter_sets():
    sps, pps = Bits(), Bits()
    sps.u(77 << 16 | 30, 24)  # Main, level 3
    sps.ue(0, 0, 0, 2, 1)     # id, 4 bits of frame_num, order type 0 with 6 bits, one reference
    sps.u(0, 1)
    sps.ue(WIDTH - 1, HEIGHT // 2 - 1)
    sps.u(0b00100, 5)         # fields, no MBAFF, direct_8x8, no cropping, no VUI
    pps.ue(0, 0)
    pps.u(0, 2)
    pps.ue(0, 0, 0)
    pps.u(0, 3)
    pps.ue(0, 0, 0)
    pps.u(0b100, 3)           # slices say how they are deblocked
    return nal(0x67, sps.finish()) + nal(0x68, pps.finish())


def field(frame, bottom):
    place = frame % GOP
    idr = place == 0 and not bottom
    bits = Bits()
    bits.ue(0, 7, 0)
    bits.u(place % 16, 4)
    bits.u(0b10 | bottom, 2)
    if idr:
        bits.ue(frame // GOP % 2)
    bits.u((2 * place + bottom) % 64, 6)
    bits.u(0, 2 if idr else 1)
    bits.ue(0, 1)
    bar = (2 * frame + bottom) * 2 % (WIDTH * 16)
    for _ in range(HEIGHT // 2):
        for column in range(WIDTH):
            bits.ue(25)
            bits.align()
            line = bytes(235 if bar <= column * 16 + x < bar + 8 else (90 if bottom else 150) + frame % 16 for x in range(16))
            bits.bytes += line * 16 + bytes([128]) * 128
    return nal(0x65 if idr else 0x61, bits.finish())


def table(number, ident, body):
    section = bytes([number, 0xB0, len(body) + 9, ident >> 8, ident & 255, 0xC1, 0, 0]) + body
    crc = 0xFFFFFFFF
    for byte in section:
        crc ^= byte << 24
        for _ in range(8):
            crc = (crc << 1 ^ (0x04C11DB7 if crc & 0x80000000 else 0)) & 0xFFFFFFFF
    return b'\0' + section + crc.to_bytes(4, 'big')


class Mux:
    def __init__(self):
        self.file, self.counters = bytearray(), {}

    def write(self, pid, data, clock=None, key=False):
        at = 0
        while at < len(data):
            field = b''
            if at == 0 and clock is not None:
                field = bytes([0x50 if key else 0x10]) + (clock << 15 | 0x7E00).to_bytes(6, 'big')
            take = min(184 - (len(field) + 1 if field else 0), len(data) - at)
            pad = 184 - take - (len(field) + 1 if field else 0)
            if pad and not field:
                field, pad = (b'\0', pad - 2) if pad > 1 else (b'', 0)
                adaptation = bytes([len(field) + pad]) + field + b'\xff' * pad
            else:
                adaptation = bytes([len(field) + pad]) + field + b'\xff' * pad if field else b''
            counter = self.counters[pid] = (self.counters.get(pid, 15) + 1) % 16
            packet = bytes([0x47, (0x40 if at == 0 else 0) | pid >> 8, pid & 255,
                            (0x30 if adaptation else 0x10) | counter]) + adaptation + data[at:at + take]
            assert len(packet) == 188
            self.file += packet
            at += take


def stamp(time):
    return bytes([0x21 | time >> 29 & 14, time >> 22 & 255, time >> 14 & 254 | 1, time >> 7 & 255, time << 1 & 254 | 1])


def main():
    target, frames, in_a_pes = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
    mux = Mux()
    for frame in range(frames):
        key = frame % GOP == 0
        if key:
            mux.write(0, table(0, 1, bytes([0, 1, 0xF0, 0])))
            mux.write(0x1000, table(2, 1, bytes([0xE1, 0, 0xF0, 0, 0x1B, 0xE1, 0, 0xF0, 0])))
        fields = [nal(0x09, b'\xf0') + (parameter_sets() if key else b'') + field(frame, 0), field(frame, 1)]
        for i, payload in enumerate([b''.join(fields)] if in_a_pes == 2 else fields):
            time = 126_000 + 3600 * frame + 1800 * i
            mux.write(0x100, b'\0\0\1\xe0\0\0\x80\x80\5' + stamp(time) + payload, clock=time - 45_000, key=key and i == 0)
    with open(target, 'wb') as out:
        out.write(mux.file)


main()
