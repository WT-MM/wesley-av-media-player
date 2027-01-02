#pragma once

#include <QPointer>
#include <QQuickItem>

#include "player_controller.hpp"

#include <memory>

#if defined(Q_OS_MACOS)
namespace wam::macos {
class MpvSurface;
}
#endif

namespace wam::qt {

// The full-window stage of the video, for QML: VoiceOver's "Video", and where
// mpv draws. On macOS mpv draws into a layer of its own beneath Qt's view
// (macos/mpv_surface.hpp) and this item paints nothing. Elsewhere mpv draws
// inline into Qt Quick's active OpenGL render target, so there is no
// video-sized intermediate FBO and no extra composition pass.
class MpvVideoItem : public QQuickItem {
  Q_OBJECT
  Q_PROPERTY(PlayerController* controller READ controller WRITE setController
                 NOTIFY controllerChanged)

 public:
  explicit MpvVideoItem(QQuickItem* parent = nullptr);
  ~MpvVideoItem() override;

  [[nodiscard]] PlayerController* controller() const {
    return controller_.data();
  }
  void setController(PlayerController* controller);

  // Draws mpv's newest picture soon, and frees or makes its render context as
  // the controller's route asks.
  void requestDraw();
#if defined(Q_OS_MACOS)
  // mpv's picture as its layer shows it; null while mpv draws nothing.
  [[nodiscard]] QImage picture() const;
#endif

 signals:
  void controllerChanged();

#if defined(Q_OS_MACOS)
 protected:
  bool eventFilter(QObject* watched, QEvent* event) override;
  void itemChange(ItemChange change, const ItemChangeData& data) override;

 private:
  void draw();

  std::unique_ptr<macos::MpvSurface> surface_;
  bool draw_queued_ = false;
#else
 protected:
  QSGNode* updatePaintNode(QSGNode* old_node,
                           UpdatePaintNodeData* data) override;
#endif

 private:
  QPointer<PlayerController> controller_;
};

// Call once before loading QML. Registers the Wam 1.0 names.
void registerWamQtTypes();

}  // namespace wam::qt
