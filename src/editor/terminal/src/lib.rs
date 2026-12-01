//! The UI owns one Terminal and watches its nonblocking master descriptor.
//! Screen updates and input run on the same event loop, without a polling worker.
mod ffi;
mod pty;

use std::collections::VecDeque;
use std::io::{self, Read, Write};
use vt100::{Callbacks, Parser, Screen};

#[derive(Default)]
struct Replies {
    bytes: Vec<u8>,
    foreground: u32,
    background: u32,
}

impl Callbacks for Replies {
    fn unhandled_csi(
        &mut self,
        screen: &mut Screen,
        i1: Option<u8>,
        i2: Option<u8>,
        params: &[&[u16]],
        c: char,
    ) {
        let n = params.first().and_then(|p| p.first()).copied().unwrap_or(0);
        if i1 == Some(b'>') && c == 'c' {
            self.bytes.extend_from_slice(b"\x1b[>0;0;0c");
            return;
        }
        // Reply "unrecognized" to private mode queries for extensions such
        // as synchronized updates. TUIs can immediately use their fallback.
        if i1 == Some(b'?') && i2 == Some(b'$') && c == 'p' {
            let _ = write!(self.bytes, "\x1b[?{n};0$y");
            return;
        }
        if i1.is_some() || i2.is_some() {
            return;
        }
        match (c, n) {
            ('n', 6) => {
                let (row, col) = screen.cursor_position();
                let _ = write!(self.bytes, "\x1b[{};{}R", row + 1, col + 1);
            }
            ('n', 5) => self.bytes.extend_from_slice(b"\x1b[0n"),
            ('c', 0) => self.bytes.extend_from_slice(b"\x1b[?1;2c"),
            _ => (),
        }
    }
    fn unhandled_osc(&mut self, _: &mut Screen, params: &[&[u8]]) {
        let (op, rgb) = match params {
            [b"10", b"?"] => (10, self.foreground),
            [b"11", b"?"] => (11, self.background),
            _ => return,
        };
        let channel = |shift: u32| ((rgb >> shift) & 255) * 257;
        let _ = write!(
            self.bytes,
            "\x1b]{op};rgb:{:04x}/{:04x}/{:04x}\x1b\\",
            channel(16),
            channel(8),
            channel(0)
        );
    }
}

const MAX_INPUT: usize = 4 << 20;
struct Terminal {
    pty: pty::Pty,
    grid: Parser<Replies>,
    pending: VecDeque<u8>,
}

impl Terminal {
    fn pump(&mut self) -> io::Result<bool> {
        let mut buf = [0; 32768];
        match self.pty.master.read(&mut buf) {
            Ok(0) => Ok(false),
            Ok(n) => {
                self.grid.process(&buf[..n]);
                let replies = &mut self.grid.callbacks_mut().bytes;
                if self.pending.len() + replies.len() <= MAX_INPUT {
                    self.pending.extend(replies.drain(..));
                } else {
                    replies.clear();
                }
                self.flush()?;
                Ok(true)
            }
            Err(e)
                if e.kind() == io::ErrorKind::WouldBlock
                    || e.kind() == io::ErrorKind::Interrupted =>
            {
                Ok(true)
            }
            Err(e) => Err(e),
        }
    }
    fn flush(&mut self) -> io::Result<()> {
        while !self.pending.is_empty() {
            match self.pty.master.write(self.pending.as_slices().0) {
                Ok(0) => return Err(io::ErrorKind::WriteZero.into()),
                Ok(n) => {
                    self.pending.drain(..n);
                }
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => break,
                Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(e) => return Err(e),
            }
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn split_unicode_colour_cursor_and_alternate_screen() {
        let mut p = Parser::new_with_callbacks(3, 12, 4, Replies::default());
        for byte in "\x1b[32m界\x1b[2;3HX\x1b[6n".as_bytes() {
            p.process(&[*byte]);
        }
        assert_eq!(
            p.screen().cell(0, 0).unwrap().fgcolor(),
            vt100::Color::Idx(2)
        );
        assert!(p.screen().cell(0, 1).unwrap().is_wide_continuation());
        assert_eq!(p.callbacks().bytes, b"\x1b[2;4R");
        p.process(b"\x1b[?1049h\x1b[Hvim");
        assert!(p.screen().contents().starts_with("vim"));
        p.process(b"\x1b[?1049l");
        assert_eq!(p.screen().cell(1, 2).unwrap().contents(), "X");
    }
    #[test]
    fn reports_theme_and_capabilities_to_tuis() {
        let mut p = Parser::new_with_callbacks(
            3,
            12,
            0,
            Replies {
                foreground: 0x123456,
                background: 0xffffff,
                ..Replies::default()
            },
        );
        p.process(b"\x1b]10;?\x07\x1b]11;?\x07\x1b[?2026$p");
        assert_eq!(
            p.callbacks().bytes,
            b"\x1b]10;rgb:1212/3434/5656\x1b\\\x1b]11;rgb:ffff/ffff/ffff\x1b\\\x1b[?2026;0$y"
        );
    }
    #[test]
    fn bounded_history_and_resize() {
        let mut p = Parser::new(2, 10, 3);
        for _ in 0..20 {
            p.process(b"row\r\n");
        }
        p.screen_mut().set_scrollback(999);
        assert_eq!(p.screen().scrollback(), 3);
        p.screen_mut().set_size(5, 20);
        assert_eq!(p.screen().size(), (5, 20));
    }
}
