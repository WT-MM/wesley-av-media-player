#pragma once

#include "editor/timeline.hpp"

#include <QAbstractListModel>
#include <QVariantList>
#include <QVariantMap>

#include <cstdint>
#include <vector>

namespace wam::qt {

QVariantMap editorClipMap(const editor::Timeline& timeline, const editor::Clip& clip);

// One timeline lane's clips for QML, incrementally: the rows are the clips
// inside the lane's loaded span (setSpan, from the view), each a QVariantMap
// under the single role `modelData` (so a delegate's `modelData` is the
// clip). update() reads the canonical track after an edit and diffs visible clips by
// id against the rows -- a changed clip is one dataChanged, an added or
// removed one is one insert or remove -- so an edit touches the delegates it
// changed instead of rebuilding the lane. Past kOverview clips in the span
// the rows are empty and `blocks` carries [start, duration, ...] grouped by pixel column for
// the lane's overview drawing (clicks on it hit-test the model:
// EditorController::clipAt).
class ClipLaneModel final : public QAbstractListModel {
  Q_OBJECT
  Q_PROPERTY(bool overview READ overview NOTIFY overviewChanged)
  Q_PROPERTY(QVariantList blocks READ blocks NOTIFY overviewChanged)
  Q_PROPERTY(int spanCount READ spanCount NOTIFY overviewChanged)

 public:
  static constexpr int kOverview = 64;
  using MapClip = decltype(&editorClipMap);
  ClipLaneModel(const editor::Timeline& timeline, std::uint32_t id, QObject* parent, MapClip map = editorClipMap)
      : QAbstractListModel(parent), timeline_(timeline), id_(id), map_(map) {}

  [[nodiscard]] int rowCount(const QModelIndex& parent = {}) const override {
    return parent.isValid() ? 0 : int(rows_.size());
  }
  [[nodiscard]] QVariant data(const QModelIndex& index, int role) const override;
  [[nodiscard]] QHash<int, QByteArray> roleNames() const override { return {{Qt::UserRole, "modelData"}}; }

  [[nodiscard]] bool overview() const { return overview_; }
  [[nodiscard]] QVariantList blocks() const { return blocks_; }
  [[nodiscard]] int spanCount() const { return span_count_; }

  void update(std::size_t track);
  Q_INVOKABLE void setSpan(double from, double to, double pixelsPerSecond);
  // The clip ending exactly at `seconds` on this lane (a roll's left side),
  // or 0.
  Q_INVOKABLE int clipEndingAt(double seconds) const;

 signals:
  void overviewChanged();

 private:
  void apply(bool modelChanged);

  const editor::Track* track() const;
  const editor::Timeline& timeline_;
  const std::uint32_t id_;
  const MapClip map_;
  std::size_t track_ = 0;
  double pixels_per_second_ = 1;
  double from_ = 1, to_ = 0;  // empty until the view requests a span
  std::vector<std::pair<std::uint32_t, QVariantMap>> rows_;
  bool overview_ = false;
  QVariantList blocks_;
  int span_count_ = 0;
};

}  // namespace wam::qt
