#pragma once

#include <QString>
#include <QUrl>

#include <filesystem>
#include <optional>

namespace wam::qt {

// The URL a command-line or Finder argument names. Path-shaped arguments and
// bare filenames with a media extension stay local -- even when missing, so a
// typo is reported as a missing file rather than becoming a network request
// -- while explicit URLs and unmistakable web hosts become remote URLs.
[[nodiscard]] QUrl mediaUrlFromArgument(const QString &argument);

// The addresses WAM opens: local files, http(s) and rtsp streams. An allowlist,
// because mpv's loadfile also takes protocols that are not media locations
// (fdclose://, edl://, memory://, ...) and a dragged link can carry any of
// them. Playlist and redirect children stay mpv's to check: it already
// refuses the unsafe ones (load-unsafe-playlists is off by default).
[[nodiscard]] bool isOpenableMediaUrl(const QUrl &url);

// The file `url` names, when it is a file on this computer.
[[nodiscard]] std::optional<std::filesystem::path> localPath(const QUrl &url);

} // namespace wam::qt
