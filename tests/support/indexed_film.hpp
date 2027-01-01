#pragma once

// A small Matroska film with captions and an index that may be wrong about
// them.

#include "ebml_builder.hpp"

#include <algorithm>
#include <array>
#include <functional>
#include <optional>
#include <string>

inline Bytes fixedElement(std::uint32_t id, std::uint64_t value) {
  return element(id, signedBytes(static_cast<std::int64_t>(value), 4));
}

// One white 2x2 picture: composition, palette, object, end.
inline Bytes pgsPicture() {
  Bytes picture;
  for (const int octet :
       {0x16, 0, 19, 0, 100, 0, 50, 0x10, 0, 0, 0x80, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0,
        0x14, 0, 7, 0, 0, 1, 235, 128, 128, 255,
        0x15, 0, 19, 0, 0, 0, 0xC0, 0, 0, 12, 0, 2, 0, 2, 1, 1, 0, 0, 1, 1, 0, 0,
        0x80, 0, 0})
    picture.push_back(static_cast<std::byte>(octet));
  return picture;
}

// Takes it away again: a composition of nothing.
inline Bytes pgsClear() {
  Bytes clear;
  for (const int octet : {0x16, 0, 11, 0, 100, 0, 50, 0x10, 0, 1, 0, 0, 0, 0, 0x80, 0, 0})
    clear.push_back(static_cast<std::byte>(octet));
  return clear;
}

// A zlib stream of one stored piece.
inline Bytes zlibStream(const Bytes& bytes) {
  Bytes stream{std::byte{0x78}, std::byte{0x01}, std::byte{0x01}};
  const auto size = static_cast<std::uint16_t>(bytes.size());
  for (const std::uint16_t value : {size, static_cast<std::uint16_t>(~size)}) {
    stream.push_back(static_cast<std::byte>(value));
    stream.push_back(static_cast<std::byte>(value >> 8U));
  }
  append(stream, bytes);
  std::uint32_t a = 1, b = 0;
  for (const std::byte octet : bytes) {
    a = (a + std::to_integer<std::uint32_t>(octet)) % 65'521;
    b = (b + a) % 65'521;
  }
  append(stream, signedBytes(static_cast<std::int64_t>(b << 16U | a), 4));
  return stream;
}

// A track's one ContentEncoding: a compression, and what it took off.
inline Bytes contentEncodings(std::uint64_t algorithm, const Bytes& settings = {}) {
  Bytes compression = uintElement(0x4254, algorithm);
  append(compression, element(0x4255, settings));
  return element(0x6D80, element(0x6240, element(0x5034, compression)));
}

// Twelve Clusters of five seconds, each with four pictures and captions at 1,
// 1 (again) and 3 seconds: 36 captions named "0" to "35".
struct IndexedFilm {
  // The captions the index names. Empty: all of them.
  std::function<bool(std::size_t)> named;
  bool pictureIndex{true};
  // What the index says of a caption, before it is written down.
  struct Entry {
    std::uint64_t tick, cluster, relative;
  };
  std::function<void(std::size_t, Entry&)> lie;
  bool relativePositions{true};
  // The writer's count, in tags that name this file's writer and date.
  std::optional<std::size_t> count{36};
  std::string_view countedBy{"mkvmerge v90"};
  std::string_view countedOn{"2027-01-01 00:00:00"};
  std::uint64_t countedTrack{102};
  bool unknownClusterSizes{false};
  bool unknownSegmentSize{false};
  // A Cluster with a Block that cannot be.
  std::optional<std::size_t> damaged;
  std::size_t pictureBytes{40'000};
  // Put in the middle of every picture.
  Bytes inPicture;
  std::string_view codec{"S_TEXT/UTF8"};
  std::array<std::uint64_t, 3> captionTimes{1'000, 1'000, 3'000};
  std::function<Bytes(std::size_t)> payload;
  Bytes trackExtras;
};
inline constexpr std::size_t kFilmClusters{12};
inline constexpr std::size_t kFilmCaptions{36};

inline Bytes captionGroup(std::int16_t relative, const Bytes& payload) {
  Bytes block{std::byte{0x82}};
  append(block, signedBytes(relative, 2));
  block.push_back(std::byte{0});
  append(block, payload);
  Bytes group = element(0xA1, block);
  append(group, uintElement(0x9B, 1'500));
  return element(0xA0, group);
}

inline Bytes characterBytes(std::string_view characters) {
  const auto bytes = std::as_bytes(std::span(characters));
  return {bytes.begin(), bytes.end()};
}

inline Bytes indexedFilm(const IndexedFilm& shape) {
  const auto track = [](std::uint64_t number, std::uint64_t type,
                        std::string_view codec, const Bytes& more) {
    Bytes entry = uintElement(0xD7, number);
    append(entry, uintElement(0x73C5, number + 100));
    append(entry, uintElement(0x83, type));
    append(entry, asciiElement(0x86, codec));
    append(entry, more);
    return element(0xAE, entry);
  };
  Bytes size = uintElement(0xB0, 64);
  append(size, uintElement(0xBA, 48));
  Bytes tracks = track(1, 1, "V_MPEG4/ISO/AVC", element(0xE0, size));
  append(tracks, track(2, 0x11, shape.codec, shape.trackExtras));
  Bytes info = uintElement(0x2AD7B1, 1'000'000);
  append(info, asciiElement(0x5741, "mkvmerge v90"));
  append(info, element(0x4461, signedBytes(820'454'400'000'000'000, 8)));
  info = element(0x1549A966, info);
  tracks = element(0x1654AE6B, tracks);

  const auto seekHead = [](std::uint64_t cues, std::uint64_t tags) {
    const auto seek = [](std::uint32_t id, std::uint64_t at) {
      Bytes target;
      appendId(target, id);
      Bytes entry = element(0x53AB, target);
      append(entry, fixedElement(0x53AC, at));
      return element(0x4DBB, entry);
    };
    Bytes entries = seek(0x1C53BB6B, cues);
    append(entries, seek(0x1254C367, tags));
    return element(0x114D9B74, entries);
  };
  Bytes body = seekHead(0, 0);
  append(body, info);
  append(body, tracks);

  Bytes points;
  const auto addPoint = [&](std::uint64_t track, IndexedFilm::Entry entry) {
    Bytes where = uintElement(0xF7, track);
    append(where, uintElement(0xF1, entry.cluster));
    if (shape.relativePositions)
      append(where, uintElement(0xF0, entry.relative));
    Bytes point = uintElement(0xB3, entry.tick);
    append(point, element(0xB7, where));
    append(points, element(0xBB, point));
  };
  for (std::size_t c = 0; c < kFilmClusters; ++c) {
    const std::uint64_t at = body.size();
    Bytes cluster = uintElement(0xE7, c * 5'000);
    for (std::size_t i = 0; i < 4; ++i) {
      Bytes picture{std::byte{0x81}};
      append(picture, signedBytes(static_cast<std::int64_t>(i) * 1'250, 2));
      picture.push_back(i == 0 ? std::byte{0x80} : std::byte{0});
      picture.resize(picture.size() + shape.pictureBytes / 2);
      append(picture, shape.inPicture);
      picture.resize(picture.size() + shape.pictureBytes / 2);
      if (i == 0 && shape.pictureIndex)
        addPoint(1, {c * 5'000, at, cluster.size()});
      append(cluster, element(0xA3, picture));
      if (i == 3)
        continue;
      const std::size_t caption = c * 3 + i;
      const std::uint64_t relative = shape.captionTimes[i];
      IndexedFilm::Entry entry{c * 5'000 + relative, at, cluster.size()};
      if (shape.lie)
        shape.lie(caption, entry);
      if (!shape.named || shape.named(caption))
        addPoint(2, entry);
      append(cluster, captionGroup(static_cast<std::int16_t>(relative),
                                   shape.payload ? shape.payload(caption)
                                                 : characterBytes(std::to_string(caption))));
    }
    if (shape.damaged == c)
      append(cluster, element(0xA3, {std::byte{0x81}}));
    if (shape.unknownClusterSizes) {
      appendId(body, 0x1F43B675);
      body.push_back(std::byte{0xFF});
      append(body, cluster);
    } else {
      append(body, element(0x1F43B675, cluster));
    }
  }
  const std::uint64_t cuesAt = body.size();
  append(body, element(0x1C53BB6B, points));
  const std::uint64_t tagsAt = body.size();
  Bytes tag = element(0x63C0, uintElement(0x63C5, shape.countedTrack));
  const auto simple = [&tag](std::string_view name, std::string_view value) {
    Bytes pair = asciiElement(0x45A3, name);
    append(pair, asciiElement(0x4487, value));
    append(tag, element(0x67C8, pair));
  };
  if (shape.count)
    simple("NUMBER_OF_FRAMES", std::to_string(*shape.count));
  simple("_STATISTICS_WRITING_APP", shape.countedBy);
  simple("_STATISTICS_WRITING_DATE_UTC", shape.countedOn);
  append(body, element(0x1254C367, element(0x7373, tag)));
  const Bytes head = seekHead(cuesAt, tagsAt);
  std::copy(head.begin(), head.end(), body.begin());

  Bytes file = ebmlHeader();
  if (shape.unknownSegmentSize) {
    appendId(file, 0x18538067);
    file.push_back(std::byte{0xFF});
    append(file, body);
  } else {
    append(file, element(0x18538067, body));
  }
  return file;
}
