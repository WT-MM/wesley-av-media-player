#include "media/matroska_ebml.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#if defined(_WIN32)
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#endif
#include <utility>
#include <vector>

#include "support/expect.hpp"
#include "support/ebml_builder.hpp"

namespace {

using namespace wam::media::matroska;
using wam::media::ByteRange;
using wam::media::FrameRange;
using wam::media::SeekableByteReader;

static_assert(!std::is_default_constructible_v<SegmentChild>);
static_assert(std::is_copy_constructible_v<SegmentChild>);
static_assert(!std::is_copy_assignable_v<SegmentChild>);
static_assert(!std::is_copy_constructible_v<SegmentChildCursor>);
static_assert(std::is_nothrow_move_constructible_v<SegmentChildCursor>);

Bytes unknownElement(std::uint32_t id, const Bytes& payload) {
  Bytes result;
  appendId(result, id);
  result.push_back(std::byte{0xFF});
  append(result, payload);
  return result;
}

Bytes info(bool duplicateScale = false) {
  Bytes payload;
  append(payload, uintElement(0x2AD7B1, 1'000'000));
  if (duplicateScale) {
    append(payload, uintElement(0x2AD7B1, 2'000'000));
  }
  append(payload, doubleElement(0x4489, 120.5));
  return element(0x1549A966, payload);
}

Bytes videoTrack(bool duplicateNumber = false,
                 std::size_t codecPrivateBytes = 4,
                 std::optional<bool> lacingAllowed = std::nullopt,
                 std::uint64_t number = 1, std::uint64_t uid = 99,
                 std::optional<std::int64_t> trackOffset = std::nullopt) {
  Bytes videoPayload;
  append(videoPayload, uintElement(0xB0, 64));
  append(videoPayload, uintElement(0xBA, 36));
  append(videoPayload, uintElement(0x9A, 2));
  Bytes colourPayload;
  append(colourPayload, uintElement(0x55B1, 1));
  append(colourPayload, uintElement(0x55BA, 1));
  append(colourPayload, uintElement(0x55BB, 1));
  append(videoPayload, element(0x55B0, colourPayload));

  Bytes payload;
  append(payload, uintElement(0xD7, number));
  if (duplicateNumber) {
    append(payload, uintElement(0xD7, 2));
  }
  append(payload, uintElement(0x73C5, uid));
  append(payload, uintElement(0x83, 1));
  append(payload, asciiElement(0x86, "V_MPEGH/ISO/HEVC"));
  append(payload, asciiElement(0x22B59C, "eng"));
  if (lacingAllowed) {
    append(payload, uintElement(0x9C, *lacingAllowed ? 1 : 0));
  }
  if (trackOffset) {
    append(payload, signedElement(0x537F, *trackOffset));
  }
  append(payload, element(0x63A2, Bytes(codecPrivateBytes, std::byte{0x01})));
  append(payload, element(0xE0, videoPayload));
  return element(0xAE, payload);
}

Bytes tracks(bool duplicateNumber = false,
             std::size_t codecPrivateBytes = 4,
             std::optional<bool> lacingAllowed = std::nullopt) {
  return element(0x1654AE6B,
                 videoTrack(duplicateNumber, codecPrivateBytes,
                            lacingAllowed));
}

Bytes blockPayload(std::uint8_t flags, const Bytes& laceAndFrames,
                   std::int16_t timestamp = 0,
                   std::uint8_t trackNumber = 1) {
  Bytes payload{static_cast<std::byte>(0x80U | trackNumber),
                static_cast<std::byte>((static_cast<std::uint16_t>(timestamp) >>
                                        8U) &
                                       0xFFU),
                static_cast<std::byte>(static_cast<std::uint16_t>(timestamp) &
                                       0xFFU),
                static_cast<std::byte>(flags)};
  append(payload, laceAndFrames);
  return payload;
}

Bytes simpleBlock(std::uint8_t flags, const Bytes& laceAndFrames,
                  std::int16_t timestamp = 0) {
  return element(0xA3, blockPayload(flags, laceAndFrames, timestamp));
}

Bytes cues(std::uint64_t clusterPosition,
           std::uint64_t simpleRelativePosition,
           std::optional<std::uint64_t> codecStatePosition = std::nullopt) {
  Bytes trackPosition;
  append(trackPosition, uintElement(0xF7, 1));
  append(trackPosition, uintElement(0xF1, clusterPosition));
  append(trackPosition, uintElement(0xF0, simpleRelativePosition));
  append(trackPosition, uintElement(0x5378, 1));
  if (codecStatePosition) {
    append(trackPosition, uintElement(0xEA, *codecStatePosition));
  }
  Bytes point;
  append(point, element(0xB7, trackPosition));  // Exercise CueTime-last order.
  append(point, uintElement(0xB3, 7));
  return element(0x1C53BB6B, element(0xBB, point));
}

Bytes document(Bytes segmentPayload, bool unknownSegment = false) {
  Bytes result = ebmlHeader();
  append(result, unknownSegment ? unknownElement(0x18538067, segmentPayload)
                                : element(0x18538067, segmentPayload));
  return result;
}

class MemoryReader final : public SeekableByteReader {
 public:
  explicit MemoryReader(Bytes bytes) : bytes_(std::move(bytes)) {}

  [[nodiscard]] std::uint64_t size() const noexcept override {
    return bytes_.size();
  }

  [[nodiscard]] bool
  readAt(std::uint64_t offset,
         std::span<std::byte> destination) noexcept override {
    ++reads;
    maximumRead = std::max(maximumRead, destination.size());
    totalRead += destination.size();
    readOffsets.push_back(offset);
    readSizes.push_back(destination.size());
    if (offset > bytes_.size() || destination.size() > bytes_.size() - offset) {
      return false;
    }
    std::copy_n(bytes_.begin() + static_cast<std::ptrdiff_t>(offset),
                destination.size(), destination.begin());
    if (cancelAfterRead != nullptr) {
      cancelAfterRead->store(true, std::memory_order_release);
    }
    return true;
  }

  Bytes bytes_;
  std::size_t reads{0};
  std::size_t maximumRead{0};
  std::size_t totalRead{0};
  std::vector<std::uint64_t> readOffsets;
  std::vector<std::size_t> readSizes;
  std::atomic<bool>* cancelAfterRead{nullptr};
};

class WindowReader final : public SeekableByteReader {
 public:
  WindowReader(std::uint64_t size, std::uint64_t base, Bytes bytes)
      : size_(size), base_(base), bytes_(std::move(bytes)) {}

  [[nodiscard]] std::uint64_t size() const noexcept override { return size_; }
  [[nodiscard]] bool
  readAt(std::uint64_t offset,
         std::span<std::byte> destination) noexcept override {
    if (offset < base_ || offset - base_ > bytes_.size() ||
        destination.size() > bytes_.size() - (offset - base_)) {
      return false;
    }
    std::copy_n(bytes_.begin() +
                    static_cast<std::ptrdiff_t>(offset - base_),
                destination.size(), destination.begin());
    return true;
  }

 private:
  std::uint64_t size_{0};
  std::uint64_t base_{0};
  Bytes bytes_;
};

bool atomicCancellation(const void* context) noexcept {
  return static_cast<const std::atomic<bool>*>(context)->load(
      std::memory_order_acquire);
}

class RecordingVisitor final : public Visitor {
 public:
  VisitorAction onEbmlHeader(const EbmlHeader& header) noexcept override {
    ++headers;
    ebml = header;
    return nextAction;
  }
  VisitorAction onSegment(const SegmentInfo& value) noexcept override {
    ++segments;
    segment = value;
    segmentValues.push_back(value);
    return nextAction;
  }
  VisitorAction onSeekEntry(const SeekEntry& value) noexcept override {
    seeks.push_back(value);
    return nextAction;
  }
  VisitorAction onInfo(const Info& value) noexcept override {
    ++infos;
    parsedInfo = value;
    return nextAction;
  }
  VisitorAction onTrackEntry(const TrackEntry& value) noexcept override {
    ++tracks;
    track = value;
    return nextAction;
  }
  VisitorAction onCluster(const Cluster& value) noexcept override {
    ++clusters;
    cluster = value;
    return nextAction;
  }
  VisitorAction
  onCueTrackPosition(const CueTrackPosition& value) noexcept override {
    cuePositions.push_back(value);
    return nextAction;
  }
  VisitorAction onChapterFeatures(
      const ChapterFeatures& value) noexcept override {
    chapters = value;
    return nextAction;
  }
  VisitorAction onDocumentSummary(
      const DocumentSummary& value) noexcept override {
    summary = value;
    return nextAction;
  }

  VisitorAction nextAction{VisitorAction::Continue};
  int headers{0};
  int segments{0};
  int infos{0};
  int tracks{0};
  int clusters{0};
  EbmlHeader ebml;
  SegmentInfo segment;
  Info parsedInfo;
  TrackEntry track;
  Cluster cluster;
  ChapterFeatures chapters;
  DocumentSummary summary;
  std::vector<SeekEntry> seeks;
  std::vector<SegmentInfo> segmentValues;
  std::vector<CueTrackPosition> cuePositions;
};

class CancelOnHeaderVisitor final : public Visitor {
 public:
  explicit CancelOnHeaderVisitor(std::atomic<bool>& cancelled) noexcept
      : cancelled_(cancelled) {}
  VisitorAction onEbmlHeader(const EbmlHeader&) noexcept override {
    cancelled_.store(true, std::memory_order_release);
    return VisitorAction::Continue;
  }

 private:
  std::atomic<bool>& cancelled_;
};

void testVints() {
  const std::array validId{std::byte{0x1A}, std::byte{0x45},
                           std::byte{0xDF}, std::byte{0xA3}};
  const auto id = decodeVint(validId, VintKind::ElementId);
  expect(id.status == VintStatus::Ready && id.vint.value == 0x1A45DFA3 &&
             id.vint.width == 4,
         "four-byte EBML ID decodes exactly");
  const std::array legalMatroska80{std::byte{0x80}};
  expect(decodeVint(legalMatroska80, VintKind::ElementId).status ==
             VintStatus::Ready,
         "Matroska's one-byte 0x80 ID exception is accepted");
  const std::array invalidZero{std::byte{0x00}};
  expect(decodeVint(invalidZero, VintKind::ElementSize).status ==
             VintStatus::Invalid,
         "zero lead byte is not a VINT");
  const std::array shortInput{std::byte{0x40}};
  expect(decodeVint(shortInput, VintKind::ElementSize).status ==
             VintStatus::NeedMoreBytes,
         "truncated multi-byte VINT requests more bytes");
  const std::array unknown{std::byte{0xFF}};
  const auto unknownSize = decodeVint(unknown, VintKind::ElementSize);
  expect(unknownSize.status == VintStatus::Ready && unknownSize.vint.unknown,
         "all-one size VINT is explicitly unknown");
  const std::array overlongId{std::byte{0x40}, std::byte{0x01}};
  expect(decodeVint(overlongId, VintKind::ElementId).status ==
             VintStatus::Invalid,
         "non-shortest element ID is rejected");
}

Bytes completeDocument(bool unknownCluster = false) {
  Bytes segment;
  const auto infoBytes = info();
  const auto trackBytes = tracks();
  append(segment, infoBytes);
  append(segment, trackBytes);
  const auto timestamp = uintElement(0xE7, 7);
  const auto simple =
      simpleBlock(0x80, Bytes{std::byte{1}, std::byte{2}, std::byte{3}}, 2);
  Bytes clusterPayload = timestamp;
  append(clusterPayload, simple);
  Bytes group;
  append(group, signedElement(0xFB, -1));
  append(group, element(0xA4, Bytes{std::byte{9}}));
  append(group, element(0x75A1, {}));
  append(group, uintElement(0x9B, 10));
  append(group,
         element(0xA1, blockPayload(0, Bytes{std::byte{4}, std::byte{5}}, 4)));
  append(clusterPayload, element(0xA0, group));
  const auto cluster = unknownCluster
                           ? unknownElement(0x1F43B675, clusterPayload)
                           : element(0x1F43B675, clusterPayload);
  const auto clusterPosition = segment.size();
  append(segment, cluster);
  append(segment, cues(clusterPosition, timestamp.size()));
  return document(segment);
}

void testFullStructure() {
  MemoryReader reader(completeDocument());
  RecordingVisitor visitor;
  const auto result = parseDocument(reader, visitor);
  expect(result.status == ParseStatus::Complete && result.documents == 1 &&
             result.segments == 1,
         "complete structural Matroska document parses");
  expect(visitor.headers == 1 && visitor.segments == 1 && visitor.infos == 1 &&
             visitor.tracks == 1 && visitor.clusters == 1,
         "visitor receives header, metadata and cluster");
  expect(visitor.track.number == 1 && visitor.track.video &&
             visitor.track.codecPrivate &&
             std::string(visitor.track.codecId.view().begin(),
                         visitor.track.codecId.view().end()) ==
                 "V_MPEGH/ISO/HEVC",
         "track callback preserves HEVC identity and bounded private range");
  BlockWalk walk(reader, {}, std::array{TrackConstraint{1}});
  WalkEvent block;
  std::array<FrameRange, kMaximumLaceFrames> frames;
  expect(walk.enterCluster(visitor.cluster.data) == WalkOk &&
             walk.next(block, frames) == WalkOk &&
             visitor.cuePositions.size() == 1 &&
             visitor.cuePositions[0].absoluteBlockOffset == block.offset,
         "cue relative position is resolved only when explicitly present");
  expect(visitor.summary.documentCount == 1 &&
             !visitor.summary.trailingDocumentsPresent,
         "single-document summary is explicit");
  expect(reader.maximumRead <= ParseOptions::kHardMaximumReadBytes,
         "all structural reads stay under 64 KiB");

  MemoryReader byteReader(completeDocument());
  RecordingVisitor byteVisitor;
  ParseOptions byteOptions;
  byteOptions.maximumReadBytes = 1;
  byteOptions.visitCues = false;  // Proving one is for the walk.
  expect(parseDocument(byteReader, byteVisitor, byteOptions).status ==
                 ParseStatus::Complete &&
             byteReader.maximumRead == 1 && byteVisitor.clusters == 1,
         "exact structural reads honor a caller one-byte read ceiling");
}

void testSeekHead() {
  Bytes seekPayload;
  append(seekPayload, element(0x53AB,
                              Bytes{std::byte{0x15}, std::byte{0x49},
                                    std::byte{0xA9}, std::byte{0x66}}));
  append(seekPayload, uintElement(0x53AC, 80));
  Bytes segment = element(0x114D9B74, element(0x4DBB, seekPayload));
  append(segment, element(0xEC, Bytes(80 - segment.size() - 2)));
  const auto target = info();
  append(segment, target);
  MemoryReader reader(document(segment));
  RecordingVisitor visitor;
  const auto result = parseDocument(reader, visitor);
  const auto at = visitor.segment.data.offset + 80;
  expect(result.status == ParseStatus::Complete && visitor.seeks.size() == 1 &&
             visitor.seeks[0].targetId == 0x1549A966 &&
             visitor.seeks[0].absoluteTargetOffset == at &&
             visitor.seeks[0].targetEncoded == ByteRange{at, target.size()},
         "SeekHead parsing exposes a checked cold-open jump");
}

void testUnknownSizesAndDocuments() {
  MemoryReader clusterReader(completeDocument(true));
  RecordingVisitor clusterVisitor;
  const auto clusterResult = parseDocument(clusterReader, clusterVisitor);
  expect(clusterResult.status == ParseStatus::Complete &&
             clusterVisitor.cluster.unknownSize &&
             clusterVisitor.cuePositions.size() == 1,
         "unknown Cluster terminates at a schema-valid top-level sibling");

  Bytes firstPayload = info();
  Bytes bytes = document(firstPayload, true);
  append(bytes, document(info()));
  MemoryReader documents(std::move(bytes));
  RecordingVisitor visitor;
  const auto result = parseDocument(documents, visitor);
  expect(result.status == ParseStatus::Complete && result.documents == 2 &&
             result.segments == 2 && visitor.summary.trailingDocumentsPresent,
         "unknown Segment ends at the next EBML document and surfaces it");
  expect(visitor.segmentValues.size() == 2 &&
             visitor.segmentValues[0].unknownSize &&
             visitor.segmentValues[0].encoded.offset +
                     visitor.segmentValues[0].encoded.size ==
                 visitor.segmentValues[1].encoded.offset -
                     ebmlHeader().size(),
         "unknown Segment callback publishes its schema-derived end, not EOF");

  Bytes badSegment;
  append(badSegment, unknownElement(0x1549A966,
                                    uintElement(0x2AD7B1, 1'000'000)));
  MemoryReader badInfo(document(badSegment));
  RecordingVisitor ignored;
  const auto bad = parseDocument(badInfo, ignored);
  expect(bad.error == ParseError::UnknownSizeNotAllowed,
         "unknown size is rejected for non-schema master Info");
}

void testTrackAndTargetProofs() {
  {
    const auto nestedInfo = info();
    const auto attachment = element(0x1941A469, nestedInfo);
    const auto attachmentHeader = attachment.size() - nestedInfo.size();
    const auto makeSeekHead = [](std::uint64_t position) {
      Bytes seek;
      append(seek, element(0x53AB,
                           Bytes{std::byte{0x15}, std::byte{0x49},
                                 std::byte{0xA9}, std::byte{0x66}}));
      append(seek, uintElement(0x53AC, position));
      return element(0x114D9B74, element(0x4DBB, seek));
    };
    Bytes seekHead = makeSeekHead(0);
    for (int iteration = 0; iteration < 3; ++iteration) {
      seekHead = makeSeekHead(seekHead.size() + attachmentHeader);
    }
    Bytes segment = seekHead;
    append(segment, attachment);
    append(segment, info());
    MemoryReader reader(document(segment));
    RecordingVisitor visitor;
    expect(parseDocument(reader, visitor).error == ParseError::ParentBoundary,
           "SeekPosition must name a direct Segment child, not nested bytes");
  }
  {
    Bytes clusterOnePayload = uintElement(0xE7, 0);
    const auto clusterOne = unknownElement(0x1F43B675, clusterOnePayload);
    Bytes clusterTwoPayload = uintElement(0xE7, 1);
    const auto timestampTwoBytes = clusterTwoPayload.size();
    append(clusterTwoPayload,
           simpleBlock(0x80, Bytes{std::byte{7}}, 0));
    const auto clusterTwo = element(0x1F43B675, clusterTwoPayload);

    Bytes segment = info();
    append(segment, tracks());
    const auto clusterOnePosition = segment.size();
    const auto clusterOneData = clusterOnePosition + 5U;
    append(segment, clusterOne);
    const auto clusterTwoPosition = segment.size();
    const auto clusterTwoData = clusterTwoPosition + 5U;
    const auto forgedRelative =
        clusterTwoData + timestampTwoBytes - clusterOneData;
    append(segment, clusterTwo);
    append(segment, cues(clusterOnePosition, forgedRelative));
    MemoryReader reader(document(segment));
    RecordingVisitor visitor;
    expect(parseDocument(reader, visitor).error == ParseError::ParentBoundary,
           "unknown Cluster cue cannot escape to a later Cluster child");
  }
}

void testSegmentChildCursor() {
  const auto infoBytes = info();
  const auto trackBytes = tracks();
  const auto timestamp = uintElement(0xE7, 5);
  Bytes unknownClusterPayload = timestamp;
  append(unknownClusterPayload,
         simpleBlock(0x80, Bytes{std::byte{7}}));
  const auto unknownCluster =
      unknownElement(0x1F43B675, unknownClusterPayload);
  const auto cueBytes = cues(infoBytes.size() + trackBytes.size(),
                             timestamp.size());
  Bytes segment = infoBytes;
  append(segment, trackBytes);
  append(segment, unknownCluster);
  append(segment, cueBytes);

  MemoryReader reader(segment);
  ParseOptions options;
  auto cursor = beginSegmentChildCursor(reader, {0, segment.size()}, options);
  expect(cursor.has_value(), "Segment child cursor initializes");
  if (!cursor) return;
  std::vector<SegmentChild> children;
  std::vector<MasterKind> kinds;
  while (!cursor->done()) {
    const auto expectedOffset = cursor->nextOffset();
    const auto readsBefore = reader.readOffsets.size();
    auto next = readNextSegmentChild(reader, *cursor, options);
    expect(next.outcome.status == ParseStatus::Complete && next.child &&
               next.child->encoded().offset == expectedOffset &&
               next.child->encoded().offset + next.child->encoded().size ==
                   cursor->nextOffset(),
           "Segment directory returns exactly one direct child");
    expect(reader.readOffsets.size() > readsBefore &&
               reader.readOffsets[readsBefore] == expectedOffset,
           "Segment continuation starts at next child without prefix replay");
    if (!next.child) break;
    if (next.child->kind()) kinds.push_back(*next.child->kind());
    children.push_back(*next.child);
  }
  expect(cursor->done() &&
             kinds == std::vector<MasterKind>{MasterKind::Info,
                                               MasterKind::Tracks,
                                               MasterKind::Cluster,
                                               MasterKind::Cues} &&
             children.size() == 4 && children[2].unknownSize() &&
             children[2].encoded().size == unknownCluster.size(),
         "Segment directory schema-terminates an unknown Cluster at Cues");

  auto movedCursor = std::move(*cursor);
  const auto movedFrom = readNextSegmentChild(reader, *cursor, options);
  expect(movedFrom.outcome.error == ParseError::FileChanged,
         "moved-from Segment cursor loses its reader capability");
  auto freshCursor =
      beginSegmentChildCursor(reader, {0, segment.size()}, options);
  expect(freshCursor.has_value(), "fresh Segment cursor initializes");
  if (!freshCursor) return;
  const auto freshBudget = freshCursor->remainingElements();
  RecordingVisitor forgedVisitor;
  const auto forgedProof = parseSegmentChild(
      reader, *freshCursor, children[1], MasterKind::Tracks, forgedVisitor,
      options);
  expect(forgedProof.error == ParseError::UnexpectedElement &&
             freshCursor->remainingElements() == freshBudget,
         "Segment proof cannot be replayed through a fresh budget cursor");
  MemoryReader otherReader(segment);
  RecordingVisitor otherVisitor;
  expect(parseSegmentChild(otherReader, movedCursor, children[1],
                           MasterKind::Tracks, otherVisitor, options)
             .error == ParseError::FileChanged,
         "Segment proof is bound to its original reader identity");

  RecordingVisitor tracksVisitor;
  expect(parseSegmentChild(reader, movedCursor, children[1],
                           MasterKind::Tracks,
                           tracksVisitor, options)
                 .status == ParseStatus::Complete &&
             tracksVisitor.tracks == 1,
         "proven Segment child parses directly without ancestry replay");
  RecordingVisitor clusterVisitor;
  expect(parseSegmentChild(reader, movedCursor, children[2],
                           MasterKind::Cluster, clusterVisitor, options)
             .error == ParseError::UnexpectedElement,
         "a Cluster is for the walk and not for the parser");
  BlockWalk walk(reader, {}, std::array{TrackConstraint{1}});
  WalkEvent event;
  expect(walk.enterSegment(children[2].encoded()) == WalkOk &&
             walk.next(event, {}) == WalkOk && event.timestamp == 5 &&
             event.unknownSize,
         "the walk takes an unknown Cluster by the range the directory gives");

  ParseOptions limitedOptions;
  limitedOptions.maximumElements = 2;
  auto limited =
      beginSegmentChildCursor(reader, {0, segment.size()}, limitedOptions);
  expect(limited.has_value(), "budgeted Segment cursor initializes");
  if (!limited) return;
  expect(readNextSegmentChild(reader, *limited, limitedOptions).outcome.ok() &&
             readNextSegmentChild(reader, *limited, limitedOptions).outcome.ok(),
         "Segment cursor consumes within cumulative element budget");
  const auto readsAtLimit = reader.reads;
  const auto exhausted = readNextSegmentChild(reader, *limited, limitedOptions);
  expect(exhausted.outcome.error == ParseError::ElementLimit &&
             limited->remainingElements() == 0 && reader.reads == readsAtLimit,
         "Segment cursor enforces cumulative budget without another read");

  auto phaseLimited =
      beginSegmentChildCursor(reader, {0, segment.size()}, limitedOptions);
  expect(phaseLimited.has_value(), "phase-budget Segment cursor initializes");
  if (!phaseLimited) return;
  auto oneChild = readNextSegmentChild(reader, *phaseLimited, limitedOptions);
  expect(oneChild.outcome.ok() && oneChild.child,
         "phase-budget cursor discovers one child");
  if (!oneChild.child) return;
  RecordingVisitor phaseVisitor;
  const auto phaseReads = reader.reads;
  const auto phaseExhausted = parseSegmentChild(
      reader, *phaseLimited, *oneChild.child, MasterKind::Info, phaseVisitor,
      limitedOptions);
  expect(phaseExhausted.error == ParseError::ElementLimit &&
             phaseLimited->remainingElements() == 0 &&
             reader.reads > phaseReads,
         "Segment discovery and targeted parse share one cumulative budget");

  auto cancelled =
      beginSegmentChildCursor(reader, {0, segment.size()}, options);
  expect(cancelled.has_value(), "cancelled Segment cursor initializes");
  if (!cancelled) return;
  std::atomic<bool> cancellation{true};
  const auto offsetBeforeCancel = cancelled->nextOffset();
  const auto cancelledStep = readNextSegmentChild(
      reader, *cancelled, options, {&cancellation, atomicCancellation});
  expect(cancelledStep.outcome.error == ParseError::Cancelled &&
             cancelled->nextOffset() == offsetBeforeCancel,
         "cancelled Segment step does not advance continuation state");
}

void testTwoPhaseCuesBeforeTracks() {
  const auto timestamp = uintElement(0xE7, 0);
  const auto oversized =
      simpleBlock(0x80, Bytes(4U * 1024U, std::byte{0x44}));
  Bytes clusterPayload = timestamp;
  append(clusterPayload, oversized);
  const auto cluster = element(0x1F43B675, clusterPayload);

  const auto infoBytes = info();
  const auto clusterPosition = infoBytes.size();
  const auto cueBytes = cues(clusterPosition, timestamp.size());
  const auto trackBytes = tracks();
  Bytes segment = infoBytes;
  append(segment, cluster);
  append(segment, cueBytes);  // Legal order: Cues precedes Tracks.
  append(segment, trackBytes);
  MemoryReader reader(segment);

  const auto cueClusterHeader =
      readElementHeader(reader, clusterPosition, segment.size());
  expect(cueClusterHeader.header.has_value(),
         "two-phase Cue Cluster header parses");
  if (!cueClusterHeader.header) return;
  const auto cueBlockOffset =
      cueClusterHeader.header->data.offset + timestamp.size();
  const auto cueBlockHeader =
      readElementHeader(reader, cueBlockOffset, segment.size());
  expect(cueBlockHeader.header.has_value(),
         "two-phase Cue Block header parses");
  if (!cueBlockHeader.header) return;
  const auto cueFrameEnd = cueBlockHeader.header->data.offset +
                           cueBlockHeader.header->data.size;

  auto directory = beginSegmentChildCursor(reader, {0, segment.size()});
  expect(directory.has_value(), "two-phase Segment directory initializes");
  if (!directory) return;
  std::optional<SegmentChild> tracksChild;
  std::optional<SegmentChild> cuesChild;
  while (!directory->done()) {
    auto entry = readNextSegmentChild(reader, *directory);
    if (!entry.child) break;
    if (entry.child->kind() == MasterKind::Tracks) {
      tracksChild.emplace(*entry.child);
    } else if (entry.child->kind() == MasterKind::Cues) {
      cuesChild.emplace(*entry.child);
    }
  }
  expect(tracksChild.has_value() && cuesChild.has_value(),
         "two-phase directory locates Cues and later Tracks without payloads");
  if (!tracksChild || !cuesChild) return;

  RecordingVisitor trackVisitor;
  expect(parseSegmentChild(reader, *directory, *tracksChild,
                           MasterKind::Tracks,
                           trackVisitor)
                 .status == ParseStatus::Complete,
         "two-phase admission parses Tracks after directory discovery");

  const std::array unselected{TrackConstraint{1, true, false}};
  ParseOptions unselectedOptions;
  unselectedOptions.maximumBlockBytes = 64;
  unselectedOptions.maximumEncodedBlockBytes = 8U * 1024U;
  unselectedOptions.trackConstraints = unselected;
  RecordingVisitor unselectedVisitor;
  const auto readsBeforeUnselected = reader.readOffsets.size();
  const auto unselectedCue = parseSegmentChild(
      reader, *directory, *cuesChild, MasterKind::Cues, unselectedVisitor,
      unselectedOptions);
  expect(unselectedCue.status == ParseStatus::Complete &&
             unselectedVisitor.cuePositions.size() == 1 &&
             !unselectedVisitor.cuePositions[0].absoluteBlockOffset,
         "a Cue of a track nobody selected is passed on without its proof");
  bool clusterUntouched = true;
  for (auto index = readsBeforeUnselected;
       index < reader.readOffsets.size(); ++index) {
    clusterUntouched &=
        reader.readOffsets[index] + reader.readSizes[index] <= cueBlockOffset ||
        reader.readOffsets[index] >= cueFrameEnd;
  }
  expect(clusterUntouched, "and its Cluster is not looked into");

  const std::array selected{
      TrackConstraint{1, true, true, 64}};
  ParseOptions selectedOptions = unselectedOptions;
  selectedOptions.trackConstraints = selected;
  RecordingVisitor selectedVisitor;
  expect(parseSegmentChild(reader, *directory, *cuesChild, MasterKind::Cues,
                           selectedVisitor, selectedOptions)
                 .error == ParseError::BlockLimit,
         "selected Cue target applies its per-frame cap");

  const std::array wrongTrack{
      TrackConstraint{2, true, false, 64}};
  ParseOptions wrongTrackOptions = unselectedOptions;
  wrongTrackOptions.trackConstraints = wrongTrack;
  RecordingVisitor wrongTrackVisitor;
  expect(parseSegmentChild(reader, *directory, *cuesChild, MasterKind::Cues,
                           wrongTrackVisitor, wrongTrackOptions)
                 .error == ParseError::InvalidValue,
         "Cues-before-Tracks target requires membership in supplied tracks");

  const auto expectExactLacedCueCap = [](std::size_t frameBytes,
                                         const char* message) {
    Bytes fixed{std::byte{0x01}};
    append(fixed, Bytes(frameBytes * 2U, std::byte{0x5A}));
    const auto fixedBlock = simpleBlock(0x84, fixed);
    const auto fixedTimestamp = uintElement(0xE7, 0);
    Bytes fixedClusterPayload = fixedTimestamp;
    append(fixedClusterPayload, fixedBlock);
    const auto fixedCluster = element(0x1F43B675, fixedClusterPayload);
    const auto fixedInfo = info();
    Bytes fixedSegment = fixedInfo;
    append(fixedSegment, fixedCluster);
    append(fixedSegment,
           cues(fixedInfo.size(), fixedTimestamp.size()));
    append(fixedSegment, tracks());
    MemoryReader fixedReader(fixedSegment);
    const std::array constraints{
        TrackConstraint{1, true, true, frameBytes}};
    ParseOptions fixedOptions;
    fixedOptions.maximumBlockBytes = frameBytes;
    fixedOptions.maximumEncodedBlockBytes = fixedBlock.size();
    fixedOptions.trackConstraints = constraints;
    auto fixedDirectory = beginSegmentChildCursor(
        fixedReader, {0, fixedSegment.size()}, fixedOptions);
    if (!fixedDirectory) {
      expect(false, message);
      return;
    }
    std::optional<SegmentChild> fixedCues;
    while (!fixedDirectory->done()) {
      auto entry = readNextSegmentChild(
          fixedReader, *fixedDirectory, fixedOptions);
      if (!entry.child) break;
      if (entry.child->kind() == MasterKind::Cues) {
        fixedCues.emplace(*entry.child);
      }
    }
    if (!fixedCues) {
      expect(false, message);
      return;
    }
    const auto before = fixedReader.totalRead;
    RecordingVisitor fixedVisitor;
    const auto outcome = parseSegmentChild(
        fixedReader, *fixedDirectory, *fixedCues, MasterKind::Cues,
        fixedVisitor, fixedOptions);
    expect(outcome.status == ParseStatus::Complete &&
               fixedVisitor.cuePositions.size() == 1 &&
               fixedReader.totalRead - before <= 64U * 1024U,
           message);
  };
  expectExactLacedCueCap(
      wam::media::MediaSourceLimits::kHardMaximumVideoSampleBytes,
      "Cue accepts two exact 8 MiB video frames under a larger aggregate");
  expectExactLacedCueCap(
      wam::media::MediaSourceLimits::kHardMaximumAudioSampleBytes,
      "Cue accepts two exact 256 KiB audio frames under a larger aggregate");

  constexpr std::size_t manyCueCount = 128;
  const auto manyInfo = info();
  const auto manyTimestamp = uintElement(0xE7, 0);
  const auto manyBlock =
      simpleBlock(0x80, Bytes(128U * 1024U, std::byte{0x6B}));
  Bytes manyClusterPayload = manyTimestamp;
  append(manyClusterPayload, manyBlock);
  const auto manyCluster = element(0x1F43B675, manyClusterPayload);
  Bytes manyCuePayload;
  for (std::size_t index = 0; index < manyCueCount; ++index) {
    Bytes cuePosition;
    append(cuePosition, uintElement(0xF7, 1));
    append(cuePosition, uintElement(0xF1, manyInfo.size()));
    append(cuePosition, uintElement(0xF0, manyTimestamp.size()));
    Bytes cuePoint = uintElement(0xB3, index);
    append(cuePoint, element(0xB7, cuePosition));
    append(manyCuePayload, element(0xBB, cuePoint));
  }
  const auto manyCues = element(0x1C53BB6B, manyCuePayload);
  Bytes manySegment = manyInfo;
  append(manySegment, manyCluster);
  append(manySegment, manyCues);
  append(manySegment, tracks());
  append(manySegment, element(0x1254C367,
                              Bytes(128U * 1024U, std::byte{0x19})));
  MemoryReader manyReader(manySegment);
  const std::array proven{TrackConstraint{1}};
  ParseOptions manyOptions;
  manyOptions.trackConstraints = proven;
  auto manyDirectory = beginSegmentChildCursor(
      manyReader, {0, manySegment.size()}, manyOptions);
  expect(manyDirectory.has_value(), "many-Cue directory initializes");
  if (!manyDirectory) return;
  std::optional<SegmentChild> manyCuesChild;
  while (!manyDirectory->done()) {
    auto entry = readNextSegmentChild(
        manyReader, *manyDirectory, manyOptions);
    if (!entry.child) break;
    if (entry.child->kind() == MasterKind::Cues) {
      manyCuesChild.emplace(*entry.child);
    }
  }
  expect(manyCuesChild.has_value(), "many-Cue directory locates Cues");
  if (!manyCuesChild) return;
  const auto manyBytesStart = manyReader.totalRead;
  RecordingVisitor manyVisitor;
  const auto manyOutcome = parseSegmentChild(
      manyReader, *manyDirectory, *manyCuesChild, MasterKind::Cues,
      manyVisitor, manyOptions);
  expect(manyOutcome.status == ParseStatus::Complete &&
             manyVisitor.cuePositions.size() == manyCueCount &&
             manyReader.totalRead - manyBytesStart <=
                 manyCueCount * 512U + 32U * 1024U,
         "many Cues of one Block walk its Cluster once");

  constexpr std::size_t alternatingClusterCount = 300;
  Bytes alternatingSegment = info();
  append(alternatingSegment, tracks());
  std::vector<std::uint64_t> alternatingPositions;
  std::vector<std::uint64_t> alternatingRelativePositions;
  alternatingPositions.reserve(alternatingClusterCount);
  alternatingRelativePositions.reserve(alternatingClusterCount);
  for (std::size_t index = 0; index < alternatingClusterCount; ++index) {
    const auto timestampElement = uintElement(0xE7, index);
    Bytes alternatingClusterPayload = timestampElement;
    append(alternatingClusterPayload,
           simpleBlock(0x80, Bytes{static_cast<std::byte>(index)}));
    alternatingPositions.push_back(alternatingSegment.size());
    alternatingRelativePositions.push_back(timestampElement.size());
    append(alternatingSegment,
           element(0x1F43B675, alternatingClusterPayload));
  }
  Bytes alternatingCuePayload;
  for (std::size_t index = 0; index < alternatingClusterCount; ++index) {
    const auto selectedIndex = index % 2 == 0
                                   ? index / 2
                                   : alternatingClusterCount - 1 - index / 2;
    Bytes cuePosition;
    append(cuePosition, uintElement(0xF7, 1));
    append(cuePosition,
           uintElement(0xF1, alternatingPositions[selectedIndex]));
    append(cuePosition,
           uintElement(0xF0,
                       alternatingRelativePositions[selectedIndex]));
    Bytes point = uintElement(0xB3, index);
    append(point, element(0xB7, cuePosition));
    append(alternatingCuePayload, element(0xBB, point));
  }
  const auto alternatingCues =
      element(0x1C53BB6B, alternatingCuePayload);
  const auto alternatingCuesOffset = alternatingSegment.size();
  append(alternatingSegment, alternatingCues);
  MemoryReader alternatingReader(alternatingSegment);
  ParseOptions alternatingOptions;
  alternatingOptions.maximumElements = 8'000;
  alternatingOptions.maximumEncodedBlockBytes = 1024;
  alternatingOptions.trackConstraints = proven;
  auto alternatingDirectory = beginSegmentChildCursor(
      alternatingReader, {0, alternatingSegment.size()}, alternatingOptions);
  expect(alternatingDirectory.has_value(),
         "alternating-Cue directory initializes");
  if (!alternatingDirectory) return;
  std::optional<SegmentChild> alternatingCuesChild;
  while (!alternatingDirectory->done()) {
    auto entry = readNextSegmentChild(
        alternatingReader, *alternatingDirectory, alternatingOptions);
    if (!entry.child) break;
    if (entry.child->encoded().offset == alternatingCuesOffset) {
      alternatingCuesChild.emplace(*entry.child);
    }
  }
  expect(alternatingCuesChild.has_value(),
         "alternating-Cue directory locates Cues");
  if (!alternatingCuesChild) return;
  const auto alternatingReadStart = alternatingReader.totalRead;
  RecordingVisitor alternatingVisitor;
  const auto alternatingOutcome = parseSegmentChild(
      alternatingReader, *alternatingDirectory, *alternatingCuesChild,
      MasterKind::Cues, alternatingVisitor, alternatingOptions);
  expect(alternatingOutcome.status == ParseStatus::Complete &&
             alternatingVisitor.cuePositions.size() ==
                 alternatingClusterCount &&
             alternatingReader.totalRead - alternatingReadStart <
                 alternatingClusterCount * 512U,
         "alternating backward Cue clusters use one linear Segment directory");

  Bytes relativeSegment = info();
  append(relativeSegment, tracks());
  const auto relativeClusterPosition = relativeSegment.size();
  Bytes relativeClusterPayload = uintElement(0xE7, 0);
  std::vector<std::uint64_t> relativePositions;
  relativePositions.reserve(alternatingClusterCount);
  for (std::size_t index = 0; index < alternatingClusterCount; ++index) {
    relativePositions.push_back(relativeClusterPayload.size());
    append(relativeClusterPayload,
           simpleBlock(0x80, Bytes{static_cast<std::byte>(index)}));
  }
  append(relativeSegment, element(0x1F43B675, relativeClusterPayload));
  Bytes relativeCuePayload;
  for (std::size_t index = 0; index < alternatingClusterCount; ++index) {
    const auto selectedIndex = index % 2 == 0
                                   ? index / 2
                                   : alternatingClusterCount - 1 - index / 2;
    Bytes cuePosition;
    append(cuePosition, uintElement(0xF7, 1));
    append(cuePosition, uintElement(0xF1, relativeClusterPosition));
    append(cuePosition,
           uintElement(0xF0, relativePositions[selectedIndex]));
    Bytes point = uintElement(0xB3, index);
    append(point, element(0xB7, cuePosition));
    append(relativeCuePayload, element(0xBB, point));
  }
  append(relativeSegment, element(0x1C53BB6B, relativeCuePayload));
  MemoryReader relativeReader(document(relativeSegment));
  RecordingVisitor relativeVisitor;
  ParseOptions relativeOptions;
  relativeOptions.maximumElements = 10'000;
  relativeOptions.trackConstraints = proven;
  const auto relativeReadStart = relativeReader.totalRead;
  const auto relativeOutcome =
      parseDocument(relativeReader, relativeVisitor, relativeOptions);
  bool fileOrderPreserved =
      relativeVisitor.cuePositions.size() == alternatingClusterCount;
  for (std::size_t index = 0;
       fileOrderPreserved && index < relativeVisitor.cuePositions.size();
       ++index) {
    fileOrderPreserved =
        relativeVisitor.cuePositions[index].cueTime == index;
  }
  expect(relativeOutcome.status == ParseStatus::Complete &&
             fileOrderPreserved &&
             relativeReader.totalRead - relativeReadStart <
                 alternatingClusterCount * 1024U,
         "alternating backward CueRelativePosition validates linearly and callbacks retain file order");
}

void testEmptyScalarsAndTrackOffset() {
  Bytes headerPayload;
  append(headerPayload, element(0x4286, {}));
  append(headerPayload, element(0x42F7, {}));
  append(headerPayload, element(0x42F2, {}));
  append(headerPayload, element(0x42F3, {}));
  append(headerPayload, asciiElement(0x4282, "matroska"));
  append(headerPayload, element(0x4287, {}));
  append(headerPayload, element(0x4285, {}));

  Bytes infoPayload = element(0x2AD7B1, {});
  const auto infoBytes = element(0x1549A966, infoPayload);
  Bytes videoPayload;
  append(videoPayload, uintElement(0xB0, 64));
  append(videoPayload, uintElement(0xBA, 36));
  append(videoPayload, element(0x9D, {}));
  append(videoPayload, element(0x54B0, {}));
  append(videoPayload, element(0x54BA, {}));
  Bytes colourPayload;
  append(colourPayload, element(0x55B1, {}));
  append(colourPayload, element(0x55BA, {}));
  append(colourPayload, element(0x55BB, {}));
  append(videoPayload, element(0x55B0, colourPayload));
  Bytes trackPayload;
  append(trackPayload, uintElement(0xD7, 1));
  append(trackPayload, uintElement(0x73C5, 99));
  append(trackPayload, uintElement(0x83, 1));
  append(trackPayload, element(0xB9, {}));
  append(trackPayload, element(0x88, {}));
  append(trackPayload, element(0x9C, {}));
  append(trackPayload, element(0x23314F, {}));
  append(trackPayload, element(0x22B59C, {}));
  append(trackPayload, signedElement(0x537F, -3));
  append(trackPayload, asciiElement(0x86, "V_MPEGH/ISO/HEVC"));
  append(trackPayload, element(0xE0, videoPayload));
  const auto trackBytes = element(0x1654AE6B,
                                  element(0xAE, trackPayload));
  Bytes clusterPayload = element(0xE7, {});
  append(clusterPayload, simpleBlock(0x80, Bytes{std::byte{1}}));

  Bytes segment = infoBytes;
  append(segment, trackBytes);
  append(segment, element(0x1F43B675, clusterPayload));
  Bytes bytes = element(0x1A45DFA3, headerPayload);
  append(bytes, element(0x18538067, segment));
  MemoryReader reader(std::move(bytes));
  RecordingVisitor visitor;
  const auto result = parseDocument(reader, visitor);
  expect(result.status == ParseStatus::Complete &&
             visitor.ebml.maximumIdLength == 4 &&
             visitor.ebml.maximumSizeLength == 8 &&
             visitor.parsedInfo.timestampScaleNanoseconds == 1'000'000 &&
             visitor.track.enabled && visitor.track.defaultTrack &&
             visitor.track.lacingAllowed &&
             std::string_view(visitor.track.language.view().data(),
                              visitor.track.language.view().size()) == "eng" &&
             visitor.track.timestampScale == 1.0 && visitor.track.video &&
             visitor.track.video->fieldOrder == 2 &&
             visitor.track.video->displayWidth == 64 &&
             visitor.track.video->displayHeight == 36 &&
             visitor.track.video->colour.matrixCoefficients == 2 &&
             visitor.track.video->colour.transferCharacteristics == 2 &&
             visitor.track.video->colour.primaries == 2 &&
             visitor.track.timestampOffsetPresent &&
             visitor.track.timestampOffsetNanoseconds == -3,
         "empty scalar defaults and zero-valued scalars follow EBML schema");

  Bytes audioPayload;
  append(audioPayload, element(0xB5, {}));
  append(audioPayload, element(0x78B5, {}));
  append(audioPayload, element(0x9F, {}));
  Bytes audioTrackPayload;
  append(audioTrackPayload, uintElement(0xD7, 1));
  append(audioTrackPayload, uintElement(0x73C5, 100));
  append(audioTrackPayload, uintElement(0x83, 2));
  append(audioTrackPayload, asciiElement(0x86, "A_AAC"));
  append(audioTrackPayload, element(0xE1, audioPayload));
  Bytes audioSegment = info();
  append(audioSegment,
         element(0x1654AE6B, element(0xAE, audioTrackPayload)));
  append(audioSegment,
         element(0x1F43B675, uintElement(0xE7, 0)));
  MemoryReader audioReader(document(audioSegment));
  RecordingVisitor audioVisitor;
  const auto audioResult = parseDocument(audioReader, audioVisitor);
  expect(audioResult.status == ParseStatus::Complete &&
             audioVisitor.track.audio &&
             audioVisitor.track.audio->samplingFrequency == 8'000.0 &&
             audioVisitor.track.audio->outputSamplingFrequency == 8'000.0 &&
             audioVisitor.track.audio->channels == 1,
         "empty dynamic audio defaults resolve independent of child order");
}

void testMalformedAndLimits() {
  {
    Bytes bytes = ebmlHeader(1, 2);
    append(bytes, element(0x18538067, info()));
    MemoryReader reader(std::move(bytes));
    RecordingVisitor visitor;
    expect(parseDocument(reader, visitor).error ==
               ParseError::UnsupportedVersion,
           "EBMLReadVersion cannot exceed EBMLVersion");
  }
  {
    Bytes bytes = ebmlHeader(1, 1, 8, 2, 3);
    append(bytes, element(0x18538067, info()));
    MemoryReader reader(std::move(bytes));
    RecordingVisitor visitor;
    expect(parseDocument(reader, visitor).error ==
               ParseError::UnsupportedVersion,
           "DocTypeReadVersion cannot exceed DocTypeVersion");
  }
  {
    Bytes segment = info();
    append(segment, element(0x1ABCDEFA, Bytes(200, std::byte{0}))); // 2-byte size.
    Bytes bytes = ebmlHeader(1, 1, 1);
    append(bytes, element(0x18538067, segment));
    MemoryReader reader(std::move(bytes));
    RecordingVisitor visitor;
    expect(parseDocument(reader, visitor).error == ParseError::InvalidVint,
           "body size VINT cannot exceed EBMLMaxSizeLength");
  }
  {
    Bytes payload = info(true);
    MemoryReader reader(document(payload));
    RecordingVisitor visitor;
    expect(parseDocument(reader, visitor).error == ParseError::DuplicateElement,
           "duplicate Info scalar is rejected");
  }
  {
    Bytes payload = info();
    append(payload, tracks(true));
    MemoryReader reader(document(payload));
    RecordingVisitor visitor;
    expect(parseDocument(reader, visitor).error == ParseError::DuplicateElement,
           "duplicate TrackEntry scalar is rejected");
  }
  {
    Bytes twoEntries = videoTrack();
    append(twoEntries, videoTrack());
    Bytes payload = info();
    append(payload, element(0x1654AE6B, twoEntries));
    MemoryReader reader(document(payload));
    RecordingVisitor visitor;
    expect(parseDocument(reader, visitor).error == ParseError::DuplicateElement,
           "track numbers and UIDs are unique across TrackEntries");
  }
  {
    Bytes segment = info();
    Bytes unknownPayload(200'000, std::byte{0x55});
    append(segment, element(0x1ABCDEFA, unknownPayload));
    MemoryReader reader(document(segment));
    RecordingVisitor visitor;
    const auto result = parseDocument(reader, visitor);
    expect(result.status == ParseStatus::Complete &&
               reader.maximumRead <= ParseOptions::kHardMaximumReadBytes,
           "large unknown known-size element is skipped with bounded reads");
  }
  {
    Bytes segment = info();
    appendId(segment, 0x1654AE6B);
    segment.push_back(std::byte{0xFF});
    segment.push_back(std::byte{0});
    MemoryReader reader(document(segment));
    RecordingVisitor visitor;
    expect(parseDocument(reader, visitor).error ==
               ParseError::UnknownSizeNotAllowed,
           "unknown-sized Tracks is rejected before scanning bytes");
  }
  {
    Bytes segment = info();
    appendId(segment, 0x1654AE6B);
    segment.push_back(std::byte{0xFE});  // Claims 126 bytes, supplies none.
    MemoryReader reader(document(segment));
    RecordingVisitor visitor;
    expect(parseDocument(reader, visitor).error == ParseError::ParentBoundary,
           "element data cannot escape its parent boundary");
  }
  {
    Bytes nested;
    for (int depth = 0; depth < 8; ++depth) {
      nested = element(0xB6, nested);
    }
    Bytes segment = info();
    append(segment, element(0x1043A770, nested));
    MemoryReader reader(document(segment));
    RecordingVisitor visitor;
    expect(parseDocument(reader, visitor).error == ParseError::DepthLimit,
           "schema recursion beyond depth eight fails closed");
  }
  {
    Bytes segment = info();
    append(segment, tracks());
    MemoryReader reader(document(segment));
    RecordingVisitor visitor;
    ParseOptions options;
    options.maximumTracks = 0;
    expect(parseDocument(reader, visitor, options).error ==
               ParseError::TrackLimit,
           "caller can tighten track capacity to zero");
  }
  {
    Bytes segment = info();
    append(segment, tracks(false, 5));
    MemoryReader reader(document(segment));
    RecordingVisitor visitor;
    ParseOptions options;
    options.maximumCodecPrivateBytes = 4;
    expect(parseDocument(reader, visitor, options).status ==
               ParseStatus::LimitExceeded,
           "codec-private range obeys the caller's tightened hard cap");
  }
  {
    MemoryReader reader(completeDocument());
    RecordingVisitor visitor;
    ParseOptions options;
    options.maximumElements = 4;
    expect(parseDocument(reader, visitor, options).error ==
               ParseError::ElementLimit,
           "total element work has an explicit hard ceiling");
  }
  {
    constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
    constexpr auto base = maximum - 15U;
    Bytes window{std::byte{0xA3}, std::byte{0x01}, std::byte{0xFE},
                 std::byte{0xFE}, std::byte{0xFE}, std::byte{0xFE},
                 std::byte{0xFE}, std::byte{0xFE}, std::byte{0xFE}};
    window.resize(15, std::byte{0});
    WindowReader reader(maximum, base, std::move(window));
    const auto result = readElementHeader(reader, base, maximum);
    expect(result.outcome.error == ParseError::ParentBoundary &&
               !result.header,
           "checked offset arithmetic rejects a size VINT that overflows");
  }
  {
    MemoryReader reader(completeDocument());
    RecordingVisitor visitor;
    ParseOptions options;
    options.maximumCues = 0;
    const auto result = parseDocument(reader, visitor, options);
    expect(result.error == ParseError::CueLimit,
           "caller can tighten retained cue positions to zero");
  }
  {
    Bytes cuePosition;
    append(cuePosition, uintElement(0xF7, 1));
    append(cuePosition, uintElement(0xF1, 0));
    Bytes cuePoint = uintElement(0xB3, 0);
    append(cuePoint, element(0xB7, cuePosition));
    Bytes segment = info();
    append(segment, tracks());
    append(segment, element(0x1C53BB6B, element(0xBB, cuePoint)));
    MemoryReader reader(document(segment));
    RecordingVisitor visitor;
    expect(parseDocument(reader, visitor).error == ParseError::InvalidValue,
           "cue target must prove a Cluster even without relative position");
  }
  {
    Bytes segment = info();
    append(segment, tracks());
    const auto timestamp = uintElement(0xE7, 0);
    Bytes clusterPayload = timestamp;
    append(clusterPayload,
           simpleBlock(0x80, Bytes{std::byte{1}}, 0));
    const auto clusterPosition = segment.size();
    append(segment, element(0x1F43B675, clusterPayload));
    append(segment, cues(clusterPosition, 0));
    MemoryReader reader(document(segment));
    RecordingVisitor visitor;
    expect(parseDocument(reader, visitor).error == ParseError::InvalidValue,
           "CueRelativePosition must land on a Block rather than metadata");
  }
}

void testDeterministicNoise() {
  std::uint64_t state = 0xD1B54A32D192ED03ULL;
  Visitor visitor;
  for (int iteration = 0; iteration < 2'000; ++iteration) {
    state = state * 6364136223846793005ULL + 1442695040888963407ULL;
    const auto size = static_cast<std::size_t>((state >> 32U) % 513U);
    Bytes bytes(size);
    for (auto& byte : bytes) {
      state = state * 2862933555777941757ULL + 3037000493ULL;
      byte = static_cast<std::byte>(state >> 56U);
    }
    MemoryReader documentReader(bytes);
    static_cast<void>(parseDocument(documentReader, visitor));
    expect(documentReader.maximumRead <=
               ParseOptions::kHardMaximumReadBytes,
           "noise document read stays bounded");
  }
}

void testCancellationAndVisitorControl() {
  {
    MemoryReader reader(completeDocument());
    RecordingVisitor visitor;
    std::atomic<bool> cancelled{true};
    const auto result = parseDocument(
        reader, visitor, {}, {&cancelled, atomicCancellation});
    expect(result.status == ParseStatus::Cancelled && reader.reads == 0,
           "pre-cancelled parse performs no I/O");
  }
  {
    MemoryReader reader(completeDocument());
    RecordingVisitor visitor;
    std::atomic<bool> cancelled{false};
    reader.cancelAfterRead = &cancelled;
    const auto result = parseDocument(
        reader, visitor, {}, {&cancelled, atomicCancellation});
    expect(result.status == ParseStatus::Cancelled && reader.reads == 1,
           "cancellation after a reader edge stops before interpretation");
  }
  {
    MemoryReader reader(completeDocument());
    RecordingVisitor visitor;
    visitor.nextAction = VisitorAction::Stop;
    const auto result = parseDocument(reader, visitor);
    expect(result.status == ParseStatus::Stopped && result.ok(),
           "visitor can stop traversal without turning it into an error");
  }
  {
    MemoryReader reader(completeDocument());
    RecordingVisitor visitor;
    visitor.nextAction = VisitorAction::Reject;
    const auto result = parseDocument(reader, visitor);
    expect(result.status == ParseStatus::VisitorRejected &&
               result.error == ParseError::VisitorRejected,
           "visitor rejection remains distinct from malformed input");
  }
  {
    MemoryReader reader(completeDocument());
    std::atomic<bool> cancelled{false};
    CancelOnHeaderVisitor visitor(cancelled);
    const auto result = parseDocument(
        reader, visitor, {}, {&cancelled, atomicCancellation});
    expect(result.status == ParseStatus::Cancelled,
           "cancellation raised by a callback is observed at its return edge");
  }
}

void testChapterAdmissionFacts() {
  Bytes atom;
  append(atom, element(0x6E67, Bytes(16, std::byte{1})));
  Bytes edition;
  append(edition, uintElement(0x45DD, 1));
  append(edition, element(0xB6, atom));
  Bytes segment = info();
  append(segment, element(0x1043A770, element(0x45B9, edition)));
  MemoryReader reader(document(segment));
  RecordingVisitor visitor;
  const auto result = parseDocument(reader, visitor);
  expect(result.status == ParseStatus::Complete &&
             visitor.chapters.orderedEditionPresent &&
             visitor.chapters.linkedSegmentPresent,
         "ordered and linked chapter timelines are surfaced for rejection");
}


// A WebM file is a Matroska file whose DocType says "webm" and whose codecs
// come from a smaller set. The parser admits both names and reports which one
// it read; every other DocType stays rejected, including near-misses that
// share a prefix or a length with an admitted name.
void testDocumentTypeAdmission() {
  struct Case {
    std::string_view docType;
    bool admitted;
    EbmlDocumentType expected;
  };
  static constexpr Case cases[] = {
      {"matroska", true, EbmlDocumentType::Matroska},
      {"webm", true, EbmlDocumentType::Webm},
      // Same length as "matroska", one byte different.
      {"matroskb", false, EbmlDocumentType::Matroska},
      // Same length as "webm", one byte different.
      {"webn", false, EbmlDocumentType::Matroska},
      // Admitted name as a prefix of a longer name.
      {"webmx", false, EbmlDocumentType::Matroska},
      {"matroska2", false, EbmlDocumentType::Matroska},
      // Admitted name as a suffix, and the wrong case.
      {"xwebm", false, EbmlDocumentType::Matroska},
      {"WebM", false, EbmlDocumentType::Matroska},
      {"MATROSKA", false, EbmlDocumentType::Matroska},
      // Neither length.
      {"web", false, EbmlDocumentType::Matroska},
      {"", false, EbmlDocumentType::Matroska},
      // RFC 8794 s7.5 zero padding. GStreamer's matroskamux writes the NUL
      // terminator inside the element size, so "webm\0" is what every
      // GStreamer-muxed WebM states. The padding is not part of the value.
      {std::string_view{"webm\0", 5}, true, EbmlDocumentType::Webm},
      {std::string_view{"matroska\0", 9}, true, EbmlDocumentType::Matroska},
      // Padding is only padding at the END. An interior NUL leaves a value
      // that is not either literal and stays rejected.
      {std::string_view{"web\0m", 5}, false, EbmlDocumentType::Matroska},
      {std::string_view{"\0webm", 5}, false, EbmlDocumentType::Matroska},
      // Trimming must not rescue a name that is wrong before the padding.
      {std::string_view{"webn\0", 5}, false, EbmlDocumentType::Matroska},
      {std::string_view{"webmx\0", 6}, false, EbmlDocumentType::Matroska},
      // All padding is not a value.
      {std::string_view{"\0", 1}, false, EbmlDocumentType::Matroska},
      {std::string_view{"\0\0\0\0", 4}, false, EbmlDocumentType::Matroska},
      // Longer than the longest literal plus its allowance, refused on length.
      {std::string_view{"matroska\0\0\0", 11}, false,
       EbmlDocumentType::Matroska},
  };
  for (const Case& testCase : cases) {
    Bytes bytes = ebmlHeader(1, 1, 8, 4, 4, testCase.docType);
    append(bytes, element(0x18538067, info()));
    MemoryReader reader(std::move(bytes));
    RecordingVisitor visitor;
    const auto outcome = parseDocument(reader, visitor);
    if (testCase.admitted) {
      expect(outcome.error == ParseError::None,
             "admitted DocType parses");
      expect(visitor.headers == 1 &&
                 visitor.ebml.documentType == testCase.expected,
             "admitted DocType is reported by name");
    } else {
      expect(outcome.error == ParseError::InvalidValue,
             "rejected DocType fails as an invalid value");
    }
  }

  // DocTypeVersion/DocTypeReadVersion stay independent of the name: the WebM
  // muxers in the wild write 2 and 4, and both are inside the supported range.
  for (std::uint64_t version : {std::uint64_t{2}, std::uint64_t{4}}) {
    Bytes bytes = ebmlHeader(1, 1, 8, version, version, "webm");
    append(bytes, element(0x18538067, info()));
    MemoryReader reader(std::move(bytes));
    RecordingVisitor visitor;
    expect(parseDocument(reader, visitor).error == ParseError::None,
           "webm DocTypeVersion 2 and 4 are both admitted");
  }
  {
    Bytes bytes = ebmlHeader(1, 1, 8, 5, 5, "webm");
    append(bytes, element(0x18538067, info()));
    MemoryReader reader(std::move(bytes));
    RecordingVisitor visitor;
    expect(parseDocument(reader, visitor).error ==
               ParseError::UnsupportedVersion,
           "webm does not raise the supported DocTypeReadVersion ceiling");
  }
}

// RFC 8794 s7.5 lets a String Element be zero-padded at the end, and the
// padding is not part of the value. GStreamer's matroskamux writes the NUL
// terminator inside every string element's size, so a CodecID arrives as
// "V_VP8\0". Before this was handled, readAscii refused the NUL as a control
// byte and every GStreamer-muxed Matroska/WebM failed at its Tracks element.
//
// The padding is stripped at the one ASCII decode site, so the value the
// visitor sees is the bare literal and no CodecID comparison downstream needs
// a padded variant.
void testAsciiNulPadding() {
  const auto codecIdOf = [](std::string_view raw) -> std::optional<std::string> {
    Bytes trackPayload;
    append(trackPayload, uintElement(0xD7, 1));
    append(trackPayload, uintElement(0x73C5, 99));
    append(trackPayload, uintElement(0x83, 1));
    append(trackPayload, asciiElement(0x86, raw));
    Bytes videoPayload;
    append(videoPayload, uintElement(0xB0, 64));
    append(videoPayload, uintElement(0xBA, 36));
    append(videoPayload, uintElement(0x9A, 2));
    append(trackPayload, element(0xE0, videoPayload));

    Bytes segmentPayload;
    append(segmentPayload, info());
    append(segmentPayload,
           element(0x1654AE6B, element(0xAE, trackPayload)));
    Bytes bytes = ebmlHeader(1, 1, 8, 4, 4, "webm");
    append(bytes, element(0x18538067, segmentPayload));

    MemoryReader reader(std::move(bytes));
    RecordingVisitor visitor;
    if (parseDocument(reader, visitor).error != ParseError::None) {
      return std::nullopt;
    }
    return std::string(visitor.track.codecId.view().begin(),
                       visitor.track.codecId.view().end());
  };

  expect(codecIdOf("V_VP8") == std::optional<std::string>{"V_VP8"},
         "an unpadded CodecID still reads as itself");
  expect(codecIdOf(std::string_view{"V_VP8\0", 6}) ==
             std::optional<std::string>{"V_VP8"},
         "a NUL-terminated CodecID reads as the bare literal");
  expect(codecIdOf(std::string_view{"V_VP8\0\0\0", 8}) ==
             std::optional<std::string>{"V_VP8"},
         "several NUL pad bytes are all stripped");
  expect(codecIdOf(std::string_view{"A_OPUS\0", 7}) ==
             std::optional<std::string>{"A_OPUS"},
         "the stripping is not specific to one CodecID");
  // Only trailing NULs are padding: an interior control byte is still a
  // malformed string, and a value made entirely of padding is still no value.
  expect(codecIdOf(std::string_view{"V_\0VP8", 6}) == std::nullopt,
         "an interior NUL is still refused");
  expect(codecIdOf(std::string_view{"\0", 1}) == std::nullopt,
         "a CodecID that is only padding is refused");
  expect(codecIdOf(std::string_view{"V_VP8\x01", 6}) == std::nullopt,
         "a non-NUL control byte is still refused");
}

}  // namespace

int main() {
  testVints();
  testFullStructure();
  testSeekHead();
  testUnknownSizesAndDocuments();
  testTrackAndTargetProofs();
  testSegmentChildCursor();
  testTwoPhaseCuesBeforeTracks();
  testEmptyScalarsAndTrackOffset();
  testMalformedAndLimits();
  testDeterministicNoise();
  testCancellationAndVisitorControl();
  testChapterAdmissionFacts();
  testDocumentTypeAdmission();
  testAsciiNulPadding();
  if (failures != 0) {
    std::cerr << failures << " Matroska EBML test(s) failed\n";
    return EXIT_FAILURE;
  }
  std::cout << "Matroska EBML tests passed\n";
  return EXIT_SUCCESS;
}
