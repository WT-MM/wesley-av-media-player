#include "qt/chapter_list.hpp"

#include "media/matroska_subtitles.hpp"
#include "media/mp4_subtitles.hpp"

#include <QMetaObject>
#include <QVariantMap>

#include <cmath>
#include <utility>

namespace wam::qt {

ChapterList::ChapterList(QObject *parent) : QObject(parent) {}

ChapterList::~ChapterList() { cancelLoad(); }

void ChapterList::cancelLoad() {
  if (cancel_)
    cancel_->store(true, std::memory_order_relaxed);
  if (worker_.joinable())
    worker_.join();
  cancel_.reset();
}

void ChapterList::reset(const std::optional<std::filesystem::path> &file) {
  cancelLoad();
  file_.clear();
  file_defers_ = false;
  engine_.clear();
  duration_ns_ = 0;
  rebuild();
  if (!file)
    return;
  const std::uint64_t generation = ++generation_;
  cancel_ = std::make_shared<std::atomic<bool>>(false);
  const media::CancellationToken token{
      cancel_.get(), [](const void *context) noexcept {
        return static_cast<const std::atomic<bool> *>(context)->load(
            std::memory_order_relaxed);
      }};
  // `this` outlives the worker: cancelLoad() joins it before any reset and in
  // the destructor, so a queued delivery can never reach a dead object.
  worker_ = std::thread([this, generation, path = *file, token,
                         keep = cancel_] {
    // A Matroska walk declines a non-EBML file on its first read.
    media::chapters::ChapterLoad load =
        media::matroska::loadMatroskaChapters(path, token);
    if (!load.ok && !token.cancelled())
      load = media::mp4::loadMp4Chapters(path, token);
    if (token.cancelled())
      return;
    QMetaObject::invokeMethod(
        this,
        [this, generation, load = std::move(load)]() mutable {
          if (generation != generation_)
            return;
          file_ = std::move(load.chapters);
          file_defers_ = load.deferToEngine;
          rebuild();
        },
        Qt::QueuedConnection);
  });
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
  const auto same = [](const media::chapters::Chapter &a,
                       const media::chapters::Chapter &b) {
    return a.startNanoseconds == b.startNanoseconds && a.title == b.title;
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
