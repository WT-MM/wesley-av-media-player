#pragma once

#include <QRectF>

#include <memory>

class QOffscreenSurface;
class QQuickWindow;
class QSGNode;

namespace wam::qt {

class PlayerCore;

// The libmpv fallback under the Metal scene graph (WAM_SCENEGRAPH_API=metal).
//
// libmpv's render API is OpenGL-only, so under Metal the item cannot draw into
// Qt's render target. Instead mpv renders, in a private OpenGL context, into
// an FBO whose colour attachment is an IOSurface; the same IOSurface is
// wrapped as an MTLTexture and composited by an ordinary texture node. That is
// zero-copy (no readback, no upload) at the cost of one full-size textured
// quad per frame, which the OpenGL route avoids by drawing in place.
//
// Two IOSurfaces alternate so mpv never writes the surface the previous
// frame's Metal pass may still be sampling.
//
// Called from MpvVideoItem::updatePaintNode (render thread, GUI blocked).
// `surface` is created on the GUI thread by the item and shared so the node
// can make its context current at teardown even after the item is gone.
[[nodiscard]] QSGNode* updateMpvMetalNode(
    QSGNode* old_node, std::shared_ptr<PlayerCore> core, QQuickWindow* window,
    std::shared_ptr<QOffscreenSurface> surface, const QRectF& rect,
    bool render_requested);

}  // namespace wam::qt
