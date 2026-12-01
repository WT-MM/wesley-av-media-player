#include "editor_overview.hpp"

#include <QSGGeometryNode>
#include <QSGVertexColorMaterial>
#include <algorithm>

namespace wam::qt {

EditorOverview::EditorOverview(QQuickItem* parent) : QQuickItem(parent) {
  setFlag(ItemHasContents);
}

void EditorOverview::setDrawing(const QVariantList& blocks, const QVariantList& selected,
                                double from, double pixelsPerSecond, QColor fill, QColor accent) {
  blocks_ = blocks;
  selected_ = selected;
  from_ = from;
  scale_ = pixelsPerSecond;
  fill_ = fill;
  accent_ = accent;
  update();
}

void EditorOverview::geometryChange(const QRectF& current, const QRectF& previous) {
  QQuickItem::geometryChange(current, previous);
  if (current.height() != previous.height()) update();
}

QSGNode* EditorOverview::updatePaintNode(QSGNode* old, UpdatePaintNodeData*) {
  auto* node = static_cast<QSGGeometryNode*>(old);
  if (!node) {
    node = new QSGGeometryNode;
    auto* geometry = new QSGGeometry(QSGGeometry::defaultAttributes_ColoredPoint2D(), 0);
    geometry->setDrawingMode(QSGGeometry::DrawTriangles);
    node->setGeometry(geometry);
    node->setMaterial(new QSGVertexColorMaterial);
    node->setFlag(QSGNode::OwnsGeometry);
    node->setFlag(QSGNode::OwnsMaterial);
  }
  auto* geometry = node->geometry();
  const int vertices = 6 * int(blocks_.size() / 2 + 2 * (selected_.size() / 2));
  if (vertices != geometry->vertexCount()) geometry->allocate(vertices);
  auto* vertex = geometry->vertexDataAsColoredPoint2D();
  auto rect = [&vertex](float x, float right, float y, float bottom, QRgb colour) {
    const auto point = [&vertex, colour](float px, float py) {
      vertex++->set(px, py, qRed(colour), qGreen(colour), qBlue(colour), qAlpha(colour));
    };
    point(x, y); point(right, y); point(x, bottom);
    point(x, bottom); point(right, y); point(right, bottom);
  };
  const auto draw = [&](const QVariantList& spans, bool highlight, QRgb colour) {
    for (qsizetype i = 0; i + 1 < spans.size(); i += 2) {
      const double x = (spans[i].toDouble() - from_) * scale_;
      const double width = std::max(1., spans[i + 1].toDouble() * scale_ - 1.);
      const double mark = highlight ? std::max(3., width) : width;
      const double left = x - (mark - width) / 2;
      rect(left, left + mark, 3, height() - 3, colour);
      if (highlight) rect(left - 2, left + mark + 2, 0, 3, colour);
    }
  };
  draw(blocks_, false, qPremultiply(fill_.rgba()));
  draw(selected_, true, qPremultiply(accent_.rgba()));
  node->markDirty(QSGNode::DirtyGeometry);
  return node;
}
}  // namespace wam::qt
