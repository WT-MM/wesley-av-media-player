// A subtitle file beside the video, as the app attaches it: the naming rule
// (SubtitleSources::sidecarMatch) and then the file itself as a selected
// source, the bounded read and format choice by extension included.
// Input: <media stem> FUZZ <subtitle file name> FUZZ <subtitle bytes>.
#include "fuzz_support.hpp"

#include "qt/subtitle_sources.hpp"

#include <QCoreApplication>

#include <limits>

WAM_FUZZ_TARGET(sidecar_subtitles) {
  using wam::qt::SubtitleSources;
  const auto pieces = wam::fuzz::splitInput({data, size}, 3);
  if (pieces.size() != 3) return 0;
  const std::filesystem::path media(std::string(wam::fuzz::asText(pieces[0])) + ".mkv");
  const std::filesystem::path name{std::string(wam::fuzz::asText(pieces[1]))};
  const bool subtitle = SubtitleSources::isSubtitleFileName(name);
  const int match = SubtitleSources::sidecarMatch(name, media);
  WAM_FUZZ_CHECK(match >= 0 && match <= 2);
  WAM_FUZZ_CHECK(match == 0 || subtitle);
  if (match == 1) WAM_FUZZ_CHECK(SubtitleSources::sameStem(name, media));

  const auto path = wam::fuzz::stage("wam-fuzz-sidecar", pieces[2],
                                     subtitle ? name.extension().string() : std::string());
  static int argc = 0;
  static QCoreApplication app(argc, nullptr);  // delivers a worker's result
  SubtitleSources sources;
  bool failed = false;
  QObject::connect(&sources, &SubtitleSources::loadFailed, [&failed](const QString& reason) {
    WAM_FUZZ_CHECK(!reason.isEmpty());
    failed = true;
  });
  const int id = sources.addFileSource(path, SubtitleSources::Origin::External, {}, 0);
  sources.setActiveId(id);
  sources.beginNativeLoad(id);
  while (sources.loading()) QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents);
  std::error_code ignored;
  std::filesystem::remove(path, ignored);
  const bool loaded = sources.hasCues();
  WAM_FUZZ_CHECK(loaded != failed);
  std::size_t shown = 0;
  for (const double seconds : {0.0, 0.2, 0.6, 5.0, 3600.0, 1.0e7, 1.0e300, -1.0,
                               std::numeric_limits<double>::quiet_NaN(), 0.6, 0.2})
    shown += sources.textAt(seconds).isEmpty() ? 0 : 1;
  if (wam::fuzz::verbose())
    std::fprintf(stderr, "sidecar: match=%d loaded=%d shown=%zu\n", match, loaded, shown);
  return 0;
}
