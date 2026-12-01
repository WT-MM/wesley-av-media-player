//! The UI owns one Terminal and watches its nonblocking master descriptor.
//! Screen updates and input run on the same event loop, without a polling worker.
mod ffi;
mod pty;

use std::io::{self, Read, Write};
use vt100::{Callbacks, Parser, Screen};

#[derive(Default)]
struct Replies(Vec<u8>);

impl Callbacks for Replies {
    fn unhandled_csi(
        &mut self,
        screen: &mut Screen,
        i1: Option<u8>,
        i2: Option<u8>,
        params: &[&[u16]],
        c: char,
    ) {
        if i1.is_some() || i2.is_some() {
            return;
        }
        let n = params.first().and_then(|p| p.first()).copied().unwrap_or(0);
        match (c, n) {
            ('n', 6) => {
                let (row, col) = screen.cursor_position();
                let _ = write!(self.0, "\x1b[{};{}R", row + 1, col + 1);
            }
            ('n', 5) => self.0.extend_from_slice(b"\x1b[0n"),
            ('c', 0) => self.0.extend_from_slice(b"\x1b[?1;2c"),
            _ => (),
        }
    }
}

struct Terminal {
    pty: pty::Pty,
    grid: Parser<Replies>,
    pending: Vec<u8>,
}

impl Terminal {
    fn pump(&mut self) -> io::Result<bool> {
        let mut buf = [0; 32768];
        match self.pty.master.read(&mut buf) {
            Ok(0) => Ok(false),
            Ok(n) => {
                self.grid.process(&buf[..n]);
                self.pending.append(&mut self.grid.callbacks_mut().0);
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
            match self.pty.master.write(&self.pending) {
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
        assert_eq!(p.callbacks().0, b"\x1b[2;4R");
        p.process(b"\x1b[?1049h\x1b[Hvim");
        assert!(p.screen().contents().starts_with("vim"));
        p.process(b"\x1b[?1049l");
        assert_eq!(p.screen().cell(1, 2).unwrap().contents(), "X");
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
