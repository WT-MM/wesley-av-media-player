// The track lists the menus show, read beside playback on every open: the
// container sniff and the MP4 top-level box walk that picks the backend, the
// MPEG-TS audio reader (PAT/PMT, languages, channel counts), Matroska's head,
// and the MP4 timed-text inventory. A listed MPEG-TS or Matroska track is
// then opened as the user's choice (preferredAudio), and its menu label built.
// AVFoundation's and libavformat's own readers are not driven.
#include "fuzz_support.hpp"

#include "media/matroska_demuxer.hpp"
#include "media/matroska_subtitles.hpp"
#include "media/mp4_subtitles.hpp"
#include "media/mpegts_demuxer.hpp"
#include "platform/macos/software_vp8_decoder.hpp"
#include "platform/macos/software_wmv3_decoder.hpp"
#include "qt/macos/audio_track_probe.mm"  // the readers are file-local

// Linked for avfoundation_media_support.mm only; no decoder is asked for.
namespace wam::macos {
bool SoftwareVp8Decoder::available() noexcept { return false; }
bool SoftwareWmv3Decoder::available() noexcept { return false; }
}  // namespace wam::macos

namespace {

void checkAudio(const std::vector<wam::qt::AudioTrackInfo>& tracks) {
  WAM_FUZZ_CHECK(tracks.size() <= wam::media::kMaximumAudioTracks);
  int ordinal = 0;
  for (const auto& track : tracks) {
    WAM_FUZZ_CHECK(track.number != 0);
    const QString label = wam::qt::audioTrackLabel(
        ordinal++, QString::fromStdString(track.language), QString::fromStdString(track.title),
        QString::fromStdString(track.codec), track.channels);
    for (const QChar c : label) WAM_FUZZ_CHECK(c.unicode() >= 0x20 && c.unicode() != 0x7F);
    if (wam::fuzz::verbose())
      std::fprintf(stderr, "audio %llu: %s\n", static_cast<unsigned long long>(track.number),
                   label.toUtf8().constData());
  }
}

template <typename Prepare>
void choose(const std::vector<wam::qt::AudioTrackInfo>& tracks, Prepare prepare) {
  for (std::size_t i = 0; i < std::min<std::size_t>(tracks.size(), 2); ++i) {
    wam::media::MediaSourceOpenOptions options{};
    options.selection.requireVideo = false;
    options.selection.preferredAudio = tracks[i].number;
    const auto outcome = prepare(options);
    if (wam::fuzz::verbose())
      std::fprintf(stderr, "choose %llu: %s\n", static_cast<unsigned long long>(tracks[i].number),
                   outcome.message.c_str());
  }
}

}  // namespace

WAM_FUZZ_TARGET(track_inventory) {
  using namespace wam::media;
  const auto path = wam::fuzz::stage("wam-fuzz-inventory", {data, size});
  const auto kind = wam::qt::backendFor(path, {});
  const auto reader = std::make_shared<wam::fuzz::MemoryReader>(std::span(data, size));
  if (kind == MediaSourceBackendKind::Matroska || kind == MediaSourceBackendKind::MpegTs) {
    const auto tracks = kind == MediaSourceBackendKind::Matroska
                            ? matroska::inspectMatroskaSubtitleTracks(path).audio
                            : wam::qt::probeNativeAudioTracks(path, {});
    checkAudio(tracks);
    if (kind == MediaSourceBackendKind::MpegTs)
      choose(tracks, [&](const auto& options) { return mpegts::prepareMpegTs(reader, "fuzz.ts", options); });
    else
      choose(tracks, [&](const auto& options) {
        return matroska::prepareMatroska(reader, "fuzz.mkv", options);
      });
  }
  const auto text = mp4::inspectMp4SubtitleTracks(path);
  for (const auto& track : text.tracks) {
    WAM_FUZZ_CHECK(track.trackId != 0 && track.kind != mp4::SubtitleTrackKind::Unknown);
    WAM_FUZZ_CHECK(track.language.empty() || track.language.size() == 3);
  }
  std::error_code ignored;
  std::filesystem::remove(path, ignored);
  return 0;
}
