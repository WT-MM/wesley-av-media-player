#pragma once

#include <QColor>
#include <QQuickItem>
#include <QVariantList>

namespace wam::qt {

// A dense lane has two batches of rectangles on one scene-graph node.
// Scrolling translates the node until the lane requests a new loaded span.
class EditorOverview : public QQuickItem {
  Q_OBJECT
 public:
  explicit EditorOverview(QQuickItem* parent = nullptr);
  Q_INVOKABLE void setDrawing(const QVariantList& blocks, const QVariantList& selected,
                              double from, double pixelsPerSecond, QColor fill, QColor accent);
 protected:
  QSGNode* updatePaintNode(QSGNode* old, UpdatePaintNodeData*) override;
  void geometryChange(const QRectF& current, const QRectF& previous) override;
 private:
  QVariantList blocks_, selected_;
  double from_ = 0, scale_ = 1;
  QColor fill_, accent_;
};
}  // namespace wam::qt
