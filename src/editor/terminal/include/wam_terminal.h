#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct WamTerminal WamTerminal;
// fg/bg: -1 default, 0..255 palette, 0x1000000 | RGB true colour.
// Attributes: bold=1, italic=2, underline=4, inverse=8, cursor=16, dim=32.
typedef struct WamCell {
    int32_t fg, bg;
    uint8_t flags, width, length, text[25];
} WamCell;
WamTerminal *wam_term_open(const char *cwd, const char *socket, const char *bin, uint16_t rows, uint16_t cols);
void wam_term_close(WamTerminal *);
int wam_term_fd(const WamTerminal *);
bool wam_term_read(WamTerminal *);
bool wam_term_write(WamTerminal *, const uint8_t *, size_t);
bool wam_term_pending(const WamTerminal *);
bool wam_term_resize(WamTerminal *, uint16_t rows, uint16_t cols);
void wam_term_scroll(WamTerminal *, int delta);
// Mode bits: application cursor=1, bracketed paste=2, alternate screen=4, SGR mouse=8.
void wam_term_colors(WamTerminal *, uint32_t foreground, uint32_t background);
unsigned wam_term_modes(const WamTerminal *);
void wam_term_row(const WamTerminal *, uint16_t row, WamCell *cells, uint16_t cols);
#ifdef __cplusplus
}
#endif
