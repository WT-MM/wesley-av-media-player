#include "qt/chapter_list.hpp"

#include "media/matroska_subtitles.hpp"
#include "media/mp4_subtitles.hpp"

#include <QMetaObject>
#include <QVariantMap>

#include <cmath>
#include <mutex>
#include <utility>

namespace wam::qt {

ChapterList::ChapterList(QObject *parent)
    : QObject(parent), owner_(std::make_shared<Owner>()) {
  owner_->object = this;
}

ChapterList::~ChapterList() {
  cancelLoad();
  // A worker still running can no longer reach this object: it posts only
  // while holding the lock and seeing a live owner.
  std::lock_guard lock(owner_->mutex);
  owner_->object = nullptr;
}

// Never waits: a hostile or slow file must not freeze the window that opens
// another file or closes. The worker is detached, told to stop, and its late
// result (if any) is dropped by the generation check.
void ChapterList::cancelLoad() {
  if (cancel_)
    cancel_->store(true, std::memory_order_relaxed);
  cancel_.reset();
}

void ChapterList::reset(const std::optional<std::filesystem::path> &file,
                        std::vector<media::chapters::Chapter> chapters) {
  cancelLoad();
  // Bumped for every reset, so a late result for the previous file cannot
  // land on a window now holding a stream or nothing.
  const std::uint64_t generation = ++generation_;
  file_ = std::move(chapters);
  file_defers_ = false;
  engine_.clear();
  duration_ns_ = 0;
  rebuild();
  if (!file)
    return;
  cancel_ = std::make_shared<std::atomic<bool>>(false);
  const media::CancellationToken token{
      cancel_.get(), [](const void *context) noexcept {
        return static_cast<const std::atomic<bool> *>(context)->load(
            std::memory_order_relaxed);
      }};
  std::thread([owner = owner_, generation, path = *file, token,
               keep = cancel_] {
    // A Matroska walk declines a non-EBML file on its first read.
    media::chapters::ChapterLoad load =
        media::matroska::loadMatroskaChapters(path, token);
    if (!load.ok && !token.cancelled())
      load = media::mp4::loadMp4Chapters(path, token);
    if (token.cancelled())
      return;
    std::lock_guard lock(owner->mutex);
    ChapterList *self = owner->object;
    if (self == nullptr)
      return;
    // Qt drops a posted call whose receiver is destroyed before delivery.
    QMetaObject::invokeMethod(
        self,
        [self, generation, load = std::move(load)]() mutable {
          if (generation != self->generation_)
            return;
          self->file_ = std::move(load.chapters);
          self->file_defers_ = load.deferToEngine;
          self->rebuild();
        },
        Qt::QueuedConnection);
  }).detach();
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
