// A two-hour film as the walk sees it: the real number of Blocks at their real
// distances, but only the headers exist. 2 GB of payload read as zeros.
#pragma once

#include "corpus.hpp"

#include <algorithm>

namespace mkw {

enum class FilmKind {
  Plain,    // one frame per Block, as FFmpeg writes it
  Laced,    // eight audio frames per Block, EBML and Xiph by turns, as mkvmerge does
  Unknown,  // Plain, with Clusters of unknown size, as a live capture has them
};

class Film final : public trial::Source {
 public:
  // `scale` multiplies the video payload; 1 is about 2 Mbit/s. Audio grows with
  // it to at most 5 times, which is what a 640 kbit/s track has.
  explicit Film(FilmKind kind, std::uint32_t seconds = 7200, std::uint32_t scale = 1);

  [[nodiscard]] std::uint64_t size() const override { return size_; }
  void copy(std::uint64_t offset, std::span<std::byte> destination) override;
  // Only what is not payload; the rest of `destination` stays as it is.
  void headers(std::uint64_t offset, std::span<std::byte> destination);

  std::vector<wam::media::ByteRange> clusters;  // data ranges
  wam::media::ByteRange segment;
  std::uint64_t videoBlocks{0};
  std::uint64_t audioBlocks{0};
  std::uint64_t cues{0};
  static constexpr std::uint64_t kClusterMilliseconds{5000};

  // Track 1 is video, 2 audio, 3 text.
  [[nodiscard]] static std::array<mkw_track, 3> tracks(std::uint64_t selected) {
    return {{{1, 8U << 20U, selected == 1, 0}, {2, 256U << 10U, selected == 2, 1}, {3, 64U << 10U, selected == 3, 1}}};
  }

 private:
  void put(const Bytes& bytes) {
    pieces_.push_back({size_, static_cast<std::uint32_t>(data_.size()), static_cast<std::uint32_t>(bytes.size())});
    append(data_, bytes);
    size_ += bytes.size();
  }
  void block(std::uint64_t track, std::int32_t time, std::uint32_t flags, const Bytes& lace, std::uint64_t payload);

  struct Piece {
    std::uint64_t offset;
    std::uint32_t data;
    std::uint32_t size;
  };
  std::vector<Piece> pieces_;
  Bytes data_;
  std::uint64_t size_{0};
  std::size_t near_{0};  // walks mostly go forward: start looking here
};

inline void Film::block(std::uint64_t track, std::int32_t time, std::uint32_t flags,
                        const Bytes& lace, std::uint64_t payload) {
  Bytes body;
  appendBlockHead(body, track, time, flags);
  append(body, lace);
  Bytes head;
  appendId(head, 0xA3);
  appendSize(head, body.size() + payload);
  append(head, body);
  put(head);
  size_ += payload;
}

inline Film::Film(FilmKind kind, std::uint32_t seconds, std::uint32_t scale) {
  Random random(7);
  put(ebmlHeader());
  // The header's size is patched once it is known, so it is written eight wide.
  Bytes segmentHead;
  appendId(segmentHead, 0x18538067);
  const std::size_t segmentSizeAt = data_.size() + segmentHead.size();
  appendVintOfWidth(segmentHead, 0, 8);
  put(segmentHead);
  segment.offset = size_;
  const auto fromOctets = [](std::initializer_list<int> values) {
    Bytes bytes;
    for (const int value : values) bytes.push_back(static_cast<std::byte>(value));
    return bytes;
  };
  Bytes info = uintElement(0x2AD7B1, 1'000'000);
  append(info, doubleElement(0x4489, seconds * 1000.0));
  put(element(0x1549A966, info));
  // Entries that prepareMatroska admits: AVC 720p, AAC-LC stereo, SubRip.
  const auto entry = [](std::uint64_t number, int type, std::string_view codec, std::initializer_list<Bytes> rest) {
    Bytes payload = uintElement(0xD7, number);
    append(payload, uintElement(0x73C5, 100 + number));
    append(payload, uintElement(0x83, static_cast<std::uint64_t>(type)));
    append(payload, asciiElement(0x86, codec));
    for (const Bytes& field : rest) append(payload, field);
    return element(0xAE, payload);
  };
  Bytes picture = uintElement(0xB0, 1280);
  append(picture, uintElement(0xBA, 720));
  Bytes sound = doubleElement(0xB5, 48000);
  append(sound, uintElement(0x9F, 2));
  Bytes entries = entry(1, 1, "V_MPEG4/ISO/AVC",
      {uintElement(0x9C, 0), uintElement(0x23E383, 41'666'666),
       element(0x63A2, fromOctets({0x01, 0x64, 0x00, 0x1f, 0xff, 0xe1, 0x00, 0x1a, 0x67, 0x64, 0x00, 0x1f,
                                   0xac, 0xd9, 0x40, 0x50, 0x05, 0xbb, 0x01, 0x10, 0x00, 0x00, 0x03, 0x00,
                                   0x10, 0x00, 0x00, 0x03, 0x03, 0xc0, 0xf1, 0x83, 0x19, 0x60, 0x01, 0x00,
                                   0x04, 0x68, 0xef, 0x8f, 0xcb, 0xfd, 0xf8, 0xf8, 0x00})),
       element(0xE0, picture)});
  append(entries, entry(2, 2, "A_AAC", {element(0x63A2, fromOctets({0x11, 0x90})), element(0xE1, sound)}));
  append(entries, entry(3, 0x11, "S_TEXT/UTF8", {uintElement(0x88, 1)}));
  put(element(0x1654AE6B, entries));

  const std::uint64_t audioFrames = kind == FilmKind::Laced ? 8 : 1;
  std::uint64_t audio = 0;
  const auto audioTime = [&] { return (audio * 1024U * 1000U + 24'000U) / 48'000U; };
  std::uint64_t picked = 0;  // next video frame
  for (std::uint64_t start = 0; start < seconds * 1000ULL; start += kClusterMilliseconds) {
    const std::uint64_t stop = start + kClusterMilliseconds;
    // The Cluster's size is not known yet; its header is patched below.
    Bytes head;
    appendId(head, 0x1F43B675);
    const std::size_t sizeAt = data_.size() + head.size();
    appendVintOfWidth(head, 0xFFFFFFFFFFFFFFULL, 8);
    put(head);
    const std::uint64_t dataAt = size_;
    put(uintElement(0xE7, start));
    std::uint64_t cueAt = start + 1000;
    while (true) {
      const std::uint64_t videoAt = picked * 1000U / 24U;
      const std::uint64_t audioAt = audioTime();
      if (videoAt >= stop && audioAt >= stop) break;
      if (cueAt < stop && cueAt <= std::min(videoAt, audioAt)) {
        Bytes body;
        appendBlockHead(body, 3, static_cast<std::int32_t>(cueAt - start), 0);
        for (std::uint64_t n = 20 + random.below(40); n > 0; --n) body.push_back(std::byte{'a'});
        Bytes fields = element(0xA1, body);
        append(fields, uintElement(0x9B, 1500));
        put(element(0xA0, fields));
        ++cues;
        cueAt += 2500;
      } else if (videoAt < stop && videoAt <= audioAt) {
        const bool key = picked % 120U == 0;
        block(1, static_cast<std::int32_t>(videoAt - start), key ? 0x80U : 0U, {},
              scale * (key ? 90'000 + random.below(60'000) : 3'000 + random.below(14'000)));
        ++picked;
        ++videoBlocks;
      } else {
        std::vector<std::uint64_t> sizes(audioFrames);
        for (auto& size : sizes) size = std::min(scale, 5U) * (300 + random.below(140));
        std::uint64_t payload = 0;
        for (const auto size : sizes) payload += size;
        Bytes lace;
        const std::uint32_t lacing = audioFrames == 1 ? MKW_LACE_NONE : (audioBlocks % 2U == 0 ? MKW_LACE_EBML : MKW_LACE_XIPH);
        if (lacing != MKW_LACE_NONE) appendLace(lace, lacing, sizes);
        block(2, static_cast<std::int32_t>(audioAt - start), 0x80U | (lacing << 1U), lace, payload);
        audio += audioFrames;
        ++audioBlocks;
      }
    }
    clusters.push_back({dataAt, size_ - dataAt});
    if (kind != FilmKind::Unknown) {
      Bytes width;
      appendVintOfWidth(width, size_ - dataAt, 8);
      std::copy(width.begin(), width.end(), data_.begin() + static_cast<std::ptrdiff_t>(sizeAt));
    }
  }
  segment.size = size_ - segment.offset;
  Bytes width;
  appendVintOfWidth(width, segment.size, 8);
  std::copy(width.begin(), width.end(), data_.begin() + static_cast<std::ptrdiff_t>(segmentSizeAt));
}

inline void Film::copy(std::uint64_t offset, std::span<std::byte> destination) {
  std::memset(destination.data(), 0, destination.size());
  headers(offset, destination);
}

inline void Film::headers(std::uint64_t offset, std::span<std::byte> destination) {
  const std::uint64_t end = offset + destination.size();
  const auto starts = [&](std::size_t i) { return i >= pieces_.size() || pieces_[i].offset + pieces_[i].size > offset; };
  // near_ is the first piece that ends after `offset`, or is found again.
  if (!(starts(near_) && (near_ == 0 || !starts(near_ - 1)))) {
    std::size_t ahead = near_ + 1;
    while (ahead < near_ + 4 && !starts(ahead)) ++ahead;
    if (ahead < near_ + 4 && !starts(ahead - 1)) {
      near_ = ahead;
    } else {
      near_ = static_cast<std::size_t>(
          std::partition_point(pieces_.begin(), pieces_.end(),
                               [&](const Piece& piece) { return piece.offset + piece.size <= offset; }) - pieces_.begin());
    }
  }
  for (std::size_t i = near_; i < pieces_.size() && pieces_[i].offset < end; ++i) {
    const Piece& piece = pieces_[i];
    const std::uint64_t from = std::max(piece.offset, offset);
    const std::uint64_t to = std::min(piece.offset + piece.size, end);
    std::memcpy(destination.data() + (from - offset), data_.data() + piece.data + (from - piece.offset), to - from);
  }
}

}  // namespace mkw
