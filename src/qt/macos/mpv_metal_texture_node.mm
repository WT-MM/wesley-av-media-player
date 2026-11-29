#define GL_SILENCE_DEPRECATION 1
#define GL_DO_NOT_WARN_IF_MULTI_GL_VERSION_HEADERS_INCLUDED 1

#include "qt/macos/mpv_metal_texture_node.hpp"

#include "qt/mpv_render_context_policy.hpp"
#include "qt/player_core_p.hpp"

#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QQuickWindow>
#include <QSGSimpleTextureNode>
#include <QSGTexture>
#include <QtQuick/qsgtexture_platform.h>
#include <rhi/qrhi.h>

#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <OpenGL/CGLIOSurface.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>

#include <algorithm>
#include <ctime>
#include <cmath>
#include <utility>
#include <vector>

#if !__has_feature(objc_arc)
#error "mpv_metal_texture_node.mm holds Metal objects under ARC"
#endif

namespace wam::qt {
namespace {

// How long the render thread waits for mpv's GL work before the Metal pass
// samples it. A frame that has not finished by then is drawn anyway (the
// alternative is a stalled window); a GL fence this late means a hung GPU.
constexpr GLuint64 kFenceTimeoutNs = 250'000'000;
constexpr GLuint64 kFencePollNs = 100'000;

// One IOSurface seen twice: as the colour attachment of an OpenGL FBO that
// mpv renders into, and as an MTLTexture the scene graph samples.
//
// The Metal half is created during scene-graph sync (the texture node must
// know its texture then); the GL half lazily, on the render thread, with the
// node's private context current.
struct SharedTarget {
  IOSurfaceRef surface = nullptr;
  id<MTLTexture> metal = nil;
  QSGTexture* sg = nullptr;
  QSize size;  // allocated
  QSize used;  // what mpv draws this round, anchored at the top-left
  GLuint texture = 0;
  GLuint framebuffer = 0;

  // GL names belong to the node's context: call with it current, or after
  // it is gone (the names died with it).
  void releaseGl() {
    if (framebuffer != 0) glDeleteFramebuffers(1, &framebuffer);
    if (texture != 0) glDeleteTextures(1, &texture);
    framebuffer = texture = 0;
  }
  void releaseMetal() {
    delete sg;
    sg = nullptr;
    metal = nil;
    if (surface != nullptr) CFRelease(surface);
    surface = nullptr;
    size = {};
  }

  bool createMetal(QQuickWindow* window, id<MTLDevice> device, QSize pixels) {
    NSDictionary* properties = @{
      (id)kIOSurfaceWidth : @(pixels.width()),
      (id)kIOSurfaceHeight : @(pixels.height()),
      (id)kIOSurfaceBytesPerElement : @4,
      (id)kIOSurfacePixelFormat : @(kCVPixelFormatType_32BGRA),
    };
    surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    if (surface == nullptr) return false;
    size = pixels;
    MTLTextureDescriptor* descriptor = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                     width:NSUInteger(pixels.width())
                                    height:NSUInteger(pixels.height())
                                 mipmapped:NO];
    descriptor.usage = MTLTextureUsageShaderRead;
    metal = [device newTextureWithDescriptor:descriptor
                                   iosurface:surface
                                       plane:0];
    if (metal == nil) return false;
    sg = QNativeInterface::QSGMetalTexture::fromNative(metal, window, pixels);
    if (sg != nullptr) sg->setFiltering(QSGTexture::Linear);
    return sg != nullptr;
  }

  // Binds the GL half on first use. A fresh surface is cleared to black so a
  // failed first render never shows uninitialised memory.
  bool ensureGl() {
    if (framebuffer != 0) return true;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_RECTANGLE, texture);
    const CGLError bound = CGLTexImageIOSurface2D(
        CGLGetCurrentContext(), GL_TEXTURE_RECTANGLE, GL_RGBA, size.width(),
        size.height(), GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, surface, 0);
    glBindTexture(GL_TEXTURE_RECTANGLE, 0);
    if (bound != kCGLNoError) return false;
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_RECTANGLE, texture, 0);
    const bool complete =
        glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (complete) {
      glClearColor(0, 0, 0, 1);
      glClear(GL_COLOR_BUFFER_BIT);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return complete;
  }
};

// Threading: synchronize() runs in scene-graph sync (render thread, GUI
// blocked) and touches no GL and no libmpv; render() runs on the same render
// thread from QQuickWindow::beforeRendering, after the GUI thread has been
// released, so libmpv's render call -- which by default blocks until the
// frame's target time, ~one frame interval -- never holds the GUI thread.
//
// Ordering, both directions, with K = QRhi::FramesInFlight targets in
// rotation and at most one mpv render per Qt frame:
//  - GL write -> Metal read: render() fences mpv's commands and waits for the
//    fence before returning, i.e. before Qt encodes the pass that samples it.
//  - Metal read -> next GL write: target s is rewritten at frame j only after
//    the other K-1 targets were each written in a later frame, so every frame
//    that sampled s is <= j-K. beforeRendering follows QRhi::beginFrame(j),
//    which waits for frame j-FramesInFlight = j-K to complete.
class MpvMetalNode final : public QSGNode {
 public:
  MpvMetalNode(QQuickWindow* window, std::shared_ptr<QOffscreenSurface> surface)
      : window_(window), surface_(std::move(surface)) {
    QRhi* rhi = window->rhi();
    targets_.resize(rhi != nullptr
                        ? std::max(2, rhi->resourceLimit(QRhi::FramesInFlight))
                        : 2);
    // Emitted on this render thread; the node is destroyed on it too, so the
    // connection never races the node's lifetime.
    connection_ = QObject::connect(
        window, &QQuickWindow::beforeRendering, window, [this] { render(); },
        Qt::DirectConnection);
  }

  ~MpvMetalNode() override {
    QObject::disconnect(connection_);
    hideQuad();
    // Scene-graph teardown runs on the render thread that owns gl_. Free
    // libmpv's renderer and the GL objects while that context is current.
    // Without gl_ nothing was ever created, so nothing needs a context.
    if (gl_ && makeCurrent()) {
      if (core_) core_->releaseRenderContext();
      for (SharedTarget& target : targets_) target.releaseGl();
      gl_->doneCurrent();
    } else if (core_) {
      core_->releaseRenderContext();
    }
    for (SharedTarget& target : targets_) target.releaseMetal();
  }

  void synchronize(std::shared_ptr<PlayerCore> core, const QRectF& rect,
                   bool render_requested) {
    if (core_ != core) {
      retiring_ = std::move(core_);
      core_ = std::move(core);
    }
    requested_ = render_requested;
    due_ = false;
    if (!core_ || !render_requested) {
      // Nothing to draw; render() releases the renderer this same frame.
      hideQuad();
      return;
    }
    const qreal ratio = window_->effectiveDevicePixelRatio();
    const QSize pixels(qMax(1, qRound(rect.width() * ratio)),
                       qMax(1, qRound(rect.height() * ratio)));
    SharedTarget& target = targets_[next_];
    // Surfaces are reused while the picture fits them: a resize storm
    // otherwise reallocated one for every rendered frame (measured: 60 per
    // 2 s). While the size is changing they grow with 25% headroom; once it
    // has held for kSettledSyncs they are reallocated, as each comes round,
    // at the tight 64-pixel step, so steady-state memory is unchanged.
    stable_ = pixels == last_ ? stable_ + 1 : 0;
    last_ = pixels;
    const auto step = [](qreal v) { return (int(std::ceil(v)) + 63) / 64 * 64; };
    const QSize tight(step(pixels.width()), step(pixels.height()));
    const qreal headroom = stable_ == 0 ? 1.25 : 1.0;
    const bool fits = target.size.width() >= pixels.width() &&
                      target.size.height() >= pixels.height();
    const bool settled_oversized =
        stable_ >= kSettledSyncs && target.size != tight;
    if (!fits || settled_oversized) {
      // The GL names are released on the render thread in render(); only
      // the surface they view changes here.
      stale_.push_back({target.texture, target.framebuffer});
      target.texture = target.framebuffer = 0;
      target.releaseMetal();
      id<MTLDevice> device = (__bridge id<MTLDevice>)
          window_->rendererInterface()->getResource(
              window_, QSGRendererInterface::DeviceResource);
      if (device == nil ||
          !target.createMetal(window_, device,
                              fits ? tight
                                   : QSize(step(pixels.width() * headroom),
                                           step(pixels.height() * headroom)))) {
        target.releaseMetal();
        hideQuad();
        return;
      }
    }
    if (quad_ == nullptr) {
      quad_ = new QSGSimpleTextureNode;
      quad_->setOwnsTexture(false);
      appendChildNode(quad_);
    }
    target.used = pixels;
    // The targets can differ in allocated size, and QSGSimpleTextureNode
    // keeps texture coordinates normalized to the texture they were computed
    // for: an unchanged source rect after a texture switch would keep the
    // other target's (measured: a magnified picture). Clearing it first
    // forces the recompute against this texture. Texture pixels map 1:1 onto
    // the quad, so filtering never reaches the unused, stale part.
    quad_->setSourceRect(QRectF());
    quad_->setTexture(target.sg);
    quad_->setSourceRect(QRectF(QPointF(0, 0), QSizeF(pixels)));
    quad_->setRect(rect);
    quad_->markDirty(QSGNode::DirtyMaterial);
    due_ = true;
    drawing_ = next_;
    next_ = (next_ + 1) % targets_.size();
  }

 private:
  bool makeCurrent() {
    if (!surface_) return false;
    if (!gl_) {
      gl_ = std::make_unique<QOpenGLContext>();
      gl_->setFormat(QSurfaceFormat::defaultFormat());
      if (!gl_->create()) {
        gl_.reset();
        return false;
      }
    }
    return gl_->makeCurrent(surface_.get());
  }

  void render() {
    const bool needs_gl = due_ || !stale_.empty() || (retiring_ && gl_) ||
                          (core_ && gl_ && !requested_);
    if (!needs_gl) {
      // No context was ever made (native route), so no renderer exists to
      // free: the same no-context release the OpenGL route makes per pass.
      if (retiring_) retiring_->releaseRenderContext();
      retiring_.reset();
      if (core_ && !requested_) core_->releaseRenderContext();
      return;
    }
    if (!makeCurrent()) return;
    for (const auto& [texture, framebuffer] : stale_) {
      if (framebuffer != 0) glDeleteFramebuffers(1, &framebuffer);
      if (texture != 0) glDeleteTextures(1, &texture);
    }
    stale_.clear();
    if (retiring_) retiring_->releaseRenderContext();
    retiring_.reset();
    if (core_ && retainMpvRenderContextForPass(*core_, requested_) && due_) {
      SharedTarget& target = targets_[drawing_];
      if (target.surface != nullptr && target.ensureGl() &&
          core_->ensureRenderContext()) {
        // No FLIP_Y: into an FBO libmpv writes the top image row at
        // IOSurface row 0, which is exactly the row Metal samples as top.
        core_->render(int(target.framebuffer), target.used.width(),
                      target.used.height(), false);
        waitForGpu();
      }
    }
    due_ = false;
    gl_->doneCurrent();
  }

  // Waits for mpv's GL commands to complete before the Metal pass samples
  // the surface. Not glClientWaitSync with a timeout or glFinish: Apple's GL
  // implements both as a cthread_yield spin, which burned the render
  // thread's core for the whole GPU latency (measured: the bulk of the
  // fallback's extra CPU under Metal). A zero-timeout poll plus a 100 us
  // sleep yields instead, at <= 100 us of added latency.
  static void waitForGpu() {
    GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (fence == nullptr) return;
    GLenum state = glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
    for (GLuint64 waited = 0;
         state == GL_TIMEOUT_EXPIRED && waited < kFenceTimeoutNs;
         waited += kFencePollNs) {
      struct timespec pause{0, long(kFencePollNs)};
      nanosleep(&pause, nullptr);
      state = glClientWaitSync(fence, 0, 0);
    }
    glDeleteSync(fence);
  }

  void hideQuad() {
    if (quad_ != nullptr) {
      removeChildNode(quad_);
      delete quad_;
      quad_ = nullptr;
    }
  }

  QQuickWindow* const window_;
  std::shared_ptr<QOffscreenSurface> surface_;
  QMetaObject::Connection connection_;
  std::shared_ptr<PlayerCore> core_;
  std::shared_ptr<PlayerCore> retiring_;
  std::unique_ptr<QOpenGLContext> gl_;
  std::vector<SharedTarget> targets_;
  std::vector<std::pair<GLuint, GLuint>> stale_;
  std::size_t next_ = 0;
  std::size_t drawing_ = 0;
  static constexpr int kSettledSyncs = 30;
  QSize last_;
  int stable_ = 0;
  bool requested_ = false;
  bool due_ = false;
  QSGSimpleTextureNode* quad_ = nullptr;
};

}  // namespace

QSGNode* updateMpvMetalNode(QSGNode* old_node, std::shared_ptr<PlayerCore> core,
                            QQuickWindow* window,
                            std::shared_ptr<QOffscreenSurface> surface,
                            const QRectF& rect, bool render_requested) {
  auto* node = static_cast<MpvMetalNode*>(old_node);
  if (node == nullptr) node = new MpvMetalNode(window, std::move(surface));
  node->synchronize(std::move(core), rect, render_requested);
  return node;
}

}  // namespace wam::qt
