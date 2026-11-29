#pragma once

#include <QtGlobal>

QT_BEGIN_NAMESPACE
class QQmlEngine;
QT_END_NAMESPACE

namespace wam::qt {

// The queue panel's row pictures: image://queuethumb/<percent-encoded path>.
//
// On macOS these come from QuickLook (QLThumbnailGenerator), the same path
// Finder uses -- and the one WAM's own thumbnail extension
// (packaging/quicklook) serves for the containers the system cannot read. It
// runs off the main thread on QuickLook's own queue and keeps its own disk
// cache; the decoded pictures are small (the row's requested size, at most
// kMaxEdge pixels on a side) and QML's pixmap cache, which is bounded, holds
// the ones in use. A file QuickLook cannot picture gets no image and the row
// keeps its placeholder glyph. Elsewhere the provider is not registered and
// every row shows the glyph.
inline constexpr int kQueueThumbnailMaxEdge = 256;

#if defined(Q_OS_MACOS)
void registerQueueThumbnailProvider(QQmlEngine &engine);
#else
inline void registerQueueThumbnailProvider(QQmlEngine &) {}
#endif

} // namespace wam::qt
