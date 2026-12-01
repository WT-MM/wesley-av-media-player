#include "mpv_video_item.hpp"
#include "editor_overview.hpp"

#include "mpv_render_context_policy.hpp"
#include "player_controller.hpp"
#include "player_core_p.hpp"
#include "wam_editor_core.h"
#ifdef Q_OS_UNIX
#include "editor_terminal.hpp"
#endif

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

#include <algorithm>
#include <cmath>
#include <mutex>
#include <optional>

namespace wam::qt {
namespace {

class MpvRenderNode final : public QSGRenderNode {
 public:
  ~MpvRenderNode() override { releaseCore(); }

  void synchronize(std::shared_ptr<PlayerCore> core, QQuickWindow* window,
                   const QRectF& rect, bool render_requested,
                   std::optional<QRectF> confined = std::nullopt, qreal opacity = 1.0,
                   const MpvVideoItem::EffectState* effects = nullptr) {
    if (core_ != core) {
      releaseCore();
      core_ = std::move(core);
    }
    window_ = window;
    rect_ = rect;
    render_requested_ = render_requested;
    confined_ = confined;
    opacity_ = opacity;
    const MpvVideoItem::EffectState none;
    const MpvVideoItem::EffectState& e = effects != nullptr ? *effects : none;
    if (e.cube != cube_) {
      cube_ = e.cube;
      cube_dirty_ = true;
    }
    transform_ = e.transform;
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
  // paid only by the editor's viewer, never by the player window. Below full
  // opacity the copy is a textured quad blended at that opacity instead (a
  // blit cannot blend).
  void renderConfined(QOpenGLFunctions& gl, GLint framebuffer, GLint height) {
    auto* extra = QOpenGLContext::currentContext()->extraFunctions();
    const qreal dpr = window_->effectiveDevicePixelRatio();
    const QRect device(qRound(confined_->x() * dpr), qRound(confined_->y() * dpr),
                       qRound(confined_->width() * dpr), qRound(confined_->height() * dpr));
    if (extra == nullptr || device.width() <= 0 || device.height() <= 0) return;
    if (target_size_ != device.size()) {
      releaseTarget();
      gl.glGenFramebuffers(1, &target_fbo_);
      gl.glGenTextures(1, &target_color_);
      gl.glBindTexture(GL_TEXTURE_2D, target_color_);
      gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, device.width(), device.height(), 0, GL_RGBA, GL_UNSIGNED_BYTE,
                      nullptr);
      gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      gl.glBindFramebuffer(GL_FRAMEBUFFER, target_fbo_);
      gl.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target_color_, 0);
      target_size_ = device.size();
    }
    // Rendered with the default framebuffer's flip: the blit copies rows
    // unchanged, so the orientation is the one direct rendering would give.
    core_->render(int(target_fbo_), device.width(), device.height(), true);
    const GLint bottom = height - device.y() - device.height();
    if ((opacity_ < 0.999 || !cube_.empty() || transform_) &&
        drawBlended(gl, *extra, framebuffer, QRect(device.x(), bottom, device.width(), device.height())))
      return;
    extra->glBindFramebuffer(GL_READ_FRAMEBUFFER, target_fbo_);
    extra->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(framebuffer));
    extra->glBlitFramebuffer(0, 0, device.width(), device.height(), device.x(), bottom,
                             device.x() + device.width(), bottom + device.height(),
                             GL_COLOR_BUFFER_BIT, GL_NEAREST);
    extra->glBindFramebuffer(GL_FRAMEBUFFER, GLuint(framebuffer));
  }

  // The target texture drawn into `framebuffer` over `rect` (bottom-left
  // device pixels) at opacity_, source-over. False if the program cannot be
  // built (the caller then blits, opaque).
  bool drawBlended(QOpenGLFunctions& gl, QOpenGLExtraFunctions& extra, GLint framebuffer, const QRect& rect) {
    QOpenGLContext* context = QOpenGLContext::currentContext();
    const bool core = context->format().profile() == QSurfaceFormat::CoreProfile;
    if (program_ == 0) {
      const QByteArray head = core ? "#version 150\n#define IN in\n#define OUTV out\n"
                                   : "#version 120\n#define IN attribute\n#define OUTV varying\n";
      const QByteArray vs = head + "IN vec2 p; OUTV vec2 t; void main() { t = p * 0.5 + 0.5; gl_Position = vec4(p, 0.0, 1.0); }";
      // The editor's effects, with the export's maths (computed by the Rust
      // core, passed in): q is this pixel in the item's top-left logical
      // points; the picture shown there is the default picture's at
      // inverse(M) q, if that lies in the crop mask; then the colour LUT.
      const QByteArray fs =
          (core ? QByteArray("#version 150\nin vec2 t; out vec4 c;\n#define OUT c\n#define TEX texture\n#define TEX3 texture\n")
                : QByteArray("#version 120\nvarying vec2 t;\n#define OUT gl_FragColor\n#define TEX texture2D\n#define TEX3 texture3D\n")) +
          "uniform sampler2D s; uniform sampler3D lut; uniform float a; uniform int useLut; uniform int useXf;"
          "uniform vec2 size; uniform mat2 inv; uniform vec2 tr; uniform vec4 mask; uniform float lutN;"
          "void main() {"
          "  vec2 uv = t;"
          "  if (useXf == 1) {"
          "    vec2 q = vec2(t.x * size.x, (1.0 - t.y) * size.y);"
          "    vec2 p = inv * (q - tr);"
          "    if (p.x < mask.x || p.y < mask.y || p.x > mask.x + mask.z || p.y > mask.y + mask.w) { OUT = vec4(0.0); return; }"
          "    uv = vec2(p.x / size.x, 1.0 - p.y / size.y);"
          "  }"
          "  vec3 rgb = TEX(s, uv).rgb;"
          "  if (useLut == 1) rgb = TEX3(lut, rgb * ((lutN - 1.0) / lutN) + 0.5 / lutN).rgb;"
          "  OUT = vec4(rgb * a, a);"
          "}";
      const auto compile = [&gl](GLenum kind, const QByteArray& source) {
        const GLuint shader = gl.glCreateShader(kind);
        const char* text = source.constData();
        gl.glShaderSource(shader, 1, &text, nullptr);
        gl.glCompileShader(shader);
        GLint ok = 0;
        gl.glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
        return ok ? shader : (gl.glDeleteShader(shader), 0u);
      };
      const GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
      if (v == 0 || f == 0) return false;
      program_ = gl.glCreateProgram();
      gl.glAttachShader(program_, v);
      gl.glAttachShader(program_, f);
      gl.glBindAttribLocation(program_, 0, "p");
      gl.glLinkProgram(program_);
      gl.glDeleteShader(v);
      gl.glDeleteShader(f);
      GLint ok = 0;
      gl.glGetProgramiv(program_, GL_LINK_STATUS, &ok);
      if (!ok) {
        gl.glDeleteProgram(program_);
        program_ = 0;
        return false;
      }
      static const GLfloat quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
      gl.glGenBuffers(1, &quad_);
      gl.glBindBuffer(GL_ARRAY_BUFFER, quad_);
      gl.glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
    }
    gl.glBindFramebuffer(GL_FRAMEBUFFER, GLuint(framebuffer));
    gl.glViewport(rect.x(), rect.y(), rect.width(), rect.height());
    gl.glDisable(GL_SCISSOR_TEST);
    gl.glDisable(GL_DEPTH_TEST);
    gl.glEnable(GL_BLEND);
    // Premultiplied source-over (Qt's own convention): colour blends by the
    // opacity, and the window stays opaque where the base is.
    gl.glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    gl.glUseProgram(program_);
    gl.glActiveTexture(GL_TEXTURE0);
    gl.glBindTexture(GL_TEXTURE_2D, target_color_);
    gl.glUniform1i(gl.glGetUniformLocation(program_, "s"), 0);
    gl.glUniform1f(gl.glGetUniformLocation(program_, "a"), GLfloat(std::clamp<qreal>(opacity_, 0, 1)));
    // The LUT as a 3D texture (uploaded when it changes).
    const int n = cube_.empty() ? 0 : int(std::lround(std::cbrt(double(cube_.size() / 3))));
    if (cube_dirty_) {
      if (lut_tex_ == 0)
        gl.glGenTextures(1, &lut_tex_);
      if (n > 1) {
        gl.glBindTexture(GL_TEXTURE_3D, lut_tex_);
        gl.glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        gl.glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl.glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl.glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        gl.glTexParameteri(GL_TEXTURE_3D, 0x8072 /* GL_TEXTURE_WRAP_R */, GL_CLAMP_TO_EDGE);
        extra.glTexImage3D(GL_TEXTURE_3D, 0, GL_RGB32F, n, n, n, 0, GL_RGB, GL_FLOAT, cube_.data());
      }
      cube_dirty_ = false;
    }
    gl.glUniform1i(gl.glGetUniformLocation(program_, "useLut"), n > 1 ? 1 : 0);
    gl.glUniform1f(gl.glGetUniformLocation(program_, "lutN"), GLfloat(std::max(n, 2)));
    gl.glUniform1i(gl.glGetUniformLocation(program_, "lut"), 1);
    if (n > 1) {
      gl.glActiveTexture(GL_TEXTURE1);
      gl.glBindTexture(GL_TEXTURE_3D, lut_tex_);
      gl.glActiveTexture(GL_TEXTURE0);
    }
    gl.glUniform1i(gl.glGetUniformLocation(program_, "useXf"), transform_ ? 1 : 0);
    if (transform_) {
      const auto& m = *transform_;
      const double det = m[0] * m[3] - m[1] * m[2];
      const GLfloat inv[4] = {GLfloat(m[3] / det), GLfloat(-m[1] / det), GLfloat(-m[2] / det), GLfloat(m[0] / det)};
      gl.glUniformMatrix2fv(gl.glGetUniformLocation(program_, "inv"), 1, GL_FALSE, inv);
      gl.glUniform2f(gl.glGetUniformLocation(program_, "tr"), GLfloat(m[4]), GLfloat(m[5]));
      gl.glUniform4f(gl.glGetUniformLocation(program_, "mask"), GLfloat(m[6]), GLfloat(m[7]), GLfloat(m[8]), GLfloat(m[9]));
      gl.glUniform2f(gl.glGetUniformLocation(program_, "size"), GLfloat(confined_->width()), GLfloat(confined_->height()));
    }
    if (core) {
      if (vao_ == 0) extra.glGenVertexArrays(1, &vao_);
      extra.glBindVertexArray(vao_);
    }
    gl.glBindBuffer(GL_ARRAY_BUFFER, quad_);
    gl.glEnableVertexAttribArray(0);
    gl.glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
    gl.glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    gl.glDisableVertexAttribArray(0);
    if (core) {
      extra.glBindVertexArray(0);

    }
    gl.glUseProgram(0);
    return true;
  }

  void releaseTarget() {
    QOpenGLContext* context = QOpenGLContext::currentContext();
    if (context != nullptr && target_fbo_ != 0) {
      context->functions()->glDeleteFramebuffers(1, &target_fbo_);
      context->functions()->glDeleteTextures(1, &target_color_);
    }
    if (context != nullptr && program_ != 0) {
      context->functions()->glDeleteProgram(program_);
      context->functions()->glDeleteBuffers(1, &quad_);
    }
    if (context && vao_) context->extraFunctions()->glDeleteVertexArrays(1, &vao_);
    vao_ = 0;
    if (context != nullptr && lut_tex_ != 0)
      context->functions()->glDeleteTextures(1, &lut_tex_);
    lut_tex_ = 0;
    cube_dirty_ = !cube_.empty();
    program_ = 0;
    quad_ = 0;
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
  GLuint target_color_ = 0;  // a texture: blitted, or drawn blended
  GLuint program_ = 0;
  GLuint quad_ = 0;
  GLuint vao_ = 0;
  qreal opacity_ = 1.0;
  std::vector<float> cube_;
  bool cube_dirty_ = false;
  GLuint lut_tex_ = 0;
  std::optional<std::array<double, 10>> transform_;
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
  if (!effects_.isEmpty() && new_geometry.size() != old_geometry.size()) resolveEffects();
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
                    follows_item_rect_ ? std::optional(confinedRect()) : std::nullopt, layer_opacity_, &effect_state_);
  return node;
}

QRectF MpvVideoItem::confinedRect() const {
  return follows_item_rect_ ? mapRectToScene(boundingRect()) : QRectF();
}

void MpvVideoItem::setLayerOpacity(qreal opacity) {
  opacity = std::clamp<qreal>(std::isfinite(opacity) ? opacity : 1.0, 0.0, 1.0);
  if (layer_opacity_ == opacity) return;
  layer_opacity_ = opacity;
#if defined(Q_OS_MACOS)
  native_video_item_->setLayerOpacity(opacity);
#endif
  emit layerOpacityChanged();
  update();
}

void MpvVideoItem::setEffects(const QVariantMap& effects) {
  if (effects_ == effects) return;
  effects_ = effects;
  resolveEffects();
  emit effectsChanged();
}

// The export's own numbers for this item's size: the Rust LUT for the
// colour fields, the Rust view transform for crop/rotate/flip.
void MpvVideoItem::resolveEffects() {
  EffectState state;
  const auto num = [this](const char* key, double fallback) {
    const QVariant v = effects_.value(QLatin1String(key));
    return v.isValid() ? v.toDouble() : fallback;
  };
  const auto exposure = std::int32_t(num("exposure", 0)), contrast = std::int32_t(num("contrast", 100)),
             saturation = std::int32_t(num("saturation", 100)), temperature = std::int32_t(num("temperature", 0));
  if (exposure != 0 || contrast != 100 || saturation != 100 || temperature != 0) {
    state.cube.resize(33 * 33 * 33 * 3);
    if (!wam_color_lut(exposure, contrast, saturation, temperature, 33, state.cube.data(), state.cube.size()))
      state.cube.clear();
  }
  const QVariantList crop = effects_.value(QStringLiteral("crop")).toList();
  std::int32_t c[4] = {0, 0, 0, 0};
  for (int i = 0; i < 4 && i < crop.size(); ++i) c[i] = std::int32_t(crop[i].toInt());
  const auto rotation = std::int32_t(num("rotation", 0));
  const bool flip_h = effects_.value(QStringLiteral("flipH")).toBool(), flip_v = effects_.value(QStringLiteral("flipV")).toBool();
  // A grade comes with the identity transform and the picture's own rect as
  // its mask, so only the picture is graded -- never the letterbox, which
  // the export pads after its LUT.
  if ((c[0] || c[1] || c[2] || c[3] || rotation || flip_h || flip_v || !state.cube.empty()) && width() > 0 &&
      height() > 0) {
    std::array<double, 10> t{};
    if (wam_effect_view(num("srcW", 0), num("srcH", 0), width(), height(), c, rotation, flip_h, flip_v, t.data(),
                        t.data() + 6, nullptr))
      state.transform = t;
  }
  const bool changed = state.cube != effect_state_.cube || state.transform != effect_state_.transform;
  effect_state_ = std::move(state);
  if (!changed) return;
#if defined(Q_OS_MACOS)
  native_video_item_->setLayerEffects(effect_state_.cube, effect_state_.cube.empty() ? 0 : 33, effect_state_.transform);
#endif
  update();
}

void MpvVideoItem::setLayerOnTop(bool on_top) {
  if (layer_on_top_ == on_top) return;
  layer_on_top_ = on_top;
#if defined(Q_OS_MACOS)
  native_video_item_->setLayerOnTop(on_top);
#endif
  emit layerOnTopChanged();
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
    follow_connection_ = connect(window(), &QQuickWindow::afterAnimating, this, [this, previous = confinedRect()]() mutable {
      const QRectF rect = confinedRect();
      if (rect == previous) return;
      previous = rect;
#if defined(Q_OS_MACOS)
      native_video_item_->setLayerViewport(rect);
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
#ifdef Q_OS_UNIX
    qmlRegisterType<EditorTerminal>("Wam", 1, 0, "TerminalSurface");
#endif
    qmlRegisterType<EditorOverview>("Wam", 1, 0, "EditorOverview");
    qmlRegisterType<MpvVideoItem>("Wam", 1, 0, "MpvVideo");
  });
}

}  // namespace wam::qt
