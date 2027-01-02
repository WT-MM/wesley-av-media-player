// Closed captions carried in video: H.264/HEVC SEI user_data_registered
// (ATSC A/53 cc_data) found by walking AVCC NAL units, the CEA-608 decoder
// fed the resulting triplets, and the LiveCaptionFeed that glues them to
// presentation time. Byte 0 picks the NAL length size and the 608 channel.
#include "fuzz_support.hpp"

#include "media/cea608_decoder.hpp"
#include "media/h264_caption_sei.hpp"
#include "media/live_caption_feed.hpp"

WAM_FUZZ_TARGET(captions) {
  using namespace wam::media::captions;
  if (size < 1) return 0;
  constexpr std::size_t kLengthSizes[] = {4, 2, 1, 3, 0, 8};
  const std::size_t lengthSize = kLengthSizes[data[0] % 6];
  const auto pieces = wam::fuzz::splitInput({data + 1, size - 1}, 32);

  std::vector<CcTriplet> triplets;
  static_cast<void>(appendCaptionTripletsFromSeiRbsp(wam::fuzz::asText(pieces[0]), &triplets));
  LiveCaptionFeed feed;
  std::int64_t time = 0;
  for (const auto piece : pieces) {
    static_cast<void>(
        appendCaptionTripletsFromAvcc(wam::fuzz::asText(piece), lengthSize, &triplets));
    feed.noteCompressedPicture(time, wam::fuzz::asText(piece), lengthSize);
    feed.notePresentedPicture(time);
    static_cast<void>(feed.textAt(time));
    time += 33'366'667;
  }
  static_cast<void>(feed.sawCaptions());

  // Raw cc_data too, so the 608 state machine does not depend on SEI framing.
  const auto raw = pieces.back();
  for (std::size_t at = 0; at + 2 < raw.size(); at += 3) {
    triplets.push_back({static_cast<CcType>(raw[at] & 3U), (raw[at] & 4U) != 0, raw[at + 1],
                        raw[at + 2]});
  }
  Cea608Decoder decoder(static_cast<Cea608Channel>((data[0] >> 3) & 3U));
  time = 0;
  for (const auto& triplet : triplets) {
    decoder.feed(time += 16'683'333, triplet);
  }
  static_cast<void>(decoder.takeUpdates());
  return 0;
}
