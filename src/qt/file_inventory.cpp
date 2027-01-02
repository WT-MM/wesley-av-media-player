#include "qt/file_inventory.hpp"

#include "media/matroska_subtitles.hpp"
#include "media/mp4_subtitles.hpp"

#include <utility>

namespace wam::qt {
namespace {

FileTracks readTracks(const std::filesystem::path &file, AudioTrackProbe audio,
                      media::CancellationToken token) {
  FileTracks found;
  const auto add = [&](SubtitleSources::Source source, const std::string &language,
                       const std::string &name) {
    source.filePath = file;
    source.language = QString::fromStdString(language);
    source.label = subtitleTrackLabel(QString::fromStdString(name), source.language,
                                      static_cast<int>(found.text.size()) + 1);
    found.text.push_back(std::move(source));
  };
  // Header-only: EBML header, Info and Tracks, stopping at the first Cluster.
  // This runs on every open and must never become the whole-file walk the
  // demuxer's pre-admission pass was written to avoid; that boundary is pinned
  // by matroska_subtitles_test.
  if (auto matroska = media::matroska::inspectMatroskaSubtitleTracks(file, token); matroska.valid) {
    found.audio = std::move(matroska.audio);
    for (const auto &track : matroska.tracks) {
      SubtitleSources::Source source;
      source.number = track.number;
      source.codec = track.codec;
      source.bitmapCodec = track.bitmapCodec;
      source.format = subtitleFormatName(track.codec, track.bitmapCodec);
      source.defaultFlag = track.defaultFlag;
      source.forcedFlag = track.forcedFlag;
      add(std::move(source), track.language, track.name);
    }
    return found;
  }
  // MP4/MOV timed text (tx3g, "mov_text"). Bounded exactly like the Matroska
  // pass above: it reads the 'moov' box and walks the sample TABLE, never a
  // sample payload, so its cost does not scale with the file.
  for (const auto &track : media::mp4::inspectMp4SubtitleTracks(file).tracks) {
    // A 'clcp' closed-caption TRACK is enumerated by the inspector but is not
    // decodable yet; listing it would put a dead entry in the menu.
    if (track.kind != media::mp4::SubtitleTrackKind::Tx3gText)
      continue;
    SubtitleSources::Source source;
    source.number = track.trackId;
    source.timedText = true;
    source.format = QStringLiteral("Timed Text");
    source.defaultFlag = track.enabled;
    add(std::move(source), track.language, track.name);
  }
  if (audio)
    found.audio = audio(file, token);
  if (found.audio.size() > media::kMaximumAudioTracks)
    found.audio.resize(media::kMaximumAudioTracks);
  return found;
}

} // namespace

void FileInventory::cancel() {
  read_.cancel();
  if (cancel_)
    cancel_->store(true, std::memory_order_relaxed);
  cancel_.reset();
}

void FileInventory::read(const std::optional<std::filesystem::path> &file, AudioTrackProbe audio) {
  cancel();
  tracks_.reset();
  if (!file)
    return;
  cancel_ = std::make_shared<std::atomic<bool>>(false);
  const media::CancellationToken token{cancel_.get(), [](const void *flag) noexcept {
    return static_cast<const std::atomic<bool> *>(flag)->load(std::memory_order_relaxed);
  }};
  read_.start(this, [path = *file, audio, token, keep = cancel_]() -> FileTracks {
    try {
      return readTracks(path, audio, token);
    } catch (...) {
      return {};
    }
  }, [this, path = *file, token](FileTracks found) {
    tracks_ = std::move(found);
    read_.start(this, [path, token, keep = cancel_] {
      // A Matroska walk declines a non-EBML file on its first read.
      auto load = media::matroska::loadMatroskaChapters(path, token);
      if (!load.ok && !token.cancelled())
        load = media::mp4::loadMp4Chapters(path, token);
      return load;
    }, [this](media::chapters::ChapterLoad load) { emit chaptersRead(load); });
    emit tracksRead();
  });
}

} // namespace wam::qt
