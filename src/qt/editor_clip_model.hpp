#pragma once

#include <QAbstractListModel>
#include <QVariantList>
#include <QVariantMap>

#include <cstdint>
#include <vector>

namespace wam::qt {

// One timeline lane's clips for QML, incrementally: the rows are the clips
// inside the lane's loaded span (setSpan, from the view), each a QVariantMap
// under the single role `modelData` (so a delegate's `modelData` is the
// clip). update() takes the track's clips after an edit and diffs them by
// id against the rows -- a changed clip is one dataChanged, an added or
// removed one is one insert or remove -- so an edit touches the delegates it
// changed instead of rebuilding the lane. Past kOverview clips in the span
// the rows are empty and `blocks` carries [start, duration, id, ...] for
// the lane's overview drawing (clicks on it hit-test the model:
// EditorController::clipAt).
class ClipLaneModel final : public QAbstractListModel {
  Q_OBJECT
  Q_PROPERTY(bool overview READ overview NOTIFY overviewChanged)
  Q_PROPERTY(QVariantList blocks READ blocks NOTIFY overviewChanged)
  Q_PROPERTY(int spanCount READ spanCount NOTIFY overviewChanged)

 public:
  static constexpr int kOverview = 300;
  using QAbstractListModel::QAbstractListModel;

  [[nodiscard]] int rowCount(const QModelIndex& parent = {}) const override {
    return parent.isValid() ? 0 : int(rows_.size());
  }
  [[nodiscard]] QVariant data(const QModelIndex& index, int role) const override;
  [[nodiscard]] QHash<int, QByteArray> roleNames() const override { return {{Qt::UserRole, "modelData"}}; }

  [[nodiscard]] bool overview() const { return overview_; }
  [[nodiscard]] QVariantList blocks() const { return blocks_; }
  [[nodiscard]] int spanCount() const { return span_count_; }

  // The track's clips (the controller's maps, sorted by start).
  void update(const QVariantList& clips);
  Q_INVOKABLE void setSpan(double from, double to);
  // The clip ending exactly at `seconds` on this lane (a roll's left side),
  // or 0.
  Q_INVOKABLE int clipEndingAt(double seconds) const;

 signals:
  void overviewChanged();

 private:
  void apply();

  QVariantList all_;
  double from_ = 0, to_ = 0;
  std::vector<std::pair<std::uint32_t, QVariantMap>> rows_;
  bool overview_ = false;
  QVariantList blocks_;
  int span_count_ = 0;
};

}  // namespace wam::qt
