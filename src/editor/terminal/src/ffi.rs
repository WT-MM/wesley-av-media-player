//! Trusted single-threaded C caller. All handles live until close, buffers have
//! the declared length, and path arguments are NUL-terminated native strings.
use super::{Parser, Replies, Terminal};
use std::ffi::{c_char, CStr, OsStr};
use std::os::fd::AsRawFd;
use std::os::unix::ffi::OsStrExt;
use std::{env, process::Command, ptr, slice};

fn valid_size(rows: u16, cols: u16) -> bool {
    (1..=256).contains(&rows) && (1..=512).contains(&cols)
}

// GUI launches need not inherit SHELL. Look up the account's configured shell.
fn login_shell() -> std::ffi::OsString {
    let mut bytes = vec![0i8; 4096];
    loop {
        let mut entry = std::mem::MaybeUninit::<libc::passwd>::uninit();
        let mut result = ptr::null_mut();
        let rc = unsafe {
            libc::getpwuid_r(
                libc::getuid(),
                entry.as_mut_ptr(),
                bytes.as_mut_ptr().cast(),
                bytes.len(),
                &mut result,
            )
        };
        if rc == libc::ERANGE && bytes.len() < 65536 {
            bytes.resize(bytes.len() * 2, 0);
            continue;
        }
        if rc == 0 && !result.is_null() {
            let shell = unsafe { (*result).pw_shell };
            if !shell.is_null() {
                let path = unsafe { CStr::from_ptr(shell) }.to_bytes();
                if !path.is_empty() {
                    return OsStr::from_bytes(path).to_owned();
                }
            }
        }
        return "/bin/sh".into();
    }
}

#[no_mangle]
unsafe extern "C" fn wam_term_open(
    cwd: *const c_char,
    socket: *const c_char,
    bin: *const c_char,
    rows: u16,
    cols: u16,
) -> *mut Terminal {
    if !valid_size(rows, cols) {
        return ptr::null_mut();
    }
    let path = |p| OsStr::from_bytes(CStr::from_ptr(p).to_bytes());
    let shell = env::var_os("SHELL")
        .filter(|s| !s.is_empty())
        .unwrap_or_else(login_shell);
    let mut paths = vec![std::path::PathBuf::from(path(bin))];
    paths.extend(env::split_paths(&env::var_os("PATH").unwrap_or_default()));
    let Ok(paths) = env::join_paths(paths) else {
        return ptr::null_mut();
    };
    let mut cmd = Command::new(shell);
    cmd.arg("-l")
        .current_dir(path(cwd))
        .env("TERM", "xterm-256color")
        .env("COLORTERM", "truecolor")
        .env("WAM_EDITOR_SOCKET", path(socket))
        .env("PATH", paths);
    let Ok(pty) = super::pty::Pty::spawn(cmd, rows, cols) else {
        return ptr::null_mut();
    };
    Box::into_raw(Box::new(Terminal {
        pty,
        grid: Parser::new_with_callbacks(rows, cols, 1000, Replies::default()),
        pending: Default::default(),
    }))
}
#[no_mangle]
unsafe extern "C" fn wam_term_close(t: *mut Terminal) {
    drop(Box::from_raw(t));
}
#[no_mangle]
extern "C" fn wam_term_fd(t: &Terminal) -> i32 {
    t.pty.master.as_raw_fd()
}
#[no_mangle]
extern "C" fn wam_term_read(t: &mut Terminal) -> bool {
    t.pump().unwrap_or(false)
}
#[no_mangle]
unsafe extern "C" fn wam_term_write(t: &mut Terminal, p: *const u8, n: usize) -> bool {
    if n > 0 {
        t.grid.screen_mut().set_scrollback(0);
        if n > super::MAX_INPUT.saturating_sub(t.pending.len()) {
            return false;
        }
        t.pending.extend(slice::from_raw_parts(p, n));
    }
    t.flush().is_ok()
}
#[no_mangle]
extern "C" fn wam_term_pending(t: &Terminal) -> bool {
    !t.pending.is_empty()
}
#[no_mangle]
extern "C" fn wam_term_resize(t: &mut Terminal, rows: u16, cols: u16) -> bool {
    if !valid_size(rows, cols) || !t.pty.resize(rows, cols) {
        return false;
    }
    t.grid.screen_mut().set_size(rows, cols);
    true
}
#[no_mangle]
extern "C" fn wam_term_scroll(t: &mut Terminal, delta: i32) {
    let offset = t
        .grid
        .screen()
        .scrollback()
        .saturating_add_signed(delta as isize);
    t.grid.screen_mut().set_scrollback(offset);
}
#[no_mangle]
extern "C" fn wam_term_colors(t: &mut Terminal, foreground: u32, background: u32) {
    let palette = t.grid.callbacks_mut();
    palette.foreground = foreground;
    palette.background = background;
}
#[no_mangle]
extern "C" fn wam_term_modes(t: &Terminal) -> u32 {
    let s = t.grid.screen();
    let mouse = s.mouse_protocol_mode() != vt100::MouseProtocolMode::None
        && s.mouse_protocol_encoding() == vt100::MouseProtocolEncoding::Sgr;
    s.application_cursor() as u32
        | (s.bracketed_paste() as u32) << 1
        | (s.alternate_screen() as u32) << 2
        | (mouse as u32) << 3
}

#[repr(C)]
#[derive(Default)]
struct Cell {
    fg: i32,
    bg: i32,
    flags: u8,
    width: u8,
    length: u8,
    text: [u8; 25],
}
fn colour(c: vt100::Color) -> i32 {
    match c {
        vt100::Color::Default => -1,
        vt100::Color::Idx(i) => i.into(),
        vt100::Color::Rgb(r, g, b) => i32::from_be_bytes([1, r, g, b]),
    }
}
#[no_mangle]
unsafe extern "C" fn wam_term_row(t: &Terminal, row: u16, cells: *mut Cell, cols: u16) {
    let s = t.grid.screen();
    let (r, c) = s.cursor_position();
    for (i, out) in slice::from_raw_parts_mut(cells, cols.into())
        .iter_mut()
        .enumerate()
    {
        *out = Cell::default();
        if let Some(cell) = s.cell(row, i as u16) {
            let text = cell.contents().as_bytes();
            out.text[..text.len()].copy_from_slice(text);
            out.length = text.len() as u8;
            out.width = if cell.is_wide() {
                2
            } else {
                u8::from(!cell.is_wide_continuation())
            };
            let cursor =
                !s.hide_cursor() && s.scrollback() == 0 && r == row && c.min(cols - 1) == i as u16;
            out.flags = cell.bold() as u8
                | (cell.italic() as u8) << 1
                | (cell.underline() as u8) << 2
                | (cell.inverse() as u8) << 3
                | (cursor as u8) << 4
                | (cell.dim() as u8) << 5;
            out.fg = colour(cell.fgcolor());
            out.bg = colour(cell.bgcolor());
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn login_shell_over_pty_populates_grid() {
        let dir =
            std::ffi::CString::new(env::current_dir().unwrap().as_os_str().as_bytes()).unwrap();
        // The shell only sees synthetic project data and exits after printing the response.
        let t = unsafe {
            wam_term_open(
                dir.as_ptr(),
                c"/fixture/socket".as_ptr(),
                c"/usr/bin".as_ptr(),
                12,
                100,
            )
        };
        assert!(!t.is_null());
        let mut t = unsafe { Box::from_raw(t) };
        let command=b"printf '\\033[2J\\033[H%s:%s' \"$(test -t 0 && echo tty)\" \"$WAM_EDITOR_SOCKET\"; exit\n";
        assert!(unsafe { wam_term_write(&mut t, command.as_ptr(), command.len()) });
        let until = std::time::Instant::now() + std::time::Duration::from_secs(5);
        while std::time::Instant::now() < until {
            if !wam_term_read(&mut t) || t.grid.screen().contents().contains("tty:/fixture/socket")
            {
                break;
            }
            std::thread::sleep(std::time::Duration::from_millis(5));
        }
        assert!(t.grid.screen().contents().contains("tty:/fixture/socket"));
    }
}
