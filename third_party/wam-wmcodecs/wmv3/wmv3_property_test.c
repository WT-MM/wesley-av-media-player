/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Bug-property tests for the WMV3 decoder (docs/bug-properties.md, X-01,
 * X-02). Packets are hand-assembled Simple/Main-profile pictures. Built with
 * ASan/UBSan (see CMakeLists.txt) so X-02's "no read outside the padded
 * packet, no table indexed with -1" is enforced by the sanitizers.
 *
 * The harness mirrors tests/support/property.hpp in C: case N of a property
 * draws from seed base+N (SplitMix64), the first failures print their seed
 * and input, and WAM_PROPERTY_SEED=<seed> replays one case.
 */
#include "wmv3dec.c"

#include <signal.h>
#include <stdarg.h>
#include <stdio.h>

/* ------------------------------------------------------------ harness */

typedef struct { uint64_t s; } Rng;
static uint64_t rnext(Rng *r)
{
    uint64_t z = (r->s += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}
static int rrange(Rng *r, int lo, int hi) { return lo + (int)(rnext(r) % (uint64_t)(hi - lo + 1)); }
static int rchance(Rng *r, int num, int den) { return (int)(rnext(r) % (uint64_t)den) < num; }

typedef struct { char s[1024]; size_t n; } Desc;
static void say(Desc *d, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (d->n < sizeof(d->s)) {
        int k = vsnprintf(d->s + d->n, sizeof(d->s) - d->n, fmt, ap);
        if (k > 0) d->n += (size_t)k;
    }
    va_end(ap);
}

static int fails;
static const char *cur_prop;
static uint64_t cur_seed;

/* A sanitizer report aborts the process: name the case that caused it. */
static void on_abort(int sig)
{
    (void)sig;
    fprintf(stderr, "FAIL: %s [seed %llu] aborted (sanitizer report above)\n", cur_prop,
            (unsigned long long)cur_seed);
    fflush(stderr);
    signal(SIGABRT, SIG_DFL);
    abort();
}

typedef int (*Body)(Rng *, Desc *);
static void for_all(const char *prop, uint64_t base, int cases, Body body)
{
    uint64_t first = base, last = base + (uint64_t)cases;
    const char *replay = getenv("WAM_PROPERTY_SEED");
    if (replay) { first = strtoull(replay, NULL, 0); last = first + 1; }
    int failed = 0;
    cur_prop = prop;
    for (uint64_t seed = first; seed != last; seed++) {
        Rng r = { seed };
        Desc d = { {0}, 0 };
        cur_seed = seed;
        if (body(&r, &d)) continue;
        if (++failed <= 3) fprintf(stderr, "FAIL: %s [seed %llu] %s\n", prop, (unsigned long long)seed, d.s);
    }
    if (failed) { fprintf(stderr, "FAIL: %s: %d failing case(s)\n", prop, failed); fails++; }
}

/* ----------------------------------------------------- packet assembly */

typedef struct { uint8_t buf[8192]; int pos; } Bw;
static void put(Bw *w, uint32_t code, int len)
{
    for (int i = len - 1; i >= 0; i--, w->pos++)
        if ((code >> i) & 1) w->buf[w->pos >> 3] |= (uint8_t)(0x80 >> (w->pos & 7));
}
static void put012(Bw *w, int v) { if (!v) put(w, 0, 1); else put(w, v == 1 ? 2 : 3, 2); }

typedef struct {
    int profile, fastuvmc, extended_mv, dquant, vstransform, overlap, quantizer_mode, finterpflag, rtm;
    int width, height;
    uint8_t ex[4];
} Seq;

/* A random STRUCT_C the decoder implements (parse_sequence's constraints). */
static void gen_seq(Rng *r, Seq *s)
{
    s->profile = rrange(r, 0, 1);
    s->fastuvmc = s->profile ? rrange(r, 0, 1) : 1;
    s->extended_mv = s->profile ? rrange(r, 0, 1) : 0;
    s->dquant = rrange(r, 0, 2);
    s->vstransform = rrange(r, 0, 1);
    s->overlap = rrange(r, 0, 1);
    s->quantizer_mode = rrange(r, 0, 3);
    s->finterpflag = rrange(r, 0, 1);
    s->rtm = rrange(r, 0, 1);
    s->width = rrange(r, 1, 96);
    s->height = rrange(r, 1, 96);
    Bw w;
    memset(&w, 0, sizeof(w));
    put(&w, (uint32_t)s->profile, 2); put(&w, 0, 2);            /* res_y411, res_sprite */
    put(&w, (uint32_t)rrange(r, 0, 255), 8);                     /* frmrtq, bitrtq */
    put(&w, 0, 3); put(&w, 1, 1);                                /* loop, x8, multires; fasttx */
    put(&w, (uint32_t)s->fastuvmc, 1); put(&w, (uint32_t)s->extended_mv, 1);
    put(&w, (uint32_t)s->dquant, 2); put(&w, (uint32_t)s->vstransform, 1); put(&w, 0, 1);
    put(&w, (uint32_t)s->overlap, 1); put(&w, (uint32_t)rrange(r, 0, 1), 1); /* resync */
    put(&w, 0, 1 + 3);                                           /* rangered, maxbframes */
    put(&w, (uint32_t)s->quantizer_mode, 2); put(&w, (uint32_t)s->finterpflag, 1); put(&w, (uint32_t)s->rtm, 1);
    memcpy(s->ex, w.buf, 4);
}

/* Picture header up to (not including) the P-picture fields. Returns pq. */
static int put_pic_header(Bw *w, Rng *r, const Seq *s, int p_frame, int *pqindex)
{
    if (s->finterpflag) put(w, (uint32_t)rrange(r, 0, 1), 1);
    put(w, (uint32_t)rrange(r, 0, 3), 2);
    put(w, (uint32_t)p_frame, 1);
    if (!p_frame) put(w, (uint32_t)rrange(r, 0, 127), 7);
    *pqindex = rrange(r, 1, 31);
    put(w, (uint32_t)*pqindex, 5);
    if (*pqindex < 9) put(w, (uint32_t)rrange(r, 0, 1), 1);
    if (s->quantizer_mode == 1) put(w, (uint32_t)rrange(r, 0, 1), 1);
    if (s->extended_mv) {
        int mvrange = rrange(r, 0, 3);
        put(w, (1u << mvrange) - 1, mvrange);
        if (mvrange < 3) put(w, 0, 1);
    }
    return vc1_pquant_table[s->quantizer_mode == 0 ? 0 : 1][*pqindex];
}

/* An I picture: every block uncoded (CBPCY 0, so coded-block prediction stays
 * 0) with random DC differentials, so the reference has texture. */
static void gen_i(Rng *r, const Seq *s, Bw *w)
{
    memset(w, 0, sizeof(*w));
    int pqindex, pq = put_pic_header(w, r, s, 0, &pqindex);
    int dct = rrange(r, 0, 1);
    put012(w, rrange(r, 0, 2)); put012(w, rrange(r, 0, 2)); put(w, (uint32_t)dct, 1);
    int m = (pq == 1 || pq == 2) ? 3 - pq : 0;
    int mbs = ((s->width + 15) >> 4) * ((s->height + 15) >> 4);
    for (int mb = 0; mb < mbs; mb++) {
        put(w, msmp4_mb_i_table[0][0], msmp4_mb_i_table[0][1]);
        put(w, (uint32_t)rrange(r, 0, 1), 1); /* ac_pred */
        for (int k = 0; k < 6; k++) {
            int sym = rchance(r, 1, 4) ? 0 : rrange(r, 1, 12);
            put(w, msmp4_dc_tables[dct][k >= 4][sym][0], (int)msmp4_dc_tables[dct][k >= 4][sym][1]);
            if (sym) { put(w, (uint32_t)rrange(r, 0, (1 << m) - 1), m); put(w, (uint32_t)rrange(r, 0, 1), 1); }
        }
    }
}

static void put_plane_imode(Bw *w, int imode) { put(w, vc1_imode_codes[imode], vc1_imode_bits[imode]); }

/* A P picture whose every MB is skipped (zero motion: the output is the
 * reference), skip plane raw so each MB carries its SKIPMBBIT; with mixed MV
 * the MV-type plane is raw (one random bit per MB), row- or column-skip. */
static void gen_p_skipped(Rng *r, const Seq *s, Bw *w)
{
    memset(w, 0, sizeof(*w));
    int pqindex, pq = put_pic_header(w, r, s, 1, &pqindex);
    int lowquant = pq > 12 ? 0 : 1, mbw = (s->width + 15) >> 4, mbh = (s->height + 15) >> 4;
    int ui = rrange(r, 0, 4);
    put(w, ui < 4, ui < 4 ? ui + 1 : 4); /* UNARY: ui zeros, then a 1 unless ui = 4 */
    int mode = vc1_mv_pmode_table[lowquant][ui];
    if (mode == MV_PMODE_INTENSITY_COMP) {
        int u2 = rrange(r, 0, 3);
        put(w, u2 < 3, u2 < 3 ? u2 + 1 : 3);
        mode = vc1_mv_pmode_table2[lowquant][u2];
        put(w, 32, 6); put(w, 0, 6); /* LUMSCALE 32, LUMSHIFT 0: the identity LUT */
    }
    int mv_raw = 0;
    if (mode == MV_PMODE_MIXED_MV) {
        put(w, (uint32_t)rrange(r, 0, 1), 1); /* invert */
        int imode = (int)"\0\5\6"[rrange(r, 0, 2)];
        put_plane_imode(w, imode);
        mv_raw = imode == 0;
        if (imode == 5) for (int y = 0; y < mbh; y++) { int b = rrange(r, 0, 1); put(w, (uint32_t)b, 1); if (b) put(w, (uint32_t)rrange(r, 0, (1 << mbw) - 1), mbw); }
        if (imode == 6) for (int x = 0; x < mbw; x++) { int b = rrange(r, 0, 1); put(w, (uint32_t)b, 1); if (b) put(w, (uint32_t)rrange(r, 0, (1 << mbh) - 1), mbh); }
    }
    put(w, (uint32_t)rrange(r, 0, 1), 1); /* skip plane invert: unused when raw */
    put_plane_imode(w, 0);
    put(w, (uint32_t)rrange(r, 0, 15), 4); /* MVTAB, CBPTAB */
    if (s->dquant) {
        int pqdiff = 1;
        if (s->dquant != 2) {
            int frm = rrange(r, 0, 1);
            put(w, (uint32_t)frm, 1);
            if (frm) {
                int prof = rrange(r, 0, 3);
                put(w, (uint32_t)prof, 2);
                if (prof == DQPROFILE_SINGLE_EDGE || prof == DQPROFILE_DOUBLE_EDGES) put(w, (uint32_t)rrange(r, 0, 3), 2);
                else if (prof == DQPROFILE_ALL_MBS) { int bl = rrange(r, 0, 1); put(w, (uint32_t)bl, 1); if (!bl) pqdiff = 0; }
            } else pqdiff = 0;
        }
        if (pqdiff) { int v = rrange(r, 0, 7); put(w, (uint32_t)v, 3); if (v == 7) put(w, (uint32_t)rrange(r, 1, 31), 5); }
    }
    if (s->vstransform) { int f = rrange(r, 0, 1); put(w, (uint32_t)f, 1); if (f) put(w, (uint32_t)rrange(r, 0, 3), 2); }
    put012(w, rrange(r, 0, 2)); put(w, (uint32_t)rrange(r, 0, 1), 1);
    for (int mb = 0; mb < mbw * mbh; mb++) {
        if (mv_raw) put(w, (uint32_t)rrange(r, 0, 1), 1);
        put(w, 1, 1); /* SKIPMBBIT */
    }
}

static int same_picture(const Wmv3Frame *a, uint8_t *const ref[3], int w, int h)
{
    for (int p = 0; p < 3; p++) {
        int pw = p ? (w + 1) >> 1 : w, ph = p ? (h + 1) >> 1 : h;
        for (int y = 0; y < ph; y++)
            if (memcmp(a->data[p] + (size_t)y * (size_t)a->linesize[p], ref[p] + (size_t)y * (size_t)pw, (size_t)pw)) return 0;
    }
    return 1;
}

static void keep_picture(const Wmv3Frame *f, uint8_t *ref[3], int w, int h)
{
    for (int p = 0; p < 3; p++) {
        int pw = p ? (w + 1) >> 1 : w, ph = p ? (h + 1) >> 1 : h;
        ref[p] = malloc((size_t)pw * (size_t)ph);
        for (int y = 0; y < ph; y++) memcpy(ref[p] + (size_t)y * (size_t)pw, f->data[p] + (size_t)y * (size_t)f->linesize[p], (size_t)pw);
    }
}

/* Decodes with a packet buffer of exactly size + 16 bytes, so ASan sees any
 * read past the padding (the decoder otherwise reuses a larger buffer). */
static int decode_exact(Wmv3Decoder *d, const uint8_t *pkt, size_t size, Wmv3Frame *out)
{
    free(d->pkt);
    d->pkt = NULL;
    d->pkt_cap = 0;
    return wmv3_decode(d, pkt, size, out);
}

/* ---------------------------------------------------------- properties */

/* X-01 (B001, fixed in 8394f44 within #51 ced4d98): the P-picture MB loop
 * returned an error (FFmpeg conceals) when <= 1 bit remained before a
 * raw-plane MB, so a picture whose last SKIPMBBIT is the packet's final bit
 * was rejected. Rule: a raw-plane flag is data whenever at least one bit
 * remains; an all-skipped P picture ending exactly on its last SKIPMBBIT
 * decodes, consumes every bit, and repeats the reference exactly. */
static int final_skip_bit_is_data(Rng *r, Desc *desc)
{
    Seq s;
    gen_seq(r, &s);
    say(desc, "seq %02x%02x%02x%02x %dx%d;", s.ex[0], s.ex[1], s.ex[2], s.ex[3], s.width, s.height);
    Wmv3Decoder *d = wmv3_decoder_open(s.ex, 4, s.width, s.height);
    if (!d) { say(desc, " generator: sequence refused"); return 0; }
    static Bw w;
    gen_i(r, &s, &w);
    Wmv3Frame f;
    if (decode_exact(d, w.buf, (size_t)(w.pos + 7) / 8, &f) != 1) { say(desc, " generator: I picture refused"); wmv3_decoder_close(d); return 0; }
    uint8_t *ref[3];
    keep_picture(&f, ref, s.width, s.height);
    int ok = 1, frames = rrange(r, 1, 3);
    for (int i = 0; i < frames && ok; i++) {
        do gen_p_skipped(r, &s, &w); while (w.pos & 7); /* end exactly on the last SKIPMBBIT */
        size_t size = (size_t)w.pos / 8;
        int got = decode_exact(d, w.buf, size, &f);
        say(desc, " P%d %zu bytes: ret %d, %d of %d bits read", i, size, got, d->gb.idx, d->gb.size);
        ok = got == 1 && d->gb.idx == d->gb.size && same_picture(&f, ref, s.width, s.height);
    }
    for (int p = 0; p < 3; p++) free(ref[p]);
    wmv3_decoder_close(d);
    return ok;
}

/* Corrupts a valid packet: bit flips, truncation, a random tail after a valid
 * prefix, or random bytes. */
static size_t corrupt(Rng *r, Bw *w, Desc *desc)
{
    size_t size = (size_t)(w->pos + 7) / 8;
    switch (rrange(r, 0, 4)) {
    case 0: say(desc, " valid"); break;
    case 1: {
        int n = rrange(r, 1, 8);
        say(desc, " %d flips", n);
        for (int i = 0; i < n; i++) w->buf[rrange(r, 0, (int)size - 1)] ^= (uint8_t)(1 << rrange(r, 0, 7));
        break;
    }
    case 2: size = (size_t)rrange(r, 0, (int)size); say(desc, " cut to %zu", size); break;
    case 3: {
        size_t keep = (size_t)rrange(r, 1, (int)size);
        size = keep + (size_t)rrange(r, 0, 64);
        for (size_t i = keep; i < size; i++) w->buf[i] = (uint8_t)rnext(r);
        say(desc, " %zu valid + random to %zu", keep, size);
        break;
    }
    default:
        size = (size_t)rrange(r, 0, 64);
        for (size_t i = 0; i < size; i++) w->buf[i] = (uint8_t)rnext(r);
        say(desc, " random %zu", size);
    }
    return size;
}

/* X-02 (B002, fixed in 19ab06d within #51 ced4d98): a malformed packet could
 * read past the padded buffer within one MB (show() did not clamp at the
 * packet end) and an invalid TTBLK code indexed the TTBLK table with -1.
 * Rule: for any byte string the decoder reads only inside
 * [packet, packet + size + 16), never indexes a table with a negative VLC
 * symbol, and returns 1, 0 or -1. ASan/UBSan enforce the first two. The
 * TTBLK tables are now complete prefix codes (no 5-bit pattern decodes to
 * -1), so the TTBLK guard itself is unreachable; the negative-symbol rule is
 * exercised at the AC-coefficient table, whose VLCs 4 and 5 have a hole. */
static int malformed_packets_stay_in_bounds(Rng *r, Desc *desc)
{
    Seq s;
    gen_seq(r, &s);
    say(desc, "seq %02x%02x%02x%02x %dx%d;", s.ex[0], s.ex[1], s.ex[2], s.ex[3], s.width, s.height);
    Wmv3Decoder *d = wmv3_decoder_open(s.ex, 4, s.width, s.height);
    if (!d) { say(desc, " generator: sequence refused"); return 0; }
    static Bw w;
    int ok = 1, packets = rrange(r, 1, 5);
    for (int i = 0; i < packets && ok; i++) {
        if (!i || rchance(r, 1, 4)) gen_i(r, &s, &w);
        else gen_p_skipped(r, &s, &w);
        size_t size = corrupt(r, &w, desc);
        Wmv3Frame f;
        int got = decode_exact(d, w.buf, size, &f);
        say(desc, " ret %d;", got);
        ok = got >= -1 && got <= 1 && (got != 1 || (f.width == s.width && f.height == s.height));
    }
    wmv3_decoder_close(d);
    return ok;
}

int main(void)
{
    signal(SIGABRT, on_abort);
    for_all("X-01 a final raw SKIPMBBIT is data, not underrun", 0xB8000, 1500, final_skip_bit_is_data);
    for_all("X-02 malformed packets stay inside the padded buffer", 0xB8100, 6000, malformed_packets_stay_in_bounds);
    printf("%s\n", fails ? "wmv3 bug properties FAILED" : "wmv3 bug properties hold");
    return fails != 0;
}
