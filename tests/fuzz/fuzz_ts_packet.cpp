// MPEG-TS leaf parsers, fed directly so mutation reaches them without first
// having to build a valid transport stream: TS packet headers and adaptation
// fields, PSI section assembly and PAT/PMT parsing, PES headers, the Annex B
// NAL walker and AVCC conversion, access-unit scans, HEVC SPS facts, MPEG-2
// sequence headers, ADTS and LOAS/LATM.
#include "fuzz_support.hpp"

#include "media/mpegts_packet.hpp"

#include <algorithm>

WAM_FUZZ_TARGET(ts_packet) {
  using namespace wam::media;
  using namespace wam::media::mpegts;
  const auto span = wam::fuzz::asBytes({data, size});

  for (std::size_t at = 0; at + kTsPacketBytes <= span.size(); at += kTsPacketBytes) {
    TsPacketHeader header;
    if (decodeTsPacket(span.subspan(at, kTsPacketBytes), header) == TsPacketStatus::Ok) {
      WAM_FUZZ_CHECK(static_cast<std::size_t>(header.payloadOffset) + header.payloadSize <=
                     kTsPacketBytes);
    }
  }

  // Section assembly in 184-byte payload slices, a unit start on the first.
  SectionAssembler assembler;
  for (std::size_t at = 0; at < span.size(); at += 184) {
    const auto slice = span.subspan(at, std::min<std::size_t>(184, span.size() - at));
    if (assembler.feed(slice, at == 0) == SectionStatus::Ready) {
      const auto section = assembler.section();
      ProgramAssociationTable pat;
      static_cast<void>(parseProgramAssociationSection(section, assembler.header(), pat));
      WAM_FUZZ_CHECK(pat.programCount <= pat.programs.size());
      ProgramMapTable pmt;
      if (parseProgramMapSection(section, assembler.header(), pmt)) {
        WAM_FUZZ_CHECK(pmt.streamCount <= pmt.streams.size());
        static_cast<void>(gradeProgram(pmt));
      }
    }
  }

  PesHeader pes;
  if (decodePesHeader(span, pes) == PesStatus::Ok) {
    WAM_FUZZ_CHECK(pes.headerBytes >= 6 && pes.headerBytes <= span.size());
  }

  for (const auto codec : {MediaCodec::H264, MediaCodec::Hevc}) {
    AnnexBNal nal;
    std::uint32_t from = 0;
    std::size_t nals = 0;
    while (nextAnnexBNal(span, from, codec, nal)) {
      WAM_FUZZ_CHECK(nal.offset >= from && nal.offset <= span.size());
      WAM_FUZZ_CHECK(nal.size <= span.size() - nal.offset);
      WAM_FUZZ_CHECK(nal.offset + nal.size > from);
      from = nal.offset + nal.size;
      WAM_FUZZ_CHECK(++nals <= span.size());
    }
    const auto scan = scanAccessUnit(span, codec);
    WAM_FUZZ_CHECK(static_cast<std::size_t>(scan.parameterSetOffset) + scan.parameterSetSize <=
                   span.size());
    const std::size_t avccSize = annexBToAvccSize(span, codec);
    std::vector<std::byte> converted(avccSize + 8, std::byte{0xCD});
    const std::size_t written =
        annexBToAvcc(span, std::span<std::byte>(converted.data(), avccSize), codec);
    WAM_FUZZ_CHECK(written == 0 || written == avccSize);
    WAM_FUZZ_CHECK(converted[avccSize] == std::byte{0xCD});
  }
  static_cast<void>(scanAccessUnit(span, MediaCodec::Mpeg2Video));
  HevcSpsFacts facts;
  static_cast<void>(parseHevcSpsFacts(span, facts));
  static_cast<void>(parseMpeg2SequenceHeader(span));

  AdtsHeader adts;
  static_cast<void>(parseAdtsHeader(span, adts));

  // A LOAS stream: each frame may lean on the config the previous one proved.
  LatmStreamMuxConfig established{};
  bool haveConfig = false;
  for (std::size_t at = 0; at < span.size();) {
    LatmFrame frame;
    if (parseLatmFrame(span.subspan(at), haveConfig ? &established : nullptr, frame) !=
        LatmStatus::Ok) {
      break;
    }
    WAM_FUZZ_CHECK(frame.frameBytes >= 3 && frame.frameBytes <= span.size() - at);
    std::vector<std::byte> payload(frame.payloadBytes);
    static_cast<void>(latmCopyPayload(span.subspan(at, frame.frameBytes), frame, payload));
    established = frame.config;
    haveConfig = true;
    at += frame.frameBytes;
  }

  MpegTsFraming framing;
  static_cast<void>(detectMpegTsFraming(span, span.size(), framing));
  return 0;
}
