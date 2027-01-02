#include "qt/chapter_list.hpp"

#include <QVariantMap>

#include <cmath>
#include <utility>

namespace wam::qt {

void ChapterList::reset() {
  file_.clear();
  file_defers_ = false;
  engine_.clear();
  duration_ns_ = 0;
  rebuild();
}

void ChapterList::setFileChapters(const media::chapters::ChapterLoad &load) {
  file_ = load.chapters;
  file_defers_ = load.deferToEngine;
  rebuild();
}

void ChapterList::setEngineChapters(
    std::vector<media::chapters::Chapter> chapters) {
  engine_ = std::move(chapters);
  rebuild();
}

void ChapterList::setDuration(double seconds) {
  const std::int64_t ns =
      std::isfinite(seconds) && seconds > 0.0 && seconds < 1.0e9
          ? static_cast<std::int64_t>(seconds * 1.0e9)
          : 0;
  if (ns == duration_ns_)
    return;
  duration_ns_ = ns;
  rebuild();
}

void ChapterList::rebuild() {
  std::vector<media::chapters::Chapter> next =
      !file_defers_ && !file_.empty() ? file_ : engine_;
  media::chapters::finalizeChapters(&next, duration_ns_);
  // mpv says in floating point what the file says in whole ticks.
  const auto same = [](const media::chapters::Chapter &a,
                       const media::chapters::Chapter &b) {
    return std::abs(a.startNanoseconds - b.startNanoseconds) <= 1000 && a.title == b.title;
  };
  if (std::equal(next.begin(), next.end(), effective_.begin(), effective_.end(),
                 same))
    return;
  effective_ = std::move(next);
  starts_.clear();
  starts_.reserve(effective_.size());
  for (const auto &chapter : effective_)
    starts_.push_back(static_cast<double>(chapter.startNanoseconds) / 1.0e9);
  emit changed();
}

QString ChapterList::title(int index) const {
  if (index < 0 || index >= count())
    return {};
  return QString::fromStdString(effective_[static_cast<std::size_t>(index)].title);
}

QVariantList ChapterList::toVariantList() const {
  QVariantList list;
  list.reserve(count());
  for (int i = 0; i < count(); ++i) {
    QVariantMap entry;
    entry.insert(QStringLiteral("start"), starts_[static_cast<std::size_t>(i)]);
    entry.insert(QStringLiteral("title"), title(i));
    list.append(entry);
  }
  return list;
}

} // namespace wam::qt
