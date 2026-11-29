#include "mpv_video_item.hpp"

#include "mpv_render_context_policy.hpp"
#include "player_controller.hpp"
#include "player_core_p.hpp"

#if defined(Q_OS_MACOS)
#include "qt/macos/qt_gl_video_item.hpp"
#endif

#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QQmlEngine>
#include <QQuickOpenGLUtils>
#include <QQuickWindow>
#include <QSGRenderNode>

#include <QOpenGLExtraFunctions>

#include <mutex>
#include <optional>

namespace wam::qt {
namespace {

class MpvRenderNode final : public QSGRenderNode {
 public:
  ~MpvRenderNode() override { releaseCore(); }

  void synchronize(std::shared_ptr<PlayerCore> core, QQuickWindow* window,
                   const QRectF& rect, bool render_requested,
                   std::optional<QRectF> confined = std::nullopt) {
    if (core_ != core) {
      releaseCore();
      core_ = std::move(core);
    }
    window_ = window;
    rect_ = rect;
    render_requested_ = render_requested;
    confined_ = confined;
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
      if (confined_)
        renderConfined(*gl, framebuffer, viewport[3]);
      else
        core_->render(framebuffer, viewport[2], viewport[3], true);
    }
    QQuickOpenGLUtils::resetOpenGLState();
  }

  void releaseResources() override {
    // Qt may reuse this node after scene-graph invalidation. Release the GL
    // context while it is current, but retain the shared mpv client core.
    if (core_) core_->releaseRenderContext();
    releaseTarget();
  }

 private:
  // libmpv's render API draws into the whole of the framebuffer it is given
  // and has no offset, so a confined picture is rendered into a framebuffer
  // of exactly the item's pixel size and blitted into place: one extra copy,
  // paid only by the editor's viewer, never by the player window.
  void renderConfined(QOpenGLFunctions& gl, GLint framebuffer, GLint height) {
    auto* extra = QOpenGLContext::currentContext()->extraFunctions();
    const qreal dpr = window_->effectiveDevicePixelRatio();
    const QRect device(qRound(confined_->x() * dpr), qRound(confined_->y() * dpr),
                       qRound(confined_->width() * dpr), qRound(confined_->height() * dpr));
    if (extra == nullptr || device.width() <= 0 || device.height() <= 0) return;
    if (target_size_ != device.size()) {
      releaseTarget();
      gl.glGenFramebuffers(1, &target_fbo_);
      gl.glGenRenderbuffers(1, &target_color_);
      gl.glBindRenderbuffer(GL_RENDERBUFFER, target_color_);
      gl.glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, device.width(), device.height());
      gl.glBindFramebuffer(GL_FRAMEBUFFER, target_fbo_);
      gl.glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, target_color_);
      target_size_ = device.size();
    }
    // Rendered with the default framebuffer's flip: the blit copies rows
    // unchanged, so the orientation is the one direct rendering would give.
    core_->render(int(target_fbo_), device.width(), device.height(), true);
    extra->glBindFramebuffer(GL_READ_FRAMEBUFFER, target_fbo_);
    extra->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(framebuffer));
    const GLint bottom = height - device.y() - device.height();
    extra->glBlitFramebuffer(0, 0, device.width(), device.height(), device.x(), bottom,
                             device.x() + device.width(), bottom + device.height(),
                             GL_COLOR_BUFFER_BIT, GL_NEAREST);
    extra->glBindFramebuffer(GL_FRAMEBUFFER, GLuint(framebuffer));
  }

  void releaseTarget() {
    QOpenGLContext* context = QOpenGLContext::currentContext();
    if (context != nullptr && target_fbo_ != 0) {
      context->functions()->glDeleteFramebuffers(1, &target_fbo_);
      context->functions()->glDeleteRenderbuffers(1, &target_color_);
    }
    target_fbo_ = 0;
    target_color_ = 0;
    target_size_ = {};
  }

  void releaseCore() {
    if (core_) core_->releaseRenderContext();
    core_.reset();
  }

  std::shared_ptr<PlayerCore> core_;
  QQuickWindow* window_ = nullptr;
  QRectF rect_;
  bool render_requested_ = false;
  std::optional<QRectF> confined_;
  GLuint target_fbo_ = 0;
  GLuint target_color_ = 0;
  QSize target_size_;
};

}  // namespace

MpvVideoItem::MpvVideoItem(QQuickItem* parent)
    : QQuickItem(parent)
#if defined(Q_OS_MACOS)
      , native_video_item_(new macos::QtGlVideoItem(this))
#endif
{
  setFlag(ItemHasContents, true);
#if defined(Q_OS_MACOS)
  // A parent's content node is below its zero-z children. Consequently the
  // native frame covers the independently suppressible mpv node, while QML
  // controls declared after this stage remain above the complete subtree.
  native_video_item_->setPosition(QPointF{});
  native_video_item_->setSize(size());
  native_video_item_->setZ(0.0);
#endif
}

MpvVideoItem::~MpvVideoItem() {
  if (controller_) controller_->detachVideoItem(this);
#if defined(Q_OS_MACOS)
  // Destroy the native presenter while this most-derived stage still owns a
  // valid Qt Quick identity. Its QSG node may queue context-bound retirement;
  // no controller/session may borrow the accessor beyond this point.
  delete native_video_item_;
#endif
}

void MpvVideoItem::setController(PlayerController* controller) {
  if (controller_ == controller) return;
  if (controller_) controller_->detachVideoItem(this);
  controller_ = controller;
  if (controller_) controller_->attachVideoItem(this);
  emit controllerChanged();
  update();
}

#if defined(Q_OS_MACOS)
macos::QtGlVideoItem& MpvVideoItem::nativeVideoItem() noexcept {
  return *native_video_item_;
}

void MpvVideoItem::geometryChange(const QRectF& new_geometry,
                                  const QRectF& old_geometry) {
  QQuickItem::geometryChange(new_geometry, old_geometry);
  native_video_item_->setPosition(QPointF{});
  native_video_item_->setSize(new_geometry.size());
  if (follows_item_rect_) native_video_item_->setLayerViewport(confinedRect());
}
#endif

QSGNode* MpvVideoItem::updatePaintNode(QSGNode* old_node,
                                       UpdatePaintNodeData*) {
  auto* node = static_cast<MpvRenderNode*>(old_node);
  if (!node) node = new MpvRenderNode;
  PlayerController *controller = controller_.data();
  node->synchronize(controller ? controller->coreForRendering() : nullptr,
                    window(), boundingRect(),
                    controller && controller->needsRenderContext(),
                    follows_item_rect_ ? std::optional(confinedRect()) : std::nullopt);
  return node;
}

QRectF MpvVideoItem::confinedRect() const {
  return follows_item_rect_ ? mapRectToScene(boundingRect()) : QRectF();
}

void MpvVideoItem::setFollowsItemRect(bool follows) {
  if (follows_item_rect_ == follows) return;
  follows_item_rect_ = follows;
  trackItemRect();
  emit followsItemRectChanged();
  update();
}

// The item's window rectangle moves with every layout pass, not only with
// this item's own geometry, so it is re-read after each animation tick the
// window renders (a compare when nothing moved). Only while confined.
void MpvVideoItem::trackItemRect() {
  QObject::disconnect(follow_connection_);
  if (follows_item_rect_ && window() != nullptr)
    follow_connection_ = connect(window(), &QQuickWindow::afterAnimating, this, [this] {
#if defined(Q_OS_MACOS)
      native_video_item_->setLayerViewport(confinedRect());
#endif
      update();
    });
#if defined(Q_OS_MACOS)
  native_video_item_->setLayerViewport(follows_item_rect_ ? std::optional(confinedRect()) : std::nullopt);
#endif
}

void MpvVideoItem::itemChange(ItemChange change, const ItemChangeData& value) {
  QQuickItem::itemChange(change, value);
  if (change == ItemSceneChange && follows_item_rect_) trackItemRect();
}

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
