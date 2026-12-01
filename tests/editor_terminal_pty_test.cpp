// Exercise the shipping ABI, including the C row layout, through a real PTY.
#include "support/expect.hpp"
#include "wam_terminal.h"
#include <chrono>
#include <cstdlib>
#include <memory>
#include <poll.h>
#include <string>
#include <string_view>
#include <unistd.h>

int main() {
  setenv("SHELL", "/bin/sh", 1);
  setenv("HOME", ".", 1);
  setenv("LESSHISTFILE", "-", 1);
  std::unique_ptr<WamTerminal, decltype(&wam_term_close)> terminal(
      wam_term_open(".", "/fixture/editor.sock", "/usr/bin", 12, 80), wam_term_close);
  if (!terminal)
    return 1;
  auto *t = terminal.get();
  auto send = [t](std::string_view s) {
    return wam_term_write(t, reinterpret_cast<const uint8_t *>(s.data()), s.size());
  };
  auto wait = [t](std::string_view text, bool alternate) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    while (std::chrono::steady_clock::now() < until) {
      pollfd fd{wam_term_fd(t), POLLIN, 0};
      if (poll(&fd, 1, 50) > 0 && !wam_term_read(t))
        return false;
      if (bool(wam_term_modes(t) & 4) != alternate)
        continue;
      for (int r = 0; r < 12; ++r) {
        WamCell cells[80]{};
        wam_term_row(t, r, cells, 80);
        std::string line;
        for (const auto &cell : cells) {
          if (cell.length)
            line.append(reinterpret_cast<const char *>(cell.text), cell.length);
          else if (cell.width)
            line += ' ';
        }
        if (line.find(text) != std::string::npos)
          return true;
      }
    }
    return false;
  };
  EXPECT(send("stty -echo; printf '\\033[2J\\033[H%s%s\\n' ready :tty\n"));
  EXPECT(wait("ready:tty", false));
  EXPECT(wam_term_resize(t, 12, 72));
  EXPECT(send("stty size; printf '%s\\n' \"$WAM_EDITOR_SOCKET\"\n"));
  EXPECT(wait("12 72", false) && wait("/fixture/editor.sock", false));
  // These full-screen programs are optional on minimal Unix builders.
  if (access("/usr/bin/vim", X_OK) == 0) {
    EXPECT(send("/usr/bin/vim -Nu NONE -i NONE -n -X -c \"call setline(1,'CUT REVIEW')\"; echo vim-done\n"));
    EXPECT(wait("CUT REVIEW", true));
    EXPECT(send(":q!\r") && wait("vim-done", false));
  }
  if (access("/usr/bin/less", X_OK) == 0) {
    EXPECT(send("seq 100 | /usr/bin/less -+F; echo less-done\n"));
    EXPECT(wait("10", true));
    EXPECT(send("q") && wait("less-done", false));
  }
  return failures ? 1 : 0;
}
