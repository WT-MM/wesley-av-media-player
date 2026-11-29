// Property tests for fixed bugs in the Qt application's pure helpers (no
// window, no engine, no event loop). Ledger: docs/bug-properties.md.

#include "media/media_container_routing.hpp"
#include "qt/media_url.hpp"
#if defined(WAM_BUG_PROPERTIES_METRICS)
#include "qt/native_playback_metrics.hpp"
#endif

#include "support/property.hpp"

#include <QDir>
#include <QFileInfo>
#include <QString>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <unistd.h>
#include <iostream>
#include <string>
#include <string_view>

namespace {

using wam::test::Random;
using wam::test::forAll;

// A-08 (B132, 7cd954f; B332, 5f94b39): the launcher did not treat m2t,
// mpegts, rm, rmvb, the playlist suffixes or webm as media, so a missing
// "clip.webm" argument went through QUrl::fromUserInput and opened as a web
// host. Rule: for every extension in the one table the open dialog also
// lists, in any letter case, a bare "<stem>.<ext>" argument that names no
// existing file resolves to the local file of that name, never a URL.
void everyTableExtensionIsALocalPath() {
  forAll("A-08 every media extension argument is a local path", 0xB3140,
         4000, [](Random& random, std::ostream& describe) {
    const auto& row = wam::media::kMediaFileExtensions[
        random.next() % std::size(wam::media::kMediaFileExtensions)];
    std::string extension(row.extension);
    for (char& c : extension) {
      if (random.chance(1, 2) && c >= 'a' && c <= 'z') c = static_cast<char>(c - 32);
    }
    static constexpr std::string_view kStem = "abcxyzKLM019-_. ";
    std::string stem = "wam-missing-";
    const auto length = random.range(1, 12);
    for (std::int64_t i = 0; i < length; ++i) stem += kStem[random.next() % kStem.size()];
    const QString argument = QString::fromStdString(stem + extension);
    describe << '"' << argument.toStdString() << '"';
    if (QFileInfo::exists(argument)) return true;
    const QUrl url = wam::qt::mediaUrlFromArgument(argument);
    describe << " -> " << url.toString().toStdString();
    return url.isLocalFile() &&
           url.toLocalFile() == QFileInfo(argument).absoluteFilePath();
  });
}

#if defined(WAM_BUG_PROPERTIES_METRICS)
// The value a JSONL line states for "name", up to the next ',' or '}'.
std::string field(const std::string& line, const std::string& name) {
  const std::string key = "\"" + name + "\":";
  const auto at = line.find(key);
  if (at == std::string::npos) return "<missing>";
  const auto begin = at + key.size();
  return line.substr(begin, line.find_first_of(",}", begin) - begin);
}

// A-09 (B074, feb69ce; B164 formatter half, c62c4ba): the playback metrics
// line buffer was 640 bytes but the widest playback_sample record is 658, so
// such a sample failed the stream closed; and fallback counters that are not
// measured were reported as 0. Rule: every sample, including all counters at
// u64 max and the widest negative doubles, is written as one complete line;
// and each counter group is a number exactly when its owner measured it, and
// null otherwise (superseded frames on the fallback, late frames when not
// counted, decoder discards when not reported, audio and video groups when
// absent, clock values when there is no clock).
void metricsLinesAreCompleteAndNullWhenUnmeasured() {
  const std::filesystem::path path =
      std::filesystem::temp_directory_path() /
      ("wam-bug-properties-" + std::to_string(getpid()) + "-metrics.jsonl");
  std::filesystem::remove(path);
  setenv("WAM_PLAYBACK_METRICS_PATH", path.c_str(), 1);
  auto& metrics = wam::qt::NativePlaybackMetrics::instance();
  unsetenv("WAM_PLAYBACK_METRICS_PATH");
  if (!metrics.enabled()) {
    expect(false, "A-09 the metrics stream did not open");
    return;
  }
  std::streamoff offset = 0;
  forAll("A-09 metrics lines are complete and null when unmeasured", 0xB3150,
         3000, [&](Random& random, std::ostream& describe) {
    const bool widest = random.chance(1, 3);
    const auto counter = [&] {
      return widest || random.chance(1, 2) ? std::numeric_limits<std::uint64_t>::max()
                                 : random.next() >> random.range(0, 63);
    };
    const auto number = [&] {
      return widest || random.chance(1, 2) ? -1.2345678901234567e+308
             : random.chance(1, 8) ? std::nan("")
                                   : (random.unit() - 0.5) * 1e6;
    };
    wam::qt::NativePlaybackMetricsSample sample;
    sample.sessionEpoch = counter();
    sample.drawnFrames = counter();
    sample.submittedFrames = counter();
    sample.supersededFrames = counter();
    sample.discardedLateFrames = counter();
    sample.audioUnderrunCallbacks = counter();
    sample.audioClockAdvancedUnderruns = counter();
    sample.audioRetiredLateFrames = counter();
    sample.audioCallbacks = counter();
    sample.audioRenderedFrames = counter();
    sample.decoderDiscardedFrames = counter();
    sample.mediaSeconds = number();
    sample.clockRate = number();
    sample.hasVideo = random.chance(3, 4);
    sample.hasAudio = random.chance(3, 4);
    sample.hasClock = random.chance(3, 4);
    sample.paused = random.chance(1, 2);
    sample.fallback = random.chance(1, 2);
    sample.hasLateFrames = random.chance(3, 4);
    sample.hasDecoderDiscards = random.chance(1, 2);
    describe << (widest ? "widest, " : "") << "video " << sample.hasVideo << " audio " << sample.hasAudio
             << " clock " << sample.hasClock << " fallback " << sample.fallback
             << " late " << sample.hasLateFrames << " discards "
             << sample.hasDecoderDiscards;
    if (!metrics.write(sample)) {
      describe << " -> write failed";
      return false;
    }
    std::ifstream in(path);
    in.seekg(offset);
    std::string line;
    const bool read = static_cast<bool>(std::getline(in, line));
    offset = read ? static_cast<std::streamoff>(in.tellg()) : offset;
    if (!read || !line.starts_with("{\"record\":\"playback_sample\"") ||
        !line.ends_with("}")) {
      describe << " -> line '" << line << "'";
      return false;
    }
    const auto u = [](bool present, std::uint64_t value) {
      return present ? std::to_string(value) : std::string("null");
    };
    const auto d = [&](const std::string& name, bool present, double value) {
      const std::string got = field(line, name);
      return present && std::isfinite(value) ? got != "null" && std::stod(got) == value
                                             : got == "null";
    };
    const bool v = sample.hasVideo;
    const bool a = sample.hasAudio;
    const bool ok =
        field(line, "session_epoch") == std::to_string(sample.sessionEpoch) &&
        field(line, "drawn_frames") == u(v, sample.drawnFrames) &&
        field(line, "submitted_frames") == u(v, sample.submittedFrames) &&
        field(line, "superseded_frames") ==
            u(v && !sample.fallback, sample.supersededFrames) &&
        field(line, "discarded_late_frames") ==
            u(v && sample.hasLateFrames, sample.discardedLateFrames) &&
        field(line, "decoder_discarded_frames") ==
            u(sample.hasDecoderDiscards, sample.decoderDiscardedFrames) &&
        field(line, "audio_underrun_callbacks") == u(a, sample.audioUnderrunCallbacks) &&
        field(line, "audio_clock_advanced_underruns") ==
            u(a, sample.audioClockAdvancedUnderruns) &&
        field(line, "audio_retired_late_frames") == u(a, sample.audioRetiredLateFrames) &&
        field(line, "audio_callbacks") == u(a, sample.audioCallbacks) &&
        field(line, "audio_rendered_frames") == u(a, sample.audioRenderedFrames) &&
        d("media_seconds", sample.hasClock, sample.mediaSeconds) &&
        d("clock_rate", sample.hasClock, sample.clockRate) &&
        field(line, "paused") == (sample.paused ? "true" : "false");
    if (!ok) describe << " -> " << line;
    return ok;
  });
  std::filesystem::remove(path);
}
#endif

}  // namespace

int main() {
#if defined(WAM_BUG_PROPERTIES_METRICS)
  metricsLinesAreCompleteAndNullWhenUnmeasured();
#endif
  everyTableExtensionIsALocalPath();
  if (failures != 0) {
    std::cerr << failures << " Qt bug propert(ies) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "Qt bug properties hold\n";
  return EXIT_SUCCESS;
}
