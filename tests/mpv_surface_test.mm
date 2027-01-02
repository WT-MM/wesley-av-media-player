// mpv's own layer: beneath Qt's view, right way up, at the window's size, and
// every mpv_render_* call with the OpenGL context that made the renderer, a
// picture on screen when it is due and nobody kept waiting for it.
// The windows are made but never shown. mpv's renderer is a fake that paints
// the first rows of its target green and the rest in one colour.
#include "fakes/mpv_runtime/injected_mpv_runtime.hpp"
#include "qt/macos/mpv_surface.hpp"
#include "qt/player_core_p.hpp"
#include "support/expect.hpp"

#include <QElapsedTimer>
#include <QGuiApplication>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QQuickWindow>

#include <mpv/render_gl.h>

#import <AppKit/AppKit.h>

#include <chrono>
#include <clocale>
#include <map>
#include <set>

namespace {

struct Renders {
  QOpenGLContext* made = nullptr;
  int frees = 0;
  int pictures = 0;
  std::set<int> targets;
};
std::map<mpv_render_context*, Renders> renderers;
bool foreign_context = false;
int next_renderer = 0;
bool waited = false;
std::int64_t next_due = 0;  // of a picture not drawn yet, 0 without one
float blue = 0;

std::int64_t fakeTime(mpv_handle*) {
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

mpv_render_context* current(mpv_render_context* renderer) {
  foreign_context |= QOpenGLContext::currentContext() != renderers.at(renderer).made;
  return renderer;
}

int fakeCreate(mpv_render_context** out, mpv_handle*, mpv_render_param*) {
  *out = reinterpret_cast<mpv_render_context*>(static_cast<std::uintptr_t>(0x1000 + 16 * next_renderer++));
  renderers[*out].made = QOpenGLContext::currentContext();
  return 0;
}
void fakeFree(mpv_render_context* renderer) { ++renderers.at(current(renderer)).frees; }
std::uint64_t fakeUpdate(mpv_render_context* renderer) { current(renderer); return 0; }
void fakeCallback(mpv_render_context* renderer, mpv_render_update_fn, void*) { current(renderer); }
int fakeInfo(mpv_render_context* renderer, mpv_render_param parameter) {
  current(renderer);
  // In nanoseconds, as mpv has it.
  *static_cast<mpv_render_frame_info*>(parameter.data) = {next_due != 0 ? std::uint64_t{MPV_RENDER_FRAME_INFO_PRESENT} : 0,
                                                          next_due * 1000};
  return 0;
}
int fakeRender(mpv_render_context* renderer, mpv_render_param* parameters) {
  Renders& renders = renderers.at(current(renderer));
  next_due = 0;
  waited |= parameters[2].type != MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME || *static_cast<const int*>(parameters[2].data) != 0;
  const auto* target = static_cast<const mpv_opengl_fbo*>(parameters[0].data);
  const bool flip = *static_cast<const int*>(parameters[1].data) != 0;
  ++renders.pictures;
  renders.targets.insert(target->fbo);
  QOpenGLFunctions* gl = renders.made->functions();
  gl->glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(target->fbo));
  gl->glDisable(GL_SCISSOR_TEST);
  gl->glClearColor(1, 0, blue, 1);
  gl->glClear(GL_COLOR_BUFFER_BIT);
  // mpv puts the top of the picture at row 0 unless it is asked to flip.
  gl->glEnable(GL_SCISSOR_TEST);
  gl->glScissor(0, flip ? target->h - 10 : 0, target->w, 10);
  gl->glClearColor(0, 1, 0, 1);
  gl->glClear(GL_COLOR_BUFFER_BIT);
  gl->glDisable(GL_SCISSOR_TEST);
  return 0;
}

std::shared_ptr<wam::qt::PlayerCore> makeCore() {
  // The real client, with a fake renderer.
  const wam::playback::mpv::MpvApi api{
      &::mpv_abort_async_command, &::mpv_client_api_version, &::mpv_command,
      &::mpv_command_async, &::mpv_create, &::mpv_error_string, &::mpv_free,
      &::mpv_get_property, &::mpv_get_property_string, &fakeTime, &::mpv_initialize,
      &::mpv_observe_property, &fakeCreate, &fakeFree, &fakeInfo,
      &fakeRender, &fakeCallback, &fakeUpdate, &::mpv_request_log_messages,
      &::mpv_set_option_string, &::mpv_set_property, &::mpv_set_property_async,
      &::mpv_set_property_string, &::mpv_set_wakeup_callback, &::mpv_terminate_destroy,
      &::mpv_wait_event,
  };
  auto core = std::make_shared<wam::qt::PlayerCore>(nullptr);
  require(core->initialize(wam::playback::mpv::MpvRuntimeTestAccess::create(api)), "mpv starts");
  return core;
}

NSArray<NSView*>* siblings(QQuickWindow& window) {
  return ((__bridge NSView*)reinterpret_cast<void*>(window.winId())).superview.subviews;
}

}  // namespace

int main(int argc, char** argv) {
  @autoreleasepool {
    qputenv("QT_MAC_DISABLE_FOREGROUND_APPLICATION_TRANSFORM", "1");
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    QGuiApplication app(argc, argv);
    std::setlocale(LC_NUMERIC, "C");

    QQuickWindow window;
    window.resize(160, 90);
    const NSUInteger views = siblings(window).count;
    int resizes = 0;
    wam::macos::MpvSurface* drawn = nullptr;
    const auto core = makeCore();
    auto surface = wam::macos::MpvSurface::create(window, core, [&] {
      ++resizes;
      if (drawn != nullptr) drawn->draw();
    });
    if (surface == nullptr && QOpenGLContext::currentContext() == nullptr) {
      std::cerr << "SKIP: no OpenGL context on this host\n";
      return 77;
    }
    require(surface != nullptr, "the window takes a surface");
    drawn = surface.get();

    NSView* qt_view = (__bridge NSView*)reinterpret_cast<void*>(window.winId());
    const NSUInteger at = [siblings(window) indexOfObject:qt_view];
    expect(siblings(window).count == views + 1 && at > 0, "the layer is beneath Qt's view");
    NSView* host = at > 0 ? siblings(window)[at - 1] : nil;
    expect(NSEqualRects(host.frame, qt_view.frame), "and covers the same area");
    expect(!surface->showing() && surface->picture().isNull(), "it shows nothing before mpv draws");

    for (int i = 0; i < 8; ++i) surface->draw();
    expect(QOpenGLContext::currentContext() == nullptr, "no OpenGL context is left current");
    expect(core->renderContextBusy() && renderers.size() == 1, "drawing makes one renderer");
    const Renders& renders = renderers.begin()->second;
    expect(renders.pictures == 8 && renders.targets.size() <= 3, "which draws into at most three buffers");
    QImage picture = surface->picture();
    const qreal scale = window.devicePixelRatio();
    expect(picture.size() == QSize(160, 90) * scale, "at the window's own resolution");
    expect(picture.pixelColor(5, 0) == QColor(0, 255, 0) && picture.pixelColor(5, picture.height() - 1) == QColor(255, 0, 0),
           "the top of the picture is at the top");

    // mpv draws ahead of time.
    const auto newest = [&] { return surface->picture().pixelColor(5, picture.height() - 1).blue(); };
    const auto drawAhead = [&](float colour, int milliseconds) {
      blue = colour;
      next_due = fakeTime(nullptr) + 1000 * milliseconds;
      surface->draw();
    };
    QElapsedTimer clock;
    clock.start();
    drawAhead(1, 60);
    expect(!waited, "mpv is never asked to wait on the GUI thread");
    expect(newest() == 0, "a picture that is not due yet does not show");
    while (newest() != 255 && clock.elapsed() < 5000) QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 20);
    expect(newest() == 255 && clock.elapsed() >= 55, "and does once it is due");
    drawAhead(0, 5000);
    drawAhead(1, 5000);
    expect(newest() == 255, "one due further ahead than mpv draws shows at once");
    drawAhead(0, 60);
    drawAhead(1, 60);
    expect(newest() == 0, "the next picture means that the one before is due");

    const int before = resizes;
    window.resize(200, 150);
    expect(resizes > before, "a resize asks for a picture in the same layout pass");
    expect(surface->picture().size() == QSize(200, 150) * scale, "and the picture has the new size");

    // A second window, drawing in turn with the first.
    QQuickWindow other;
    other.resize(120, 80);
    const auto other_core = makeCore();
    auto other_surface = wam::macos::MpvSurface::create(other, other_core, [] {});
    require(other_surface != nullptr, "a second window takes one too");
    other_surface->draw();
    surface->draw();
    other_surface->draw();
    expect(renderers.size() == 2, "each window has a renderer of its own");
    other_surface.reset();
    expect(!other_core->renderContextBusy(), "closing a surface frees its renderer at once");
    expect(core->renderContextBusy(), "and leaves the other window's alone");

    // The native route takes the window back.
    core->revokeRenderContext();
    drawn = nullptr;
    surface.reset();
    expect(!core->renderContextBusy() && wam::qt::RenderLifecycle::phase(core->renderLifecycleSnapshot()) ==
                                             wam::qt::RenderPhase::Empty,
           "a revoked renderer is released with its surface");
    expect(host.superview == nil, "and the layer leaves the window");

    // And gives it up again.
    core->allowRenderContext();
    surface = wam::macos::MpvSurface::create(window, core, [] {});
    require(surface != nullptr, "the window takes a surface again");
    surface->draw();
    expect(surface->showing(), "mpv draws again after a round trip");
    surface.reset();

    for (const auto& [renderer, seen] : renderers) expect(seen.frees == 1, "every renderer is freed once");
    expect(!foreign_context, "every call had the renderer's own OpenGL context");
  }
  return failures == 0 ? 0 : 1;
}
