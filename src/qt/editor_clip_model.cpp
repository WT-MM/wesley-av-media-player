#include "editor_clip_model.hpp"

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace wam::qt {

QVariant ClipLaneModel::data(const QModelIndex& index, int role) const {
  if (role != Qt::UserRole || index.row() < 0 || std::size_t(index.row()) >= rows_.size()) return {};
  return rows_[std::size_t(index.row())].second;
}

const editor::Track* ClipLaneModel::track() const {
  if (track_ >= timeline_.tracks.size() || timeline_.tracks[track_].id != id_) return nullptr;
  return &timeline_.tracks[track_];
}

void ClipLaneModel::update(std::size_t track) {
  track_ = track;
  apply(true);
}

void ClipLaneModel::setSpan(double from, double to, double pixelsPerSecond) {
  if (!std::isfinite(pixelsPerSecond) || pixelsPerSecond <= 0) return;
  if (from == from_ && to == to_ && pixels_per_second_ == pixelsPerSecond) return;
  pixels_per_second_ = pixelsPerSecond;
  from_ = from;
  to_ = to;
  apply(false);
}

int ClipLaneModel::clipEndingAt(double seconds) const {
  const auto* lane = track();
  if (!lane) return 0;
  const auto it = std::lower_bound(lane->clips.begin(), lane->clips.end(), seconds - 1e-6,
      [](const editor::Clip& c, double t) { return editor::toSeconds(c.end()) < t; });
  if (it != lane->clips.end() && std::abs(editor::toSeconds(it->end()) - seconds) < 1e-6)
    return int(it->id);
  return 0;
}

// The span's clips, then the smallest row changes that turn the old rows
// into them: removals and insertions where the id sequence differs (rows
// keep their order by start, so a merge walk finds them), dataChanged where
// only a clip's fields did.
void ClipLaneModel::apply(bool modelChanged) {
  std::vector<std::pair<std::uint32_t, QVariantMap>> next;
  QVariantList blocks;
  int count = 0;
  if (const auto* lane = track(); lane && from_ <= to_) {
    const auto first = std::lower_bound(lane->clips.begin(), lane->clips.end(), from_,
        [](const editor::Clip& c, double t) { return editor::toSeconds(c.end()) < t; });
    const auto last = std::upper_bound(first, lane->clips.end(), to_,
        [](double t, const editor::Clip& c) { return t < editor::toSeconds(c.start); });
    count = int(last - first);
    if (!modelChanged && !overview_ && count == int(rows_.size()) &&
        (count == 0 || rows_.front().first == first->id)) return;
    if (count > kOverview) {
      for (auto it = first; it != last;) {
        const double start = editor::toSeconds(it->start);
        const double column = std::floor((start - from_) * pixels_per_second_);
        const double boundary = from_ + (column + 1) / pixels_per_second_;
        auto next = std::next(it);
        if (next != last && editor::toSeconds(next->start) < boundary)
          next = std::lower_bound(next, last, boundary,
              [](const editor::Clip& c, double t) { return editor::toSeconds(c.start) < t; });
        blocks << start << editor::toSeconds(std::prev(next)->end()) - start;
        it = next;
      }
    } else {
      next.reserve(count);
      for (auto it = first; it != last; ++it)
        next.emplace_back(it->id, map_(timeline_, *it));
    }
  }
  const bool overview = count > kOverview;
  if (span_count_ != count || overview_ != overview || blocks_ != blocks) {
    span_count_ = count;
    overview_ = overview;
    blocks_ = std::move(blocks);
    emit overviewChanged();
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
