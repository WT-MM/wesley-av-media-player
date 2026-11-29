#include "editor_clip_model.hpp"

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace wam::qt {

QVariant ClipLaneModel::data(const QModelIndex& index, int role) const {
  if (role != Qt::UserRole || index.row() < 0 || std::size_t(index.row()) >= rows_.size()) return {};
  return rows_[std::size_t(index.row())].second;
}

void ClipLaneModel::update(const QVariantList& clips) {
  all_ = clips;
  apply();
}

void ClipLaneModel::setSpan(double from, double to) {
  if (from == from_ && to == to_) return;
  from_ = from;
  to_ = to;
  apply();
}

int ClipLaneModel::clipEndingAt(double seconds) const {
  for (const QVariant& v : all_) {
    const QVariantMap c = v.toMap();
    if (std::abs(c.value(QStringLiteral("start")).toDouble() + c.value(QStringLiteral("duration")).toDouble() - seconds) < 1e-6)
      return c.value(QStringLiteral("id")).toInt();
  }
  return 0;
}

// The span's clips, then the smallest row changes that turn the old rows
// into them: removals and insertions where the id sequence differs (rows
// keep their order by start, so a merge walk finds them), dataChanged where
// only a clip's fields did.
void ClipLaneModel::apply() {
  std::vector<std::pair<std::uint32_t, QVariantMap>> next;
  QVariantList blocks;
  for (const QVariant& v : all_) {
    const QVariantMap c = v.toMap();
    const double start = c.value(QStringLiteral("start")).toDouble();
    const double duration = c.value(QStringLiteral("duration")).toDouble();
    if (start + duration < from_ || start > to_) continue;
    next.emplace_back(std::uint32_t(c.value(QStringLiteral("id")).toUInt()), c);
    blocks << start << duration << next.back().first;
  }
  const bool overview = next.size() > std::size_t(kOverview);
  span_count_ = int(next.size());
  if (overview) next.clear();
  if (overview != overview_ || overview) {
    overview_ = overview;
    blocks_ = overview ? blocks : QVariantList{};
    emit overviewChanged();
  } else if (span_count_ != int(rows_.size())) {
    emit overviewChanged();  // spanCount
  }

  std::unordered_map<std::uint32_t, std::size_t> wanted;
  for (std::size_t i = 0; i < next.size(); ++i) wanted.emplace(next[i].first, i);
  // Removals: rows whose clip left the span (or the track), last first.
  for (std::size_t i = rows_.size(); i-- > 0;)
    if (!wanted.count(rows_[i].first)) {
      beginRemoveRows({}, int(i), int(i));
      rows_.erase(rows_.begin() + std::ptrdiff_t(i));
      endRemoveRows();
    }
  // Insertions and in-place changes, walking the wanted order.
  for (std::size_t i = 0; i < next.size(); ++i) {
    if (i < rows_.size() && rows_[i].first == next[i].first) {
      if (rows_[i].second != next[i].second) {
        rows_[i].second = next[i].second;
        emit dataChanged(index(int(i)), index(int(i)));
      }
      continue;
    }
    const auto at = std::find_if(rows_.begin() + std::ptrdiff_t(i), rows_.end(),
                                 [&](const auto& r) { return r.first == next[i].first; });
    if (at == rows_.end()) {
      beginInsertRows({}, int(i), int(i));
      rows_.insert(rows_.begin() + std::ptrdiff_t(i), next[i]);
      endInsertRows();
    } else {
      // A clip that moved past others: move its row (keeps its delegate).
      const int from = int(at - rows_.begin());
      beginMoveRows({}, from, from, {}, int(i));
      auto row = std::move(*at);
      rows_.erase(at);
      rows_.insert(rows_.begin() + std::ptrdiff_t(i), std::move(row));
      endMoveRows();
      if (rows_[i].second != next[i].second) {
        rows_[i].second = next[i].second;
        emit dataChanged(index(int(i)), index(int(i)));
      }
    }
  }
}

}  // namespace wam::qt
