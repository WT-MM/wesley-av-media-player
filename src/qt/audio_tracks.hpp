#pragma once

#include "media/audio_track_info.hpp"
#include "media/byte_source.hpp"

#include <QString>
#include <QStringList>

#include <filesystem>
#include <vector>

namespace wam::qt {

using media::AudioTrackInfo;

// Reads the audio tracks of a local file that is not Matroska, off the GUI
// thread. Bounded and cancellable; empty when the file is not one the readers
// know.
using AudioTrackProbe = std::vector<AudioTrackInfo> (*)(
    const std::filesystem::path &, media::CancellationToken);

// The native route's AudioTrackProbe (src/qt/macos/audio_track_probe.mm,
// native builds only).
[[nodiscard]] std::vector<AudioTrackInfo>
probeNativeAudioTracks(const std::filesystem::path &, media::CancellationToken);

// "AAC", "AC-3", "Opus"... from any reader's codec text; empty when unknown.
[[nodiscard]] QString audioCodecName(const QString &codec);
// Lower ranks are better. ISO 639-1 and both ISO 639-2 spellings match
// regional UI locales (for example, fre and fr-CA).
int trackLanguageRank(const QString &language, const QStringList &uiLanguages);
// The caption language a tag names, as a kCaptionLanguages code: "es" for
// "spa", "es" or "es-MX". Empty when the captioner does not know it.
[[nodiscard]] QString captionLanguageFromTag(const QString &tag);
// The menu label: "Track 2: Commentary (English) — AC-3 5.1". Language is
// an ISO 639 code ("eng", "fr", "und"); every part but the number is
// optional. Text is sanitized (control characters dropped, capped).
[[nodiscard]] QString audioTrackLabel(int ordinal, const QString &language,
                                      const QString &title, const QString &codec,
                                      unsigned channels);

} // namespace wam::qt
