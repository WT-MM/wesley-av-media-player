#pragma once

#include <QImage>

#include <functional>
#include <memory>

class QQuickWindow;

namespace wam::qt {
class PlayerCore;
}

namespace wam::macos {

// Where mpv draws on macOS: a layer beneath Qt's transparent view, in the place
// the native route's display layer has. mpv renders with an OpenGL context of
// its own into IOSurfaces that the layer shows in turn, so Qt Quick needs no
// GPU and a video frame does not touch the scene.
//
// GUI thread only. It lives as long as mpv's render context, which it frees
// with that context's own OpenGL context current.
class MpvSurface final {
 public:
  // Null when the window has no view to go beneath or there is no OpenGL.
  // `resized` is called inside the layout pass that changed the size or scale,
  // so that a picture drawn by it lands together with the window's new frame.
  static std::unique_ptr<MpvSurface> create(QQuickWindow& window,
                                            std::shared_ptr<qt::PlayerCore> core,
                                            std::function<void()> resized);
  ~MpvSurface();
  MpvSurface(const MpvSurface&) = delete;
  MpvSurface& operator=(const MpvSurface&) = delete;

  [[nodiscard]] const std::shared_ptr<qt::PlayerCore>& core() const noexcept;
  // Draws mpv's current picture at the view's size, and shows it when it is due.
  void draw();
  // Whether the layer shows a picture yet, and a copy of it.
  [[nodiscard]] bool showing() const noexcept;
  [[nodiscard]] QImage picture() const;

 private:
  struct Impl;
  explicit MpvSurface(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

}  // namespace wam::macos
