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

#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <OpenGL/CGLIOSurface.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>

#include <array>

#if !__has_feature(objc_arc)
#error "mpv_metal_texture_node.mm holds Metal objects under ARC"
#endif

namespace wam::qt {
namespace {

// One IOSurface seen twice: as the colour attachment of an OpenGL FBO that
// mpv renders into, and as an MTLTexture the scene graph samples.
struct SharedTarget {
  IOSurfaceRef surface = nullptr;
  GLuint texture = 0;
  GLuint framebuffer = 0;
  id<MTLTexture> metal = nil;
  QSGTexture* sg = nullptr;
  QSize size;

  // Requires the owning OpenGL context to be current.
  void release() {
    delete sg;
    sg = nullptr;
    metal = nil;
    if (framebuffer != 0) glDeleteFramebuffers(1, &framebuffer);
    if (texture != 0) glDeleteTextures(1, &texture);
    framebuffer = texture = 0;
    if (surface != nullptr) CFRelease(surface);
    surface = nullptr;
    size = {};
  }

  bool create(QQuickWindow* window, id<MTLDevice> device, QSize pixels) {
    NSDictionary* properties = @{
      (id)kIOSurfaceWidth : @(pixels.width()),
      (id)kIOSurfaceHeight : @(pixels.height()),
      (id)kIOSurfaceBytesPerElement : @4,
      (id)kIOSurfacePixelFormat : @(kCVPixelFormatType_32BGRA),
    };
    surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    if (surface == nullptr) return false;
    size = pixels;

    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_RECTANGLE, texture);
    const CGLError bound = CGLTexImageIOSurface2D(
        CGLGetCurrentContext(), GL_TEXTURE_RECTANGLE, GL_RGBA, pixels.width(),
        pixels.height(), GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, surface, 0);
    glBindTexture(GL_TEXTURE_RECTANGLE, 0);
    if (bound != kCGLNoError) return false;
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_RECTANGLE, texture, 0);
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE) return false;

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
};

class MpvMetalNode final : public QSGNode {
 public:
  ~MpvMetalNode() override {
    // The quad borrows the targets' textures: drop it first.
    hideQuad();
    // Scene-graph teardown runs on the render thread that owns gl_. Free
    // libmpv's renderer and the GL objects while that context is current.
    // Without gl_ nothing was ever created, so nothing needs a context.
    if (gl_ && makeCurrent()) {
      if (core_) core_->releaseRenderContext();
      for (SharedTarget& target : targets_) target.release();
      gl_->doneCurrent();
    } else if (core_) {
      core_->releaseRenderContext();
    }
  }

  void synchronize(std::shared_ptr<PlayerCore> core, QQuickWindow* window,
                   std::shared_ptr<QOffscreenSurface> surface,
                   const QRectF& rect, bool render_requested) {
    if (!surface_) surface_ = std::move(surface);
    if (core_ != core) {
      if (core_ && gl_ && makeCurrent()) {
        core_->releaseRenderContext();
        gl_->doneCurrent();
      } else if (core_) {
        core_->releaseRenderContext();
      }
      core_ = std::move(core);
    }
    if (core_ && !gl_ && !render_requested) {
      // The native route never asks for mpv presentation: keep that window
      // free of any OpenGL context. With no context ever created there is no
      // renderer to free, so this needs nothing current (same call the GL
      // route makes on every such pass).
      core_->releaseRenderContext();
      hideQuad();
      return;
    }
    if (!core_ || window == nullptr || !makeCurrent()) {
      hideQuad();
      return;
    }
    render(window, rect, render_requested);
    gl_->doneCurrent();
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

  void hideQuad() {
    if (quad_ != nullptr) {
      removeChildNode(quad_);
      delete quad_;
      quad_ = nullptr;
    }
  }

  void render(QQuickWindow* window, const QRectF& rect, bool render_requested) {
    if (!retainMpvRenderContextForPass(*core_, render_requested)) {
      hideQuad();
      return;
    }
    const qreal ratio = window->effectiveDevicePixelRatio();
    const QSize pixels(qMax(1, qRound(rect.width() * ratio)),
                       qMax(1, qRound(rect.height() * ratio)));
    SharedTarget& target = targets_[next_];
    if (target.size != pixels) {
      target.release();
      id<MTLDevice> device = (__bridge id<MTLDevice>)
          window->rendererInterface()->getResource(
              window, QSGRendererInterface::DeviceResource);
      if (device == nil || !target.create(window, device, pixels)) {
        target.release();
        hideQuad();
        return;
      }
    }
    if (!core_->ensureRenderContext()) {
      hideQuad();
      return;
    }
    // No FLIP_Y: into an FBO libmpv writes the top image row at IOSurface row
    // 0, which is exactly the row Metal samples as the top.
    core_->render(int(target.framebuffer), pixels.width(), pixels.height(),
                  false);
    // Submits mpv's GL commands before the scene graph's Metal pass samples
    // the surface.
    glFlush();
    if (quad_ == nullptr) {
      quad_ = new QSGSimpleTextureNode;
      quad_->setOwnsTexture(false);
      appendChildNode(quad_);
    }
    quad_->setTexture(target.sg);
    quad_->setRect(rect);
    quad_->markDirty(QSGNode::DirtyMaterial);
    next_ ^= 1U;
  }

  std::shared_ptr<PlayerCore> core_;
  std::shared_ptr<QOffscreenSurface> surface_;
  std::unique_ptr<QOpenGLContext> gl_;
  std::array<SharedTarget, 2> targets_;
  unsigned next_ = 0;
  QSGSimpleTextureNode* quad_ = nullptr;
};

}  // namespace

QSGNode* updateMpvMetalNode(QSGNode* old_node, std::shared_ptr<PlayerCore> core,
                            QQuickWindow* window,
                            std::shared_ptr<QOffscreenSurface> surface,
                            const QRectF& rect, bool render_requested) {
  auto* node = static_cast<MpvMetalNode*>(old_node);
  if (node == nullptr) node = new MpvMetalNode;
  node->synchronize(std::move(core), window, std::move(surface), rect,
                    render_requested);
  return node;
}

}  // namespace wam::qt
