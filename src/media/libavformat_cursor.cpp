#include "avcodec/library_directory.hpp"
#include "media/libavformat_cursor.hpp"
#include "media/avcodec/api.hpp"
#include "media/avcodec/closure.hpp"
#include "media/avcodec/runtime.hpp"
#include "media/avcodec_time.hpp"
#include "media/media_container_probe.hpp"
extern "C" {
#include <libavformat/avformat.h>
}
#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <unistd.h>
#include <utility>
#include <variant>

namespace wam::media {
namespace {

// The demuxers the native libavformat route requires of the bundled library.
constexpr std::array<const char *, 9> kRequiredDemuxers{
    "mov", "avi", "flv", "ogg", "asf", "rm", "mpeg", "mpegts", "matroska"};

struct FormatApi {
#define WAM_AVFORMAT_API(X)                                                    \
  X(avformat_alloc_context)                                                    \
  X(avformat_free_context)                                                     \
  X(avformat_open_input) X(avformat_find_stream_info) X(avformat_close_input)  \
      X(av_read_frame) X(av_seek_frame) X(avio_alloc_context)                  \
          X(avio_context_free) X(av_demuxer_iterate) X(avio_enum_protocols)    \
              X(avformat_version) X(avformat_configuration)                    \
                  X(avformat_license) X(av_find_input_format) X(av_dict_get)   \
                      X(avformat_index_get_entries_count) X(avformat_index_get_entry)
#define DECLARE(name) decltype(&::name) name{};
  WAM_AVFORMAT_API(DECLARE)
#undef DECLARE
};
std::uint32_t be32(const unsigned char *p) noexcept {
  return (std::uint32_t(p[0]) << 24) | (std::uint32_t(p[1]) << 16) |
         (std::uint32_t(p[2]) << 8) | p[3];
}
} // namespace
struct LibavformatCursor::Impl {
  avcodec::RuntimeLease runtime;
  FormatApi api;
  void *library{};
  AVFormatContext *format{};
  AVIOContext *io{};
  AVPacket *packet{};
  int fd{-1};
  FileIdentity identity{};
  CancellationToken cancellation{};
  std::int64_t position{}, extent{};
  std::uint64_t ioBudget{};
  // Why the AVIO callbacks refused the latest libav call, if they did.
  enum class IoFault : std::uint8_t { None, FileChanged, Budget };
  IoFault ioFault{IoFault::None};
  bool fragmented{};
  ByteRange moov{};
  std::uint64_t flv{}; // where its tags begin, if the scan may read them
  // The file as fmp4 reads it: what the AVIO callbacks check, it checks.
  struct Bytes final : SeekableByteReader {
    Impl &owner;
    explicit Bytes(Impl &impl) noexcept : owner(impl) {}
    std::uint64_t size() const noexcept override {
      return static_cast<std::uint64_t>(owner.extent);
    }
    bool readAt(std::uint64_t offset, std::span<std::byte> out) noexcept override {
      while (!out.empty()) {
        if (owner.cancelled() || !owner.sameFile())
          return false;
        const auto got = ::pread(owner.fd, out.data(), out.size(), off_t(offset));
        if (got < 0 && errno == EINTR)
          continue;
        if (got <= 0)
          return false;
        offset += std::uint64_t(got);
        out = out.subspan(std::size_t(got));
      }
      return true;
    }
  };
  // One owner per buffer, and none grows once a cursor plays. The memory is
  // left unset, so that what a file does not need is never resident.
  struct Buffer {
    std::unique_ptr<std::byte[]> bytes;
    std::size_t size;
    explicit Buffer(std::size_t count) : bytes(new std::byte[count]), size(count) {}
    std::span<std::byte> span() const noexcept { return {bytes.get(), size}; }
  };
  // Packets from the fragment tables of an MP4, in place of libavformat's.
  struct Tables {
    // libavformat's own first packet of a stream: it fixes what the edit list
    // does to the container's times, and proves that both read the same file.
    struct First {
      std::int64_t pts{}, dts{}, duration{}, position{-1};
      int size{};
      std::uint32_t skipStart{};
      bool key{};
    };
    Bytes file;
    Buffer tableMemory, mediaMemory;
    fmp4::Window window, media;
    std::variant<fmp4::Walk, flv::Walk> walk;
    fmp4::Sample sample{};
    struct Duration {
      std::uint32_t ticks{};
      MediaTime time{};
    };
    std::array<Duration, fmp4::Walk::kLanes> duration{};
    std::array<First, fmp4::Walk::kLanes> first{};
    Fragments found;                  // what a scan has found so far
    std::uint8_t h264LengthBytes{};   // before each NAL unit, if it is H.264
    const Fragments::Lane *playing{}; // or the lane of one that is done
    std::int64_t firstTime{};         // when its first sample decodes
    Tables(Impl &impl, std::uint64_t begin, std::span<const fmp4::Track> tracks,
           const fmp4::Movie *movie, std::size_t mediaBytes)
        : file(impl), tableMemory(kIoBytes), mediaMemory(mediaBytes),
          window(file, tableMemory.span()), media(file, mediaMemory.span()),
          walk(std::in_place_type<fmp4::Walk>, window, begin, file.size(), tracks, movie) {}
    // A playing cursor reads headers and media through one window, since they
    // lie next to each other. A scan keeps its own for the headers. Only the
    // pictures are worth reading on for: sound is little beside them.
    Tables(Impl &impl, std::uint64_t begin, std::span<const flv::Kind> lanes, bool plays)
        : file(impl), tableMemory(plays ? 1 : kIoBytes), mediaMemory(kPacketBytes + kIoBytes),
          window(file, tableMemory.span()), media(file, mediaMemory.span()),
          walk(std::in_place_type<flv::Walk>, plays ? media : window, begin, file.size(), lanes,
               plays && lanes[0] == flv::Kind::Avc ? kIoBytes : 0) {}
    fmp4::Status next(CancellationToken cancellation) noexcept {
      return std::visit([&](auto &w) { return w.next(sample, cancellation); }, walk);
    }
    fmp4::FragmentStart start() const noexcept {
      return std::visit([&](const auto &w) { return w.fragment(sample); }, walk);
    }
    // Whether decoding can start at the H.264 sample just read: at an IDR
    // picture, or after a recovery point. libavformat asks the media too, not
    // the container, since there are muxers that call every sample a sync
    // sample. The bytes mostly came with the tables.
    bool startsDecode() noexcept {
      const auto end = sample.offset + sample.size;
      bool recovery = false;
      const auto peek = [&](std::uint64_t offset, std::size_t count) {
        const auto *held = window.held(offset, count);
        return held ? held : media.at(offset, count, std::min(end, offset + 1024));
      };
      for (auto at = sample.offset; end - at > h264LengthBytes;) {
        const auto *header = peek(at, h264LengthBytes + 1U);
        if (header == nullptr)
          return false;
        std::uint64_t length = 0;
        for (unsigned i = 0; i < h264LengthBytes; ++i)
          length = length << 8U | std::to_integer<std::uint64_t>(header[i]);
        const auto type = std::to_integer<unsigned>(header[h264LengthBytes]) & 31U;
        at += h264LengthBytes;
        if (length == 0 || length > end - at)
          return false;
        if (type == 5)
          return true;
        if (type >= 1 && type < 5)
          return recovery;
        if (type == 6 && length > 1) {
          const auto *message = peek(at + 1, 1);
          recovery = recovery || (message && *message == std::byte{6});
        }
        at += length;
      }
      return false;
    }
  };
  std::optional<fmp4::Movie> movie; // set if the scan may read the tables
  std::unique_ptr<Tables> tables;
  bool unfit{}; // the tables need libavformat after all
  ~Impl() {
    closeLibavformat();
    if (fd >= 0)
      ::close(fd);
  }
  void closeLibavformat() {
    if (packet)
      avcodec::api().av_packet_free(&packet);
    if (format)
      api.avformat_close_input(&format);
    if (io) {
      avcodec::api().av_free(io->buffer);
      io->buffer = nullptr;
      api.avio_context_free(&io);
    }
    if (library) {
      std::lock_guard lock(avcodec::playbackClosureMutex());
      dlclose(library);
      library = nullptr;
    }
  }
  bool cancelled() const noexcept { return cancellation.cancelled(); }
  static int rejectExternalIo(AVFormatContext *, AVIOContext **, const char *,
                              int, AVDictionary **) {
    return AVERROR(EACCES);
  }
  static int interrupt(void *opaque) {
    return static_cast<Impl *>(opaque)->cancelled();
  }
  bool sameFile() noexcept {
    const auto now = FileIdentity::of(fd);
    // Fragments are only ever added behind those the tables were read from.
    if (now && (*now == identity || ((movie || flv || tables) && now->grownFrom(identity))))
      return true;
    ioFault = IoFault::FileChanged;
    return false;
  }
  static int readBytes(void *opaque, std::uint8_t *buffer, int count) {
    auto &self = *static_cast<Impl *>(opaque);
    if (self.cancelled())
      return AVERROR_EXIT;
    if (!self.sameFile())
      return AVERROR(EIO);
    if (self.position >= self.extent)
      return AVERROR_EOF;
    const auto size = std::min<std::int64_t>(
        {count, std::int64_t(kIoBytes), self.extent - self.position});
    if (std::uint64_t(size) > self.ioBudget) {
      self.ioFault = IoFault::Budget;
      return AVERROR(EFBIG);
    }
    self.ioBudget -= size;
    ssize_t got;
    do {
      got = ::pread(self.fd, buffer, size, self.position);
    } while (got < 0 && errno == EINTR && !self.cancelled());
    if (got <= 0)
      return got == 0 ? AVERROR_EOF : AVERROR(errno);
    self.position += got;
    return int(got);
  }
  static std::int64_t seekBytes(void *opaque, std::int64_t offset, int whence) {
    auto &self = *static_cast<Impl *>(opaque);
    if (self.cancelled())
      return AVERROR_EXIT;
    if (whence == AVSEEK_SIZE)
      return self.extent;
    whence &= ~AVSEEK_FORCE;
    const __int128 value =
        __int128(offset) + (whence == SEEK_CUR   ? self.position
                            : whence == SEEK_END ? self.extent
                                                 : 0);
    if ((whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) ||
        value < 0 || value > self.extent)
      return AVERROR(EINVAL);
    self.position = std::int64_t(value);
    return self.position;
  }
  bool load(std::string &error) {
    if (const char *why = runtime.acquire()) {
      error = why;
      return false;
    }
    const auto libraries = avcodec::libraryDirectory(reinterpret_cast<const void*>(&LibavformatCursor::runtimeFailure));
    const auto path = libraries / pins::kNativeAvformatLibrary;
    if (!std::filesystem::is_regular_file(path)) {
      error = "LibavformatStageNotBuilt";
      return false;
    }
    if (std::filesystem::canonical(path).parent_path() !=
        std::filesystem::canonical(libraries)) {
      error = "LibavformatOutsideBundle";
      return false;
    }
    std::lock_guard lock(avcodec::playbackClosureMutex());
    library = dlopen(path.c_str(), RTLD_LOCAL | RTLD_NOW);
    if (!library) {
      error = "LibavformatLibraryUnavailable";
      return false;
    }
#define BIND(name)                                                             \
  api.name = reinterpret_cast<decltype(api.name)>(dlsym(library, #name));      \
  if (!api.name) {                                                             \
    error = "LibavformatSymbolMissing: " #name;                                \
    return false;                                                              \
  }
    WAM_AVFORMAT_API(BIND)
#undef BIND
    if (api.avformat_version() != LIBAVFORMAT_VERSION_INT ||
        std::strcmp(api.avformat_license(), "LGPL version 2.1 or later") ||
        std::strcmp(api.avformat_configuration(),
                    avcodec::api().avcodec_configuration())) {
      error = "LibavformatBuildMismatch";
      return false;
    }
    for (const char *name : kRequiredDemuxers)
      if (!api.av_find_input_format(name)) {
        error = "LibavformatDemuxerMissing";
        return false;
      }
    void *protocolIterator{};
    unsigned protocols{};
    while (const char *name = api.avio_enum_protocols(&protocolIterator, 0)) {
      if (std::strcmp(name, "file")) {
        error = "LibavformatUnexpectedProtocol";
        return false;
      }
      ++protocols;
    }
    if (protocols != 1) {
      error = "LibavformatFileProtocolMissing";
      return false;
    }
    void *demuxIterator{};
    unsigned demuxers{};
    while (api.av_demuxer_iterate(&demuxIterator))
      ++demuxers;
    if (demuxers != kRequiredDemuxers.size()) {
      error = "LibavformatUnexpectedDemuxer";
      return false;
    }
    return true;
  }
  static bool needsRouting(const std::filesystem::path& path, CancellationToken cancellation) {
  Impl probe;
  probe.cancellation = cancellation;
  probe.fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  const auto identity = probe.fd < 0 ? std::nullopt : FileIdentity::of(probe.fd);
  if (!identity)
    return false;
  probe.identity = *identity;
  probe.extent = std::int64_t(identity->size);
  std::string error;
  // A cut box needs libavformat. Fewer than a box header's 8 bytes after the
  // last complete box cannot hold any media, so such a file is complete and
  // keeps its ordinary route.
  return probe.inspectTail(error) &&
         (probe.extent + 8 <= std::int64_t(identity->size) || probe.fragmented);
  }
  // The caller opens the file again without tables, which finds any fault of
  // the file itself once more.
  void failUnfit(std::string &error) {
    unfit = true;
    error = "LibavformatFragmentTables";
  }
  const char *readFault() const noexcept {
    return ioFault == IoFault::FileChanged ? "LibavformatFileChanged"
                                           : "LibavformatPacketReadFailed";
  }
  bool inspectTail(std::string &error, MediaRefusalClass *refusal = nullptr) {
    std::array<unsigned char, 16> box{};
    if (::pread(fd, box.data(), box.size(), 0) < 8)
      return true;
    if (!isoBmffTopLevelBoxAt(std::as_bytes(std::span(box)), 4))
      return true;
    bool init = false;
    std::int64_t offset = 0, fragment = -1;
    // A page at a time, which a read of one header brings in anyway: it often
    // holds the next header, and several small fragments.
    std::array<unsigned char, 16384> page;
    std::int64_t start = 0, held = 0;
    for (unsigned count = 0; offset < extent; ++count) {
      if (cancelled()) {
        error = "LibavformatCancelled";
        return false;
      }
      if (count == 65536) {
        error = "LibavformatBoxIndexLimit";
        return false;
      }
      if (offset + std::int64_t(box.size()) > start + held) {
        held = ::pread(fd, page.data(), page.size(), offset);
        start = offset;
      }
      const auto got = std::min<std::int64_t>(box.size(), start + held - offset);
      if (got > 0)
        std::memcpy(box.data(), page.data() + (offset - start), std::size_t(got));
      if (got < 8) {
        extent = fragment >= 0 ? fragment : offset;
        break;
      }
      std::uint64_t length = be32(box.data());
      unsigned header = 8;
      if (length == 1) {
        if (got < 16) {
          extent = fragment >= 0 ? fragment : offset;
          break;
        }
        length =
            (std::uint64_t(be32(box.data() + 8)) << 32) | be32(box.data() + 12);
        header = 16;
      }
      if (!length)
        length = extent - offset;
      if (length < header) {
        error = "LibavformatInvalidBoxLength";
        return false;
      }
      if (!std::memcmp(box.data() + 4, "moof", 4)) {
        fragment = offset; fragmented = true;
      }
      if (length > std::uint64_t(extent - offset)) {
        extent = fragment >= 0 ? fragment : offset;
        break;
      }
      if (!std::memcmp(box.data() + 4, "moov", 4)) {
        init = true;
        moov = {std::uint64_t(offset), length};
      }
      if (!std::memcmp(box.data() + 4, "mdat", 4))
        fragment = -1;
      offset += length;
    }
    if (fragment >= 0)
      extent = fragment;
    if (!init) {
      error = "this recording is incomplete: its initialization metadata is "
              "missing";
      if (refusal)
        *refusal = MediaRefusalClass::MissingInitialization;
      return false;
    }
    return true;
  }
};
std::string LibavformatCursor::runtimeDescription() {
  std::string text = "libavformat=" AV_STRINGIFY(LIBAVFORMAT_VERSION)
                     " loading=lazy protocols=file demuxers=";
  for (const char *name : kRequiredDemuxers) {
    if (name != kRequiredDemuxers[0])
      text += ',';
    text += name;
  }
  return text;
}

std::string LibavformatCursor::runtimeFailure() {
  Impl runtime;
  std::string error;
  runtime.load(error);
  return error;
}
bool LibavformatCursor::requiresExactDemuxTimeline(const std::filesystem::path& path, CancellationToken cancellation) {
  return Impl::needsRouting(path,cancellation);
}
LibavformatCursor::LibavformatCursor() = default;
LibavformatCursor::~LibavformatCursor() = default;
LibavformatCursor::LibavformatCursor(LibavformatCursor &&) noexcept = default;
bool LibavformatCursor::open(const std::filesystem::path &path,
                             const std::atomic<bool> &cancellation,
                             std::string &error, MediaRefusalClass *refusal) {
  return open(
      path,
      CancellationToken{&cancellation,
                   [](const void *value) noexcept {
                     return static_cast<const std::atomic<bool> *>(value)->load(
                         std::memory_order_acquire);
                   }},
      error, refusal);
}
bool LibavformatCursor::open(const std::filesystem::path &path,
                             CancellationToken cancellation, std::string &error,
                             MediaRefusalClass *refusal, bool tables) {
  // Opened means impl_ is set: a failed open leaves the cursor closed.
  impl_.reset();
  auto opening = std::make_unique<Impl>();
  auto &s = *opening;
  s.cancellation = cancellation;
  if (s.cancelled()) {
    error = "LibavformatCancelled";
    return false;
  }
  s.fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  const auto identity = s.fd < 0 ? std::nullopt : FileIdentity::of(s.fd);
  if (!identity) {
    error = "LibavformatLocalFileRequired";
    return false;
  }
  s.identity = *identity;
  s.extent = std::int64_t(identity->size);
  if (!s.inspectTail(error, refusal) || !s.load(error))
    return false;
  if (tables && s.fragmented) {
    Impl::Bytes file(s);
    const Impl::Buffer memory(kIoBytes);
    fmp4::Window window(file, memory.span());
    if (fmp4::readMovie(window, s.moov, s.movie.emplace()) != fmp4::Status::Ok)
      s.movie.reset();
  }
  auto *buffer =
      static_cast<unsigned char *>(avcodec::api().av_mallocz(kIoBytes));
  s.io = s.api.avio_alloc_context(buffer, kIoBytes, 0, &s, &Impl::readBytes,
                                  nullptr, &Impl::seekBytes);
  if (!s.io) {
    avcodec::api().av_free(buffer);
    error = "LibavformatIoAllocation";
    return false;
  }
  s.format = s.api.avformat_alloc_context();
  if (!s.format) {
    error = "LibavformatContextAllocation";
    return false;
  }
  s.format->io_open = &Impl::rejectExternalIo;
  s.format->pb = s.io;
  s.format->flags |= AVFMT_FLAG_CUSTOM_IO;
  // Otherwise it reads every moof now and keeps an entry for every sample.
  if (s.movie)
    s.format->flags |= AVFMT_FLAG_IGNIDX;
  s.format->interrupt_callback = {&Impl::interrupt, &s};
  s.format->probesize = kProbeBytes;
  s.format->max_analyze_duration = 2 * AV_TIME_BASE;
  s.format->max_probe_packets = 256;
  s.format->max_streams = 32;
  s.format->max_index_size = kIndexBytes;
  s.format->max_picture_buffer = kPacketBytes;
  s.ioBudget = 4 * kProbeBytes;
  s.ioFault = Impl::IoFault::None;
  if (s.api.avformat_open_input(&s.format, nullptr, nullptr, nullptr) < 0 ||
      s.api.avformat_find_stream_info(s.format, nullptr) < 0) {
    if (s.cancelled()) {
      error = "LibavformatCancelled";
      return false;
    }
    switch (s.ioFault) {
      case Impl::IoFault::Budget: error = "LibavformatProbeLimit"; break;
      case Impl::IoFault::FileChanged:
      case Impl::IoFault::None: error = "LibavformatProbeFailed"; break;
    }
    return false;
  }
  if (tables && std::string_view(s.format->iformat->name) == "flv") {
    Impl::Bytes file(s);
    std::array<std::byte, 16> memory;
    fmp4::Window window(file, memory);
    s.flv = flv::firstTag(window);
  }
  s.packet = avcodec::api().av_packet_alloc();
  if (!s.packet) {
    error = "LibavformatPacketAllocation";
    return false;
  }
  impl_ = std::move(opening);
  return true;
}
LibavformatCursor::Read LibavformatCursor::read(Packet &out,
                                                std::string &error) {
  out = {};
  if (!impl_) {
    error = "LibavformatCursorNotOpen";
    return Read::Failed;
  }
  auto &s = *impl_;
  if (s.cancelled())
    return Read::Cancelled;
  if (s.tables)
    return readTables(out, error);
  if (s.unfit) {
    s.failUnfit(error);
    return Read::Failed;
  }
  if (!s.sameFile()) {
    error = "LibavformatFileChanged";
    return Read::Failed;
  }
  s.ioBudget = kProbeBytes;
  s.ioFault = Impl::IoFault::None;
  avcodec::api().av_packet_unref(s.packet);
  const int rc = s.api.av_read_frame(s.format, s.packet);
  if (s.cancelled())
    return Read::Cancelled;
  if (rc == AVERROR_EOF)
    return Read::End;
  if (rc < 0) {
    switch (s.ioFault) {
      case Impl::IoFault::FileChanged: error = "LibavformatFileChanged"; break;
      case Impl::IoFault::Budget: error = "LibavformatReadBudget"; break;
      case Impl::IoFault::None: error = "LibavformatPacketReadFailed"; break;
    }
    return Read::Failed;
  }
  const auto &p = *s.packet;
  if (p.stream_index < 0 || unsigned(p.stream_index) >= s.format->nb_streams ||
      p.size <= 0 || unsigned(p.size) > kPacketBytes) {
    error = "LibavformatPacketLimit";
    return Read::Failed;
  }
  const auto tb = s.format->streams[p.stream_index]->time_base;
  auto stamp = [&](std::int64_t value, MediaTime &result) {
    if (value == AV_NOPTS_VALUE)
      return true;
    const auto exact = avcodecExactTime(value, tb.num, tb.den);
    if (!exact)
      return false;
    result = *exact;
    return true;
  };
  if (!stamp(p.pts, out.pts) || !stamp(p.dts, out.dts) ||
      (p.duration > 0 && !stamp(p.duration, out.duration))) {
    error = "LibavformatTimestampUnrepresentable";
    return Read::Failed;
  }
  // Matroska stores presentation times only, and libavformat's Matroska
  // demuxer copies each block's presentation time into dts, which is not a
  // decode order once frames reorder. Native Matroska carriage never invents
  // a decode timestamp either; VideoToolbox decodes in storage order.
  if (std::strstr(s.format->iformat->name, "matroska"))
    out.dts = {};
  out.stream = p.stream_index;
  out.key = p.flags & AV_PKT_FLAG_KEY;
  out.corrupt = p.flags & AV_PKT_FLAG_CORRUPT;
  out.bytes = {reinterpret_cast<const std::byte *>(p.data),
               std::size_t(p.size)};
  out.size = out.bytes.size();
  for (int i = 0; i < p.side_data_elems; ++i) {
    const auto &data = p.side_data[i];
    if (data.type == AV_PKT_DATA_SKIP_SAMPLES && data.size >= 10) {
      auto little = [](const unsigned char *b) {
        return std::uint32_t(b[0]) | (std::uint32_t(b[1]) << 8) |
               (std::uint32_t(b[2]) << 16) | (std::uint32_t(b[3]) << 24);
      };
      out.skipStart = little(data.data);
      out.skipEnd = little(data.data + 4);
    }
    if (data.type == AV_PKT_DATA_ENCRYPTION_INFO ||
        data.type == AV_PKT_DATA_ENCRYPTION_INIT_INFO) {
      error = "this file requires a decryption key WAM does not have";
      return Read::Failed;
    }
    if (data.type == AV_PKT_DATA_NEW_EXTRADATA) {
      error = "LibavformatConfigurationChanged";
      return Read::Failed;
    }
  }
  return Read::Packet;
}
// Times are libavformat's: the container's, moved by what the edit list moves
// them, which the scan learned from libavformat's first packet of the stream.
LibavformatCursor::Read LibavformatCursor::readTables(Packet &out, std::string &error) {
  auto &s = *impl_;
  auto &t = *s.tables;
  auto &sample = t.sample;
  switch (t.next(s.cancellation)) {
  case fmp4::Status::Ok: break;
  case fmp4::Status::End: return Read::End;
  case fmp4::Status::Cancelled: return Read::Cancelled;
  case fmp4::Status::ReadFailed:
    if (s.cancelled())
      return Read::Cancelled;
    error = s.readFault();
    return Read::Failed;
  default: s.failUnfit(error); return Read::Failed;
  }
  if (sample.size > kPacketBytes) {
    error = "LibavformatPacketLimit";
    return Read::Failed;
  }
  if (!t.playing) {
    auto &lane = t.found.lanes[sample.lane];
    if (lane.starts.empty()) {
      const auto &first = t.first[sample.lane];
      const auto decodeShift = __int128(first.dts) - sample.decodeTime;
      const auto presentationShift =
          __int128(first.pts) - sample.decodeTime - sample.compositionOffset;
      // libavformat names an FLV's packets by their tags.
      const auto position = t.found.flv ? t.start().offset + 4 : sample.offset;
      // It states no durations either. libavformat makes one up for pictures,
      // always the same, and none for sound.
      const bool timed = t.found.flv ? first.duration <= INT32_MAX && first.duration >= !lane.audio
                                     : first.duration == sample.duration;
      if (first.position != std::int64_t(position) || first.size != int(sample.size) ||
          !timed || first.key != sample.key ||
          presentationShift < decodeShift || decodeShift < INT64_MIN / 4 ||
          presentationShift > INT64_MAX / 4) {
        s.failUnfit(error);
        return Read::Failed;
      }
      lane.decodeShift = std::int64_t(decodeShift);
      lane.presentationShift = std::int64_t(presentationShift);
      lane.skipStart = first.skipStart;
      if (t.found.flv)
        lane.duration = std::uint32_t(first.duration);
    }
    // libavformat delays a whole track by its most negative offset. It has seen
    // those of the first fragment only.
    if (lane.decodeShift > lane.presentationShift + sample.compositionOffset) {
      s.failUnfit(error);
      return Read::Failed;
    }
    if (sample.key && !lane.audio && t.h264LengthBytes != 0 && !t.startsDecode()) {
      s.failUnfit(error);
      return Read::Failed;
    }
    if (sample.opensFragment)
      lane.starts.push_back(t.start());
    lane.largestSample = std::max(lane.largestSample, sample.size);
  }
  const auto &lane = t.playing ? *t.playing : t.found.lanes[sample.lane];
  const auto unrepresentable = [&] {
    error = "LibavformatTimestampUnrepresentable";
    return Read::Failed;
  };
  const auto stamp = [&](__int128 value, MediaTime &result) {
    if (value <= INT64_MIN || value > INT64_MAX)
      return false;
    const auto exact =
        avcodecExactTime(std::int64_t(value), 1, std::int32_t(lane.track.timescale));
    if (exact)
      result = *exact;
    return exact.has_value();
  };
  // To reduce a time costs more than the rest of this, and two of the three
  // are mostly known already.
  const auto decoded = __int128(sample.decodeTime) + lane.decodeShift;
  const auto shown =
      __int128(sample.decodeTime) + sample.compositionOffset + lane.presentationShift;
  auto &duration = t.duration[sample.lane];
  const auto ticks = lane.duration != 0 ? lane.duration : sample.duration;
  if (duration.ticks != ticks) {
    duration.ticks = ticks;
    if (ticks != 0 && !stamp(ticks, duration.time))
      return unrepresentable();
  }
  out.duration = duration.time;
  if (!stamp(decoded, out.dts))
    return unrepresentable();
  out.pts = out.dts;
  if (shown != decoded && !stamp(shown, out.pts))
    return unrepresentable();
  out.stream = lane.stream;
  out.size = sample.size;
  out.key = sample.key;
  if (sample.decodeTime == (t.playing ? t.firstTime : lane.starts.front().decodeTime))
    out.skipStart = lane.skipStart;
  return !t.playing || load(out, error) ? Read::Packet
         : s.cancelled()                ? Read::Cancelled
                                        : Read::Failed;
}
bool LibavformatCursor::load(Packet &packet, std::string &error) {
  if (!packet.bytes.empty())
    return true;
  auto &t = *impl_->tables;
  const auto end = t.sample.offset + t.sample.size;
  const auto *bytes = t.media.at(t.sample.offset, t.sample.size,
                                 t.playing ? end + std::visit([](const auto &w) {
                                   return w.contiguousAfter(kIoBytes);
                                 }, t.walk) : end);
  if (bytes == nullptr) {
    error = impl_->readFault();
    return false;
  }
  packet.bytes = {bytes, t.sample.size};
  return true;
}
static std::array<flv::Kind, flv::Walk::kLanes>
flvKinds(const LibavformatCursor::Fragments &found) {
  std::array<flv::Kind, flv::Walk::kLanes> kinds{};
  for (std::size_t i = 0; i < found.lanes.size(); ++i)
    kinds[i] = found.lanes[i].audio ? flv::Kind::Aac : flv::Kind::Avc;
  return kinds;
}
void LibavformatCursor::beginScan(unsigned stream, std::optional<unsigned> other) {
  keepOnly(stream, other);
  if (!impl_ || !(impl_->movie || impl_->flv))
    return;
  auto &s = *impl_;
  s.unfit = true; // until every stream has proved otherwise
  Fragments found{std::uint64_t(s.extent), s.flv != 0, {}};
  std::array<fmp4::Track, fmp4::Walk::kLanes> tracks{};
  std::uint8_t h264LengthBytes = 0;
  for (const auto index : {std::optional(stream), other}) {
    if (!index || (found.lanes.size() == 1 && *index == stream))
      continue;
    const auto &entry = *s.format->streams[*index];
    const fmp4::Track tags{std::uint32_t(entry.id), 1000, 0, 0, 0};
    const auto *track = s.flv ? &tags : s.movie->find(std::uint32_t(entry.id));
    const bool audio = entry.codecpar->codec_type == AVMEDIA_TYPE_AUDIO;
    if (s.flv && !audio && entry.codecpar->codec_id != AV_CODEC_ID_H264)
      return;
    // Other sound codecs are judged by the bytes of every packet.
    if (!track || entry.time_base.num != 1 ||
        entry.time_base.den != std::int32_t(track->timescale) ||
        (audio && entry.codecpar->codec_id != AV_CODEC_ID_AAC))
      return;
    if (entry.codecpar->codec_id == AV_CODEC_ID_H264) {
      const auto *avcc = entry.codecpar->extradata;
      if (entry.codecpar->extradata_size < 7 || avcc[0] != 1)
        return;
      h264LengthBytes = std::uint8_t((avcc[4] & 3) + 1);
    }
    tracks[found.lanes.size()] = *track;
    found.lanes.push_back({*index, *track, 0, 0, 0, audio, 0, 0, {}});
  }
  std::array<Impl::Tables::First, fmp4::Walk::kLanes> first{};
  std::size_t missing = found.lanes.size();
  s.unfit = false; // for read(), which these packets still come from
  for (unsigned count = 0; missing != 0; ++count) {
    Packet packet;
    std::string ignored;
    if (count == 4096 || read(packet, ignored) != Read::Packet) {
      s.unfit = true;
      return;
    }
    const auto lane = std::size_t(packet.stream == found.lanes[0].stream ? 0 : 1);
    const auto &p = *s.packet;
    if (first[lane].position >= 0)
      continue;
    if (p.pos < 0 || p.pts == AV_NOPTS_VALUE || p.dts == AV_NOPTS_VALUE || packet.skipEnd) {
      s.unfit = true;
      return;
    }
    first[lane] = {p.pts, p.dts, p.duration, p.pos, p.size, packet.skipStart, packet.key};
    --missing;
  }
  if (s.flv)
    s.tables = std::make_unique<Impl::Tables>(
        s, s.flv, std::span<const flv::Kind>(flvKinds(found)).first(found.lanes.size()), false);
  else
    s.tables = std::make_unique<Impl::Tables>(
        s, s.moov.offset + s.moov.size, std::span(tracks).first(found.lanes.size()), &*s.movie,
        kPacketBytes);
  s.tables->first = first;
  s.tables->h264LengthBytes = h264LengthBytes;
  s.tables->found = std::move(found);
}
bool LibavformatCursor::needsLibavformat() const noexcept { return impl_ && impl_->unfit; }
std::unique_ptr<LibavformatCursor::Fragments> LibavformatCursor::takeFragments() {
  if (!impl_ || !impl_->tables || impl_->tables->playing || impl_->unfit)
    return nullptr;
  return std::make_unique<Fragments>(std::move(impl_->tables->found));
}
std::unique_ptr<LibavformatCursor::Fragments> LibavformatCursor::fragmentsSoFar() const {
  return std::make_unique<Fragments>(impl_->tables->found);
}
void LibavformatCursor::addFragments(Fragments &known) const {
  const auto &found = impl_->tables->found;
  for (std::size_t i = 0; i < known.lanes.size(); ++i) {
    auto &starts = known.lanes[i].starts;
    const auto &all = found.lanes[i].starts;
    starts.insert(starts.end(), all.begin() + std::ptrdiff_t(starts.size()), all.end());
  }
}
bool LibavformatCursor::readEnds(MediaTime &pictureEnd, MediaTime &lastSound) {
  if (!impl_ || !impl_->tables || !impl_->flv || impl_->unfit)
    return false;
  auto &t = *impl_->tables;
  const auto kinds = flvKinds(t.found);
  flv::Ends ends;
  if (flv::readEnds(t.media, impl_->flv, t.file.size(),
                    std::span(kinds).first(t.found.lanes.size()), ends) != fmp4::Status::Ok)
    return false;
  for (const auto &lane : t.found.lanes) {
    const auto shown = lane.audio ? ends.sound : ends.picture;
    if (lane.starts.empty() || shown == INT64_MIN)
      return false;
    const auto time = avcodecExactTime(shown + (lane.audio ? 0 : lane.duration), 1,
                                       std::int32_t(lane.track.timescale));
    if (!time || lane.decodeShift != 0 || lane.presentationShift != 0)
      return false;
    (lane.audio ? lastSound : pictureEnd) = *time;
  }
  return true;
}
std::unique_ptr<const LibavformatCursor::Fragments> LibavformatCursor::statedKeyPictures() const {
  const auto &s = *impl_;
  const auto &lanes = s.tables->found.lanes;
  const auto pictures = std::find_if(lanes.begin(), lanes.end(), [](const auto &l) { return !l.audio; });
  if (!s.flv || pictures == lanes.end() || pictures->starts.empty())
    return nullptr;
  auto stated = std::make_unique<Fragments>(Fragments{std::uint64_t(s.extent), true, {*pictures}});
  auto &starts = stated->lanes.front().starts;
  starts.resize(1);
  auto *stream = s.format->streams[pictures->stream];
  const int count = s.api.avformat_index_get_entries_count(stream);
  for (int i = 0; i < count; ++i) {
    const auto *entry = s.api.avformat_index_get_entry(stream, i);
    // It names the tag, a walk begins at the size before it.
    if (entry && (entry->flags & AVINDEX_KEYFRAME) && entry->timestamp > starts.back().decodeTime &&
        entry->pos > std::int64_t(starts.back().offset) + 4)
      starts.push_back({std::uint64_t(entry->pos) - 4, entry->timestamp, 0});
  }
  return starts.size() > 1 ? std::move(stated) : nullptr;
}
void LibavformatCursor::continueAlone(CancellationToken cancellation) {
  impl_->cancellation = cancellation;
  impl_->closeLibavformat();
}
bool LibavformatCursor::open(const std::filesystem::path &path, CancellationToken cancellation,
                             const Fragments &fragments, unsigned stream, std::string &error) {
  impl_.reset();
  const auto lane = std::find_if(fragments.lanes.begin(), fragments.lanes.end(),
                                 [&](const auto &candidate) { return candidate.stream == stream; });
  auto opening = std::make_unique<Impl>();
  auto &s = *opening;
  s.cancellation = cancellation;
  s.fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  const auto identity = s.fd < 0 ? std::nullopt : FileIdentity::of(s.fd);
  if (!identity || lane == fragments.lanes.end() || lane->starts.empty()) {
    error = "LibavformatLocalFileRequired";
    return false;
  }
  s.identity = *identity;
  s.extent = std::int64_t(fragments.extent);
  const auto begin = lane->starts.front().offset;
  if (fragments.flv) {
    const auto kind = lane->audio ? flv::Kind::Aac : flv::Kind::Avc;
    s.tables = std::make_unique<Impl::Tables>(s, begin, std::span(&kind, 1), true);
  } else {
    s.tables = std::make_unique<Impl::Tables>(
        s, begin, std::span(&lane->track, 1), nullptr,
        std::max<std::size_t>(lane->largestSample, kIoBytes));
  }
  s.tables->playing = &*lane;
  s.tables->firstTime = lane->starts.front().decodeTime;
  impl_ = std::move(opening);
  return true;
}
const char* LibavformatCursor::formatName() const noexcept {
  return impl_ && impl_->format && impl_->format->iformat ? impl_->format->iformat->name : "";
}
bool LibavformatCursor::seek(unsigned stream, MediaTime target,
                             std::string &error) {
  if (!impl_) {
    error = "LibavformatCursorNotOpen";
    return false;
  }
  auto &s = *impl_;
  if (s.tables && s.tables->playing) {
    const auto &lane = *s.tables->playing;
    const auto tick = mediaTimeToTicks(target, lane.track.timescale, 1, TickRounding::Floor);
    const auto time = tick ? __int128(*tick) - lane.decodeShift : __int128(INT64_MIN);
    if (stream != lane.stream || time <= INT64_MIN || time > INT64_MAX) {
      error = "LibavformatSeekTarget";
      return false;
    }
    const auto status = std::visit([&](auto &walk) {
      return walk.seek(lane.starts, std::int64_t(time), lane.presentationShift - lane.decodeShift,
                       s.cancellation);
    }, s.tables->walk);
    if (status == fmp4::Status::Ok)
      return true;
    error = s.cancelled()                            ? "LibavformatCancelled"
            : status == fmp4::Status::ReadFailed ? s.readFault()
                                                     : "LibavformatSeekFailed";
    return false;
  }
  if (stream >= streamCount() || !target.valid()) {
    error = "LibavformatSeekTarget";
    return false;
  }
  if (s.cancelled()) {
    error = "LibavformatCancelled";
    return false;
  }
  const auto tb = s.format->streams[stream]->time_base;
  if (tb.num <= 0 || tb.den <= 0) {
    error = "LibavformatSeekTimeBase";
    return false;
  }
  const auto tick = mediaTimeToTicks(target, tb.den, tb.num, TickRounding::Floor);
  if (!tick) {
    error = "LibavformatSeekUnrepresentable";
    return false;
  }
  s.ioBudget = 4 * kProbeBytes;
  s.ioFault = Impl::IoFault::None;
  avcodec::api().av_packet_unref(s.packet);
  if (s.api.av_seek_frame(s.format, stream, *tick,
                          AVSEEK_FLAG_BACKWARD) < 0) {
    error = "LibavformatSeekFailed";
    return false;
  }
  return true;
}
void LibavformatCursor::keepOnly(unsigned stream,
                                 std::optional<unsigned> other) noexcept {
  for (unsigned i = 0; i < streamCount(); ++i)
    impl_->format->streams[i]->discard =
        i == stream || i == other ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
}
std::uint64_t LibavformatCursor::trackNumber(unsigned i) const noexcept {
  for (unsigned each = 0; each < streamCount(); ++each) {
    const auto &s = *impl_->format->streams[each];
    const auto type = s.codecpar->codec_type;
    if (s.id <= 0 && (type == AVMEDIA_TYPE_AUDIO || (type == AVMEDIA_TYPE_VIDEO &&
                                                     !(s.disposition & AV_DISPOSITION_ATTACHED_PIC))))
      return i + 1U;
  }
  return i < streamCount() ? static_cast<std::uint64_t>(impl_->format->streams[i]->id) : 0;
}
FileIdentity LibavformatCursor::identity() const noexcept {
  return impl_ ? impl_->identity : FileIdentity{};
}
unsigned LibavformatCursor::streamCount() const noexcept {
  return impl_ && impl_->format ? impl_->format->nb_streams : 0;
}
LibavformatCursor::Stream LibavformatCursor::stream(unsigned i) const noexcept {
  if (i >= streamCount())
    return {};
  const auto &s = *impl_->format->streams[i];
  const auto &p = *s.codecpar;
  Stream out;
  out.codecId = p.codec_id;
  out.containerTrackId = s.id;
  out.video = p.codec_type == AVMEDIA_TYPE_VIDEO;
  out.audio = p.codec_type == AVMEDIA_TYPE_AUDIO;
  out.attached = s.disposition & AV_DISPOSITION_ATTACHED_PIC;
  out.defaultTrack = s.disposition & AV_DISPOSITION_DEFAULT;
  out.unsupportedMetadata =
      (p.sample_aspect_ratio.num > 0 && p.sample_aspect_ratio.den > 0 &&
       p.sample_aspect_ratio.num != p.sample_aspect_ratio.den) ||
      (p.field_order != AV_FIELD_UNKNOWN &&
       p.field_order != AV_FIELD_PROGRESSIVE) ||
      p.nb_coded_side_data != 0 ||
      // MP4/QuickTime chapters (a chapter text track or Nero chpl) only
      // navigate; elsewhere (Matroska ordered editions) chapters can change
      // the presentation, which libavformat does not apply.
      (impl_->format->nb_chapters != 0 &&
       !std::strstr(impl_->format->iformat->name, "mov"));
  out.primaries = p.color_primaries;
  out.transfer = p.color_trc;
  out.matrix = p.color_space;
  out.fullRange = p.color_range == AVCOL_RANGE_JPEG;
  out.rangeSpecified = p.color_range != AVCOL_RANGE_UNSPECIFIED;
  out.width = std::max(0, p.width);
  out.height = std::max(0, p.height);
  out.rate = std::max(0, p.sample_rate);
  out.channels = std::max(0, p.ch_layout.nb_channels);
  out.frameSize = std::max(0, p.frame_size);
  out.blockAlign = static_cast<unsigned>(std::max(0, p.block_align));
  out.bitRate = std::max<std::int64_t>(0, p.bit_rate);
  out.timeBase = avcodecExactTime(1, s.time_base.num, s.time_base.den)
                     .value_or(MediaTime{});
  out.start = avcodecExactTime(s.start_time, s.time_base.num, s.time_base.den)
                  .value_or(MediaTime{});
  out.duration = avcodecExactTime(s.duration, s.time_base.num, s.time_base.den)
                     .value_or(MediaTime{});
  if (p.extradata_size > 0)
    out.extradata = {reinterpret_cast<const std::byte *>(p.extradata),
                     std::size_t(p.extradata_size)};
  return out;
}
std::string LibavformatCursor::streamTag(unsigned i, const char *key) const {
  if (i >= streamCount())
    return {};
  const AVDictionaryEntry *entry =
      impl_->api.av_dict_get(impl_->format->streams[i]->metadata, key, nullptr, 0);
  return entry && entry->value ? std::string(entry->value) : std::string();
}
const char *LibavformatCursor::codecName(unsigned i) const noexcept {
  const auto id = stream(i).codecId;
  switch (id) {
  case AV_CODEC_ID_HEVC:
    return "hevc";
  case AV_CODEC_ID_H264:
    return "h264";
  case AV_CODEC_ID_MPEG4:
    return "mpeg4";
  case AV_CODEC_ID_AAC:
    return "aac";
  case AV_CODEC_ID_OPUS:
    return "opus";
  case AV_CODEC_ID_VORBIS:
    return "vorbis";
  case AV_CODEC_ID_THEORA:
    return "theora";
  case AV_CODEC_ID_WMV2:
    return "wmv2";
  case AV_CODEC_ID_WMV3:
    return "wmv3";
  case AV_CODEC_ID_WMAV2:
    return "wmav2";
  case AV_CODEC_ID_MPEG2VIDEO:
    return "mpeg2video";
  default:
    return "unmapped codec";
  }
}
} // namespace wam::media
