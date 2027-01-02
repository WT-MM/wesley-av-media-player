// OpenGL is what libmpv renders with on macOS.
#define GL_SILENCE_DEPRECATION
#include "qt/macos/mpv_surface.hpp"

#include "platform/macos/native_layer_host_view.hpp"
#include "qt/player_core_p.hpp"

#import <AppKit/AppKit.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>

#include <OpenGL/CGLIOSurface.h>
#include <OpenGL/OpenGL.h>

#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QQuickWindow>
#include <QTimer>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>
#include <vector>

@interface WAMMpvHostView : NSView
@property(nonatomic, copy) void (^resized)(void);
@end

@implementation WAMMpvHostView
- (void)setFrameSize:(NSSize)size {
  [super setFrameSize:size];
  if (self.resized) self.resized();
}
- (void)viewDidChangeBackingProperties {
  [super viewDidChangeBackingProperties];
  if (self.resized) self.resized();
}
@end

namespace wam::macos {
namespace {

struct Buffer {
  IOSurfaceRef surface{nullptr};
  GLuint texture{0};
  GLuint framebuffer{0};
};

// The one on screen, the one the window server may still be reading, and the
// one being drawn or waiting for its time.
constexpr std::size_t kBuffers = 3;
// More than mpv ever draws ahead (its video-timing-offset is 50 ms).
constexpr std::chrono::milliseconds kLongestWait{100};

}  // namespace

struct MpvSurface::Impl {
  std::shared_ptr<qt::PlayerCore> core;
  QOffscreenSurface offscreen;
  QOpenGLContext context;
  WAMMpvHostView* host{nil};
  std::vector<Buffer> buffers;  // oldest first
  QTimer due;  // while it runs, the last one waits for its time
  int width{0};
  int height{0};
  NSColorSpace* colors{nil};
  bool drawing{false};

  // The buffer on screen, or null.
  const Buffer* shown() const {
    const std::size_t count = buffers.size() - (due.isActive() ? 1 : 0);
    return count > 0 ? &buffers[count - 1] : nullptr;
  }

  void show() {
    due.stop();
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    host.layer.contentsScale = host.window.backingScaleFactor;
    host.layer.contents = (__bridge id)buffers.back().surface;
    [CATransaction commit];
  }

  void dropBuffers() {
    due.stop();
    for (const Buffer& buffer : buffers) {
      glDeleteFramebuffers(1, &buffer.framebuffer);
      glDeleteTextures(1, &buffer.texture);
      CFRelease(buffer.surface);
    }
    buffers.clear();
  }

  // A buffer of the current size nobody is reading, moved to the end, which is
  // on screen until then.
  Buffer* next() {
    for (std::size_t i = 0; i + 1 < buffers.size(); ++i) {
      if (IOSurfaceIsInUse(buffers[i].surface)) continue;
      std::rotate(buffers.begin() + i, buffers.begin() + i + 1, buffers.end());
      return &buffers.back();
    }
    if (buffers.size() >= kBuffers) {
      // The window server is behind: take the oldest rather than wait for it.
      std::rotate(buffers.begin(), buffers.begin() + 1, buffers.end());
      return &buffers.back();
    }
    Buffer buffer;
    buffer.surface = IOSurfaceCreate((__bridge CFDictionaryRef) @{
      (id)kIOSurfaceWidth : @(width),
      (id)kIOSurfaceHeight : @(height),
      (id)kIOSurfaceBytesPerElement : @4,
      (id)kIOSurfacePixelFormat : @(static_cast<unsigned>('BGRA')),
    });
    if (buffer.surface == nullptr) return nullptr;
    // mpv's output is the window's own colours, as when it drew into the window.
    if (CGColorSpaceRef space = colors.CGColorSpace) {
      if (CFPropertyListRef list = CGColorSpaceCopyPropertyList(space)) {
        IOSurfaceSetValue(buffer.surface, kIOSurfaceColorSpace, list);
        CFRelease(list);
      }
    }
    glGenTextures(1, &buffer.texture);
    glBindTexture(GL_TEXTURE_RECTANGLE, buffer.texture);
    const CGLError bound = CGLTexImageIOSurface2D(
        CGLGetCurrentContext(), GL_TEXTURE_RECTANGLE, GL_RGBA8, width, height,
        GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, buffer.surface, 0);
    glBindTexture(GL_TEXTURE_RECTANGLE, 0);
    glGenFramebuffers(1, &buffer.framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, buffer.framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_RECTANGLE, buffer.texture, 0);
    buffers.push_back(buffer);
    if (bound != kCGLNoError ||
        glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      dropBuffers();
      return nullptr;
    }
    return &buffers.back();
  }
};

MpvSurface::MpvSurface(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

std::unique_ptr<MpvSurface> MpvSurface::create(
    QQuickWindow& window, std::shared_ptr<qt::PlayerCore> core,
    std::function<void()> resized) {
  auto impl = std::make_unique<Impl>();
  impl->core = std::move(core);
  QSurfaceFormat format;
  format.setRenderableType(QSurfaceFormat::OpenGL);
  format.setProfile(QSurfaceFormat::CoreProfile);
  format.setVersion(3, 2);
  format.setDepthBufferSize(0);
  format.setStencilBufferSize(0);
  impl->context.setFormat(format);
  impl->offscreen.setFormat(format);
  impl->offscreen.create();
  if (!impl->context.create() || !impl->context.makeCurrent(&impl->offscreen))
    return nullptr;

  CALayer* layer = [CALayer layer];
  layer.backgroundColor = NSColor.blackColor.CGColor;
  layer.opaque = YES;
  layer.actions = @{
    @"bounds" : NSNull.null,
    @"position" : NSNull.null,
    @"contents" : NSNull.null,
  };
  WAMMpvHostView* host = [[WAMMpvHostView alloc] initWithFrame:NSZeroRect];
  host.layer = layer;  // Before wantsLayer, or AppKit makes its own.
  host.wantsLayer = YES;
  host.layerContentsRedrawPolicy = NSViewLayerContentsRedrawNever;
  host.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  if (!placeBeneathQtView(reinterpret_cast<void*>(window.winId()), (__bridge void*)host, nullptr))
    return nullptr;
  host.resized = ^{ resized(); };
  impl->host = host;
  impl->due.setSingleShot(true);
  impl->due.setTimerType(Qt::PreciseTimer);
  QObject::connect(&impl->due, &QTimer::timeout, &impl->due, [it = impl.get()] { it->show(); });
  impl->context.doneCurrent();
  return std::unique_ptr<MpvSurface>(new MpvSurface(std::move(impl)));
}

MpvSurface::~MpvSurface() {
  impl_->host.resized = nil;
  [impl_->host removeFromSuperview];
  if (impl_->context.makeCurrent(&impl_->offscreen)) {
    impl_->core->releaseRenderContext();
    impl_->dropBuffers();
    impl_->context.doneCurrent();
  }
}

const std::shared_ptr<qt::PlayerCore>& MpvSurface::core() const noexcept {
  return impl_->core;
}

void MpvSurface::draw() {
  // mpv's first render delivers queued work that can ask for another.
  if (std::exchange(impl_->drawing, true)) return;
  @autoreleasepool {
    const CGFloat scale = impl_->host.window.backingScaleFactor;
    const NSSize size = impl_->host.bounds.size;
    const int width = static_cast<int>(std::lround(size.width * scale));
    const int height = static_cast<int>(std::lround(size.height * scale));
    if (width > 0 && height > 0 && impl_->context.makeCurrent(&impl_->offscreen)) {
      NSColorSpace* colors = impl_->host.window.colorSpace;
      if (width != impl_->width || height != impl_->height || ![colors isEqual:impl_->colors]) {
        impl_->dropBuffers();
        impl_->width = width;
        impl_->height = height;
        impl_->colors = colors;
      } else if (impl_->due.isActive()) {
        // mpv hands over a picture only when the one before it is due.
        impl_->show();
      }
      // Before a buffer is taken: a context that cannot be made shows nothing.
      if (impl_->core->ensureRenderContext()) {
        if (const Buffer* buffer = impl_->next()) {
          // Row 0 of an IOSurface is its top line, so nothing is flipped.
          std::chrono::microseconds early{0};
          impl_->core->render(static_cast<int>(buffer->framebuffer), width, height, false, &early);
          glFlush();
          // Waiting inside mpv would hold up the whole interface, which then
          // moved at the film's rate.
          const auto wait = std::chrono::round<std::chrono::milliseconds>(early);
          if (wait.count() > 0 && wait < kLongestWait) impl_->due.start(wait);
          else impl_->show();
        }
      }
      // Left current, it would pass for the context of a window that has none.
      impl_->context.doneCurrent();
    }
  }
  impl_->drawing = false;
}

bool MpvSurface::showing() const noexcept {
  return impl_->shown() != nullptr;
}

QImage MpvSurface::picture() const {
  const Buffer* buffer = impl_->shown();
  if (buffer == nullptr) return {};
  IOSurfaceRef surface = buffer->surface;
  if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) return {};
  const QImage picture = QImage(static_cast<const uchar*>(IOSurfaceGetBaseAddress(surface)),
                                impl_->width, impl_->height,
                                static_cast<qsizetype>(IOSurfaceGetBytesPerRow(surface)),
                                QImage::Format_RGB32).copy();
  IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
  return picture;
}

}  // namespace wam::macos
