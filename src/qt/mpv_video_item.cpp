#include "mpv_video_item.hpp"

#include "mpv_render_context_policy.hpp"
#include "player_controller.hpp"
#include "player_core_p.hpp"

#include <QQmlEngine>
#include <QQuickWindow>

#if defined(Q_OS_MACOS)
#include "macos/mpv_surface.hpp"
#else
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QQuickOpenGLUtils>
#include <QSGRenderNode>
#endif

#include <mutex>
#include <utility>

namespace wam::qt {
#if !defined(Q_OS_MACOS)
namespace {

class MpvRenderNode final : public QSGRenderNode {
 public:
  ~MpvRenderNode() override { releaseCore(); }

  void synchronize(std::shared_ptr<PlayerCore> core, QQuickWindow* window,
                   const QRectF& rect, bool render_requested) {
    if (core_ != core) {
      releaseCore();
      core_ = std::move(core);
    }
    window_ = window;
    rect_ = rect;
    render_requested_ = render_requested;
  }

  QRectF rect() const override { return rect_; }

  RenderingFlags flags() const override {
    // This external node is a strict ordering barrier between the stage's
    // black clear and the QML overlay. Do not claim OpaqueRendering: that
    // permits the scene graph to reorder the stage fill over the video.
    return {};
  }

  StateFlags changedStates() const override {
    // mpv owns GL state for the duration of render(). Tell Qt to restore the
    // two state groups that remain meaningful for render nodes in Qt 6.
    return ViewportState | ScissorState;
  }

  void render(const RenderState*) override {
    if (!core_) return;
    // Releasing here keeps mpv's free call in the scene graph's current GL
    // context. Do this before every other early return: native-path revocation
    // and controller render suppression must not leave an invisible libmpv
    // context resident indefinitely.
    if (!retainMpvRenderContextForPass(*core_, render_requested_)) return;
    if (!window_) return;
    if (window_->rendererInterface()->graphicsApi() !=
        QSGRendererInterface::OpenGL)
      return;

    QOpenGLContext* context = QOpenGLContext::currentContext();
    if (!context) return;
    QOpenGLFunctions* gl = context->functions();
    if (!gl) return;

    GLint framebuffer = 0;
    GLint viewport[4] = {0, 0, 0, 0};
    gl->glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
    gl->glGetIntegerv(GL_VIEWPORT, viewport);
    if (viewport[0] != 0 || viewport[1] != 0 || viewport[2] <= 0 ||
        viewport[3] <= 0)
      return;

    QQuickOpenGLUtils::resetOpenGLState();
    if (core_->ensureRenderContext()) {
      // Direct rendering to Qt's active target avoids a full-size intermediate
      // texture and composite pass. Default framebuffer coordinates need the
      // vertical flip described by libmpv's render API.
      // Consume startup updates before hasMedia becomes true. mpv waits for
      // this first render before publishing playback restart. Playback state
      // therefore cannot be a prerequisite for consuming the render update.
      core_->render(framebuffer, viewport[2], viewport[3], true);
    }
    QQuickOpenGLUtils::resetOpenGLState();
  }

  void releaseResources() override {
    // Qt may reuse this node after scene-graph invalidation. Release the GL
    // context while it is current, but retain the shared mpv client core.
    if (core_) core_->releaseRenderContext();
  }

 private:
  void releaseCore() {
    if (core_) core_->releaseRenderContext();
    core_.reset();
  }

  std::shared_ptr<PlayerCore> core_;
  QQuickWindow* window_ = nullptr;
  QRectF rect_;
  bool render_requested_ = false;
};

}  // namespace
#endif

MpvVideoItem::MpvVideoItem(QQuickItem* parent)
    : QQuickItem(parent) {
#if !defined(Q_OS_MACOS)
  setFlag(ItemHasContents, true);
#endif
}

MpvVideoItem::~MpvVideoItem() {
  if (controller_) controller_->detachVideoItem(this);
}

void MpvVideoItem::setController(PlayerController* controller) {
  if (controller_ == controller) return;
  if (controller_) controller_->detachVideoItem(this);
  controller_ = controller;
  if (controller_) controller_->attachVideoItem(this);
  emit controllerChanged();
  requestDraw();
}

#if defined(Q_OS_MACOS)
void MpvVideoItem::requestDraw() {
  if (std::exchange(draw_queued_, true)) return;
  QMetaObject::invokeMethod(this, &MpvVideoItem::draw, Qt::QueuedConnection);
}

void MpvVideoItem::draw() {
  draw_queued_ = false;
  const std::shared_ptr<PlayerCore> core =
      controller_ ? controller_->coreForRendering() : nullptr;
  const bool wanted = core && window() && controller_->needsRenderContext() &&
                      core->renderContextAllowed();
  // Dropping the surface frees mpv's render context: an invisible one must not
  // stay resident, and the native route waits for its release.
  if (surface_ && (!wanted || surface_->core() != core)) surface_.reset();
  if (!wanted) return;
  if (!surface_)
    surface_ = macos::MpvSurface::create(*window(), core, [this] { draw(); });
  if (!surface_) {
    // Without an OpenGL context this fails, and says so to the user.
    static_cast<void>(core->ensureRenderContext());
    return;
  }
  // mpv publishes the start of playback only once its first picture is taken, so
  // a file being opened is drawn even where nobody can see it. After that such a
  // window costs nothing.
  if (!window()->isExposed() && surface_->showing() && !controller_->loading()) return;
  surface_->draw();
}

QImage MpvVideoItem::picture() const {
  return surface_ ? surface_->picture() : QImage();
}

void MpvVideoItem::itemChange(ItemChange change, const ItemChangeData& data) {
  if (change == ItemSceneChange) {
    surface_.reset();
    if (data.window) {
      data.window->installEventFilter(this);
      requestDraw();
    }
  }
  QQuickItem::itemChange(change, data);
}

bool MpvVideoItem::eventFilter(QObject* watched, QEvent* event) {
  if (event->type() == QEvent::Expose && surface_) requestDraw();
  return QQuickItem::eventFilter(watched, event);
}
#else
void MpvVideoItem::requestDraw() { update(); }

QSGNode* MpvVideoItem::updatePaintNode(QSGNode* old_node,
                                       UpdatePaintNodeData*) {
  auto* node = static_cast<MpvRenderNode*>(old_node);
  if (!node) node = new MpvRenderNode;
  PlayerController *controller = controller_.data();
  node->synchronize(controller ? controller->coreForRendering() : nullptr,
                    window(), boundingRect(),
                    controller && controller->needsRenderContext());
  return node;
}
#endif

void registerWamQtTypes() {
  static std::once_flag once;
  std::call_once(once, [] {
    qmlRegisterUncreatableType<PlayerController>(
        "Wam", 1, 0, "PlayerController",
        "PlayerController is provided by the WAM application");
    qmlRegisterType<MpvVideoItem>("Wam", 1, 0, "MpvVideo");
  });
}

}  // namespace wam::qt
