// Text subtitles: sidecar SRT/ASS/SSA/WebVTT files (drag-and-drop or found
// next to the video), Matroska text Block payloads, tx3g samples and the
// normalization they all share. Byte 0 selects the format.
#include "fuzz_support.hpp"

#include "media/subtitle_text.hpp"
#include "media/tx3g_text.hpp"

namespace {

void checkParsed(wam::media::subtitles::ParsedFile parsed, bool clamp) {
  using namespace wam::media::subtitles;
  finalizeCues(&parsed.cues, clamp);
  for (std::size_t i = 0; i < parsed.cues.size(); ++i) {
    const auto& cue = parsed.cues[i];
    WAM_FUZZ_CHECK(cue.endNanoseconds > cue.startNanoseconds && !cue.text.empty());
    if (i != 0) WAM_FUZZ_CHECK(parsed.cues[i - 1].startNanoseconds <= cue.startNanoseconds);
  }
  if (parsed.cues.empty()) return;
  const std::int64_t probes[] = {INT64_MIN, -1, 0, parsed.cues.front().startNanoseconds,
                                 parsed.cues.back().endNanoseconds - 1, INT64_MAX};
  for (const auto t : probes) {
    for (std::ptrdiff_t hint = -2; hint < 3; ++hint) {
      const auto index = cueIndexAt(parsed.cues, t, hint);
      WAM_FUZZ_CHECK(index >= -1 && index < static_cast<std::ptrdiff_t>(parsed.cues.size()));
      if (index >= 0) WAM_FUZZ_CHECK(parsed.cues[static_cast<std::size_t>(index)].covers(t));
    }
  }
}

}  // namespace

WAM_FUZZ_TARGET(text_subtitles) {
  using namespace wam::media::subtitles;
  if (size < 1) return 0;
  const std::string_view text = wam::fuzz::asText({data + 1, size - 1});
  const bool clamp = (data[0] & 0x80U) != 0;
  switch (data[0] % 6) {
    case 0: checkParsed(parseSubRip(text), clamp); break;
    case 1: checkParsed(parseAss(text), clamp); break;
    case 2: checkParsed(parseWebVtt(text), clamp); break;
    case 3: checkParsed(parseSubtitleFile(text, clamp ? ".srt" : ""), clamp); break;
    case 4: {
      for (const auto codec : {TextCodec::SubRip, TextCodec::Ass, TextCodec::Ssa,
                               TextCodec::WebVtt, TextCodec::Unknown}) {
        static_cast<void>(renderBlockPayload(codec, text));
      }
      static_cast<void>(stripAssOverrideTags(text));
      static_cast<void>(stripSubRipInlineTags(text));
      std::vector<std::size_t> offsets;
      const auto normalized = normalizeCueText(text, &offsets);
      static_cast<void>(normalized);
      break;
    }
    default: {
      Tx3gSample sample;
      if (decodeTx3gSample(text, &sample)) {
        std::size_t previousEnd = 0;
        for (const auto& span : sample.styles) {
          WAM_FUZZ_CHECK(span.startByte >= previousEnd && span.startByte < span.endByte &&
                         span.endByte <= sample.text.size());
          previousEnd = span.endByte;
        }
      }
      break;
    }
  }
  return 0;
}
