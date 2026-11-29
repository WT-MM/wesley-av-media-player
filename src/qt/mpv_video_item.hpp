#pragma once

#include <vector>

#include <optional>

#include <array>

#include <QVariantMap>

#include <QPointer>
#include <QQuickItem>

#include "player_controller.hpp"

#if defined(Q_OS_MACOS)
namespace wam::macos {
class QtGlVideoItem;
}
#endif

namespace wam::qt {

// A full-window, zero-copy scene-graph item. mpv draws inline into Qt Quick's
// active OpenGL render target, so there is no video-sized intermediate FBO or
// additional texture composition pass. QML controls declared after this item
// are composited over the video normally.
class MpvVideoItem : public QQuickItem {
  Q_OBJECT
  Q_PROPERTY(PlayerController* controller READ controller WRITE setController
                 NOTIFY controllerChanged)
  // Off (the player window): the picture covers the whole window, exactly as
  // it always has -- the native layer fills its window and libmpv renders
  // straight into Qt's target. On (the timeline editor's program viewer):
  // the picture is confined to this item's rectangle -- the native layer is
  // kept on the item's window rectangle, and libmpv renders into an
  // item-sized framebuffer that is blitted into place.
  Q_PROPERTY(bool followsItemRect READ followsItemRect WRITE setFollowsItemRect
                 NOTIFY followsItemRectChanged)
  // A confined picture's opacity (0..1) and, on the native layer route,
  // whether its layer is kept above the window's other video layers -- so the
  // editor can lay one session over another. On the libmpv route the item's
  // own z order stacks it; opacity is a blended draw of its framebuffer.
  // Defaults (1, false) change nothing.
  Q_PROPERTY(qreal layerOpacity READ layerOpacity WRITE setLayerOpacity NOTIFY layerOpacityChanged)
  Q_PROPERTY(bool layerOnTop READ layerOnTop WRITE setLayerOnTop NOTIFY layerOnTopChanged)
  // The editor's per-clip effects, shown live with the export's own maths
  // (the Rust core's LUT and view transform): {"srcW", "srcH",
  // "exposure", "contrast", "saturation", "temperature" (project units),
  // "crop": [l, t, r, b] (1/10000), "rotation" (centi-degrees), "flipH",
  // "flipV"}. Empty (the default) shows the picture untouched.
  Q_PROPERTY(QVariantMap effects READ effects WRITE setEffects NOTIFY effectsChanged)

 public:
  explicit MpvVideoItem(QQuickItem* parent = nullptr);
  ~MpvVideoItem() override;

  [[nodiscard]] PlayerController* controller() const {
    return controller_.data();
  }
  void setController(PlayerController* controller);
  [[nodiscard]] bool followsItemRect() const { return follows_item_rect_; }
  void setFollowsItemRect(bool follows);
  [[nodiscard]] qreal layerOpacity() const { return layer_opacity_; }
  void setLayerOpacity(qreal opacity);
  [[nodiscard]] bool layerOnTop() const { return layer_on_top_; }
  void setLayerOnTop(bool on_top);
  [[nodiscard]] QVariantMap effects() const { return effects_; }
  void setEffects(const QVariantMap& effects);
  // What the effects resolve to for the current size (for the render node).
  struct EffectState {
    std::vector<float> cube;  // 33^3 RGB, empty = none
    std::optional<std::array<double, 10>> transform;  // matrix (6) + mask (4), logical points
  };
  // The rectangle the picture is confined to, in window coordinates, or null
  // when it is not confined. For the test seam.
  [[nodiscard]] QRectF confinedRect() const;

#if defined(Q_OS_MACOS)
  // Non-null C++-only access to the native presenter owned by this stage.
  // This is deliberately neither a Q_PROPERTY nor Q_INVOKABLE: QML owns the
  // stage, while PlayerController passes this borrowed reference only to the
  // native session factory. Borrow and use it only on this item's GUI thread;
  // it is invalid as soon as stage destruction begins.
  [[nodiscard]] macos::QtGlVideoItem& nativeVideoItem() noexcept;
#endif

 signals:
  void controllerChanged();
  void followsItemRectChanged();
  void layerOpacityChanged();
  void layerOnTopChanged();
  void effectsChanged();

 protected:
  void itemChange(ItemChange change, const ItemChangeData& value) override;
  QSGNode* updatePaintNode(QSGNode* old_node,
                           UpdatePaintNodeData* data) override;
#if defined(Q_OS_MACOS)
  void geometryChange(const QRectF& new_geometry,
                      const QRectF& old_geometry) override;
#endif

 private:
  void trackItemRect();

  QPointer<PlayerController> controller_;
  bool follows_item_rect_ = false;
  qreal layer_opacity_ = 1.0;
  bool layer_on_top_ = false;
  QVariantMap effects_;
  EffectState effect_state_;
  void resolveEffects();
  QMetaObject::Connection follow_connection_;
#if defined(Q_OS_MACOS)
  // The visual/QObject parent and exclusive owner are this stage. Qt
  // propagates effective visibility and window changes without a second
  // lifecycle bridge. The stage destructor deletes it before QQuickItem's
  // base teardown so no native session can outlive the C++ accessor contract.
  macos::QtGlVideoItem* const native_video_item_;
#endif
};

// Call once before loading QML. Registers the Wam 1.0 names.
void registerWamQtTypes();

}  // namespace wam::qt
