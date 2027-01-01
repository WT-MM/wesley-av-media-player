// bench <scratch file> <name>=<implementation>...
//
// Playback per second of film, from a file in the page cache; and a film of two
// hours, whose seeks go to the disk. Instructions and cycles are those of one
// thread with the kernel's share, the smallest of several runs.
#include "../harness/harness.hpp"
#include "damage.hpp"
#include "seam.hpp"

#include <fcntl.h>
#include <libproc.h>
#include <sys/mman.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>

extern "C" {
#include <libavformat/avformat.h>
}
extern "C" int thread_selfcounts(int kind, void* buffer, std::size_t size);

namespace {

using namespace tsr;

[[noreturn]] void giveUp(const std::string& what) {
  std::fprintf(stderr, "bench: %s\n", what.c_str());
  std::exit(1);
}

struct Spent {
  double minstr{0}, mcycles{0}, reads{0}, kib{0}, disk{0}, ms{0};
};

std::uint64_t diskBytes() {
  rusage_info_v4 usage{};
  ::proc_pid_rusage(::getpid(), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&usage));
  return usage.ri_diskio_bytesread;
}

template <typename Body>
Spent spend(const Body& body) {
  std::uint64_t before[2]{};
  std::uint64_t after[2]{};
  const std::uint64_t disk = diskBytes();
  const auto start = std::chrono::steady_clock::now();
  thread_selfcounts(1, before, sizeof before);
  body();
  thread_selfcounts(1, after, sizeof after);
  const std::chrono::duration<double, std::milli> time = std::chrono::steady_clock::now() - start;
  return {static_cast<double>(after[0] - before[0]) / 1e6, static_cast<double>(after[1] - before[1]) / 1e6, 0, 0,
          static_cast<double>(diskBytes() - disk) / 1024, time.count()};
}

// A file that counts what is asked of it; a film repeated to any length, each
// time with later clocks.
class Counted final : public SeekableByteReader {
 public:
  Counted(const char* path, std::uint64_t size, std::uint64_t repeats, std::uint64_t ticks, const Film* film)
      : file_(::open(path, O_RDONLY)), size_(size), repeats_(repeats), ticks_(ticks) {
    if (file_ < 0) giveUp("no scratch file");
    map_ = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, file_, 0);
    if (film == nullptr) return;
    for (const auto at : film->clocks) fields_.push_back({at, true});
    for (const auto at : film->stamps) fields_.push_back({at, false});
    std::sort(fields_.begin(), fields_.end(), [](const Field& a, const Field& b) { return a.at < b.at; });
  }
  ~Counted() override {
    ::munmap(map_, size_);
    ::close(file_);
  }
  std::uint64_t size() const noexcept override { return size_ * repeats_; }
  bool readAt(std::uint64_t offset, std::span<std::byte> into) noexcept override {
    if (offset > size() || into.size() > size() - offset) return false;
    ++reads;
    bytes += into.size();
    while (!into.empty()) {
      const std::uint64_t round = offset / size_;
      const std::uint64_t at = offset % size_;
      const std::size_t take = std::min<std::uint64_t>(into.size(), size_ - at);
      if (::pread(file_, into.data(), take, static_cast<off_t>(at)) != static_cast<ssize_t>(take)) return false;
      if (round > 0) later(at, into.first(take), round * ticks_);
      into = into.subspan(take);
      offset += take;
    }
    return true;
  }
  void forget() const {
    if (::msync(map_, size_, MS_INVALIDATE) != 0) giveUp("msync");
    const auto page = static_cast<std::size_t>(::getpagesize());
    std::vector<char> pages(size_ / page + 1);
    ::mincore(map_, size_, pages.data());
    if (std::count_if(pages.begin(), pages.end(), [](char bits) { return (bits & MINCORE_INCORE) != 0; }) > 64) giveUp("the scratch file stays in the page cache");
  }

  std::uint64_t reads{0};
  std::uint64_t bytes{0};

 private:
  struct Field {
    std::uint64_t at;
    bool pcr;
  };
  void later(std::uint64_t at, std::span<std::byte> into, std::uint64_t by) const {
    auto field = std::lower_bound(fields_.begin(), fields_.end(), at > 5 ? at - 5 : 0, [](const Field& f, std::uint64_t value) { return f.at < value; });
    for (; field != fields_.end() && field->at < at + into.size(); ++field) {
      // A field on the edge of a read is patched in a copy of the whole.
      std::byte whole[5];
      if (::pread(file_, whole, 5, static_cast<off_t>(field->at)) != 5) continue;
      addTo(whole, field->pcr, by);
      for (std::uint64_t i = 0; i < 5; ++i) if (field->at + i >= at && field->at + i < at + into.size()) into[field->at + i - at] = whole[i];
    }
  }
  int file_;
  std::uint64_t size_;
  std::uint64_t repeats_;
  std::uint64_t ticks_;
  void* map_{nullptr};
  std::vector<Field> fields_;
};

struct Named {
  std::string name;
  std::unique_ptr<trial::Library> library;
  Implementation* code;
};

std::uint64_t sink{0};

// Both lanes in the order in which the app pulls them, to the end.
std::size_t play(Lanes& lanes) {
  MediaTime order[2]{};
  bool ended[2]{};
  std::size_t units = 0;
  while (!(ended[0] && ended[1])) {
    const bool video = ended[0] || (!ended[1] && compareMediaTime(order[1], order[0]) != MediaTimeOrder::Greater);
    Unit unit;
    const Got got = lanes.next(video, unit, {});
    if (got == Got::End) {
      ended[video ? 1 : 0] = true;
      continue;
    }
    if (got != Got::Unit) giveUp("playback failed: " + lanes.message);
    sink += unit.bytes.size();
    order[video ? 1 : 0] = video ? unit.decode : unit.presentation;
    ++units;
  }
  return units;
}

// What cannot be left out: every byte read once, every packet's PID looked at,
// the two streams put together, start codes found once, one copy to the decoder.
void floorPlay(const char* path, unsigned stride, bool prefixes) {
  const int file = ::open(path, O_RDONLY);
  std::vector<std::byte> window(64U << 10U);
  Bytes stream[2];
  Bytes block;
  for (auto& one : stream) one.reserve(4U << 20U);
  block.resize(4U << 20U);
  std::uint64_t at = 0;
  const std::size_t head = stride == 192 ? 4 : 0;
  const auto finish = [&](int lane) {
    const Bytes& unit = stream[lane];
    std::size_t out = 0;
    if (lane == 0 && prefixes) {
      std::size_t from = 0;
      const auto copy = [&](std::size_t to) {
        if (to > from) std::memcpy(block.data() + out + 4, unit.data() + from, to - from);
        out += to - from + 4;
      };
      for (const std::byte* p = unit.data(); ; ) {
        p = static_cast<const std::byte*>(std::memchr(p, 1, static_cast<std::size_t>(unit.data() + unit.size() - p)));
        if (p == nullptr) break;
        const auto i = static_cast<std::size_t>(p - unit.data());
        ++p;
        if (i >= 2 && unit[i - 1] == std::byte{0} && unit[i - 2] == std::byte{0}) {
          if (from != 0) copy(i - 2);
          from = i + 1;
        }
      }
      copy(unit.size());
    } else {
      std::memcpy(block.data(), unit.data(), unit.size());
    }
    sink += out;
    stream[lane].clear();
  };
  for (;;) {
    const ssize_t count = ::pread(file, window.data(), window.size() / stride * stride, static_cast<off_t>(at));
    if (count <= 0) break;
    at += static_cast<std::uint64_t>(count);
    for (std::size_t i = head; i + 188 <= static_cast<std::size_t>(count); i += stride) {
      const std::byte* const packet = window.data() + i;
      const unsigned pid = std::to_integer<unsigned>(packet[1] & std::byte{0x1F}) << 8U | std::to_integer<unsigned>(packet[2]);
      if (pid != Film::kVideoPid && pid != Film::kAudioPid) continue;
      const int lane = pid == Film::kVideoPid ? 0 : 1;
      std::size_t skip = 4;
      if ((packet[3] & std::byte{0x20}) != std::byte{0}) skip += 1 + std::to_integer<std::size_t>(packet[4]);
      if ((packet[1] & std::byte{0x40}) != std::byte{0}) {
        if (!stream[lane].empty()) finish(lane);
        skip += 9 + std::to_integer<std::size_t>(packet[skip + 8]);
      }
      stream[lane].insert(stream[lane].end(), packet + skip, packet + 188);
    }
  }
  ::close(file);
}

std::size_t ffmpegPlay(const char* path) {
  AVFormatContext* context = nullptr;
  if (avformat_open_input(&context, path, nullptr, nullptr) < 0) giveUp("FFmpeg");
  AVPacket* packet = av_packet_alloc();
  std::size_t count = 0;
  while (av_read_frame(context, packet) >= 0) {
    ++count;
    av_packet_unref(packet);
  }
  av_packet_free(&packet);
  avformat_close_input(&context);
  return count;
}

std::string shown(double value) {
  char text[32];
  std::snprintf(text, sizeof text, value < 10 ? "%.2f" : value < 100 ? "%.1f" : "%.0f", value);
  return text;
}

void writeFilm(const char* path, const Film& film) {
  FILE* const file = std::fopen(path, "wb");
  if (file == nullptr || std::fwrite(film.file.data(), 1, film.file.size(), file) != film.file.size()) giveUp("cannot write the film");
  std::fclose(file);
}

template <typename Body>
Spent least(int times, const Body& body) {
  Spent best = spend(body);
  for (int i = 1; i < times; ++i) {
    const Spent next = spend(body);
    best.minstr = std::min(best.minstr, next.minstr);
    best.mcycles = std::min(best.mcycles, next.mcycles);
    best.ms = std::min(best.ms, next.ms);
  }
  return best;
}

double middle(std::vector<double> values, double part = 0.5) {
  std::sort(values.begin(), values.end());
  return values[static_cast<std::size_t>(part * static_cast<double>(values.size() - 1))];
}

std::unique_ptr<Asset> opened(Implementation& code, std::shared_ptr<SeekableByteReader> reader) {
  MediaRefusalClass error{};
  std::string message;
  auto asset = code.open(std::move(reader), {}, error, message);
  if (!asset) giveUp("refused: " + message);
  return asset;
}

void playback(const char* scratch, const std::vector<Named>& all) {
  struct Kind {
    const char* name;
    double megabits;
    MediaCodec codec;
    unsigned stride;
    unsigned programs;
  };
  const Kind kinds[]{{"2 Mbit/s H.264", 2, MediaCodec::H264, 188, 1},        {"8 Mbit/s H.264", 8, MediaCodec::H264, 188, 1},
                     {"15 Mbit/s MPEG-2", 15, MediaCodec::Mpeg2Video, 188, 1}, {"40 Mbit/s H.264, M2TS", 40, MediaCodec::H264, 192, 1},
                     {"80 Mbit/s HEVC", 80, MediaCodec::Hevc, 188, 1},         {"3 programs of 8 Mbit/s", 8, MediaCodec::H264, 188, 3}};
  for (const Kind& kind : kinds) {
    Recipe recipe;
    recipe.megabits = kind.megabits;
    recipe.codec = kind.codec;
    recipe.stride = kind.stride;
    recipe.programs = kind.programs;
    if (kind.megabits >= 80) recipe.audioBehind = 0.05;  // or the open finds no sound in the 4 MiB it looks at
    recipe.seconds = std::floor(std::min(20.0, 480 / (kind.megabits * kind.programs)));
    const auto film = std::make_unique<Film>(recipe);
    writeFilm(scratch, *film);
    std::vector<std::vector<std::string>> table{{std::string(kind.name) + ", per second", "Minstr", "Mcycles", "ms", "reads", "KiB read"}};
    const auto line = [&](const std::string& name, const Spent& spent, double reads, double kib) {
      const auto per = [&](double value) { return shown(value / recipe.seconds); };
      table.push_back({name, per(spent.minstr), per(spent.mcycles), per(spent.ms), reads == 0 ? "" : per(reads), kib == 0 ? "" : per(kib)});
    };
    for (const Named& one : all) {
      MediaRefusalClass error{};
      std::string message;
      const auto asset = one.code->open(scratch, error, message);
      if (!asset) giveUp(one.name + " refuses: " + message);
      const Spent spent = least(5, [&] { play(*asset->seek({0, 1}, MediaSeekMode::Accurate, {})); });
      const auto counted = std::make_shared<Counted>(scratch, film->file.size(), 1, 0, nullptr);
      const auto same = opened(*one.code, counted);
      const auto lanes = same->seek({0, 1}, MediaSeekMode::Accurate, {});
      counted->reads = counted->bytes = 0;
      play(*lanes);
      line(one.name, spent, static_cast<double>(counted->reads), static_cast<double>(counted->bytes) / 1024);
    }
    line("FFmpeg", least(3, [&] { ffmpegPlay(scratch); }), 0, 0);
    line("floor", least(5, [&] { floorPlay(scratch, kind.stride, kind.codec != MediaCodec::Mpeg2Video); }),
         static_cast<double>(film->file.size()) / 65'536, static_cast<double>(film->file.size()) / 1024);
    trial::printTable(table);
    std::printf("\n");
  }
}

// FFmpeg reading through the same counted film.
struct Stdio {
  Counted* film;
  std::int64_t at{0};
};
int ffmpegRead(void* opaque, std::uint8_t* into, int size) {
  auto& self = *static_cast<Stdio*>(opaque);
  const auto left = static_cast<std::int64_t>(self.film->size()) - self.at;
  const int take = static_cast<int>(std::min<std::int64_t>(size, left));
  if (take <= 0) return AVERROR_EOF;
  if (!self.film->readAt(static_cast<std::uint64_t>(self.at), {reinterpret_cast<std::byte*>(into), static_cast<std::size_t>(take)})) return AVERROR(EIO);
  self.at += take;
  return take;
}
std::int64_t ffmpegSeek(void* opaque, std::int64_t offset, int whence) {
  auto& self = *static_cast<Stdio*>(opaque);
  const auto size = static_cast<std::int64_t>(self.film->size());
  if (whence == AVSEEK_SIZE) return size;
  return self.at = (whence & ~AVSEEK_FORCE) == SEEK_CUR ? self.at + offset : (whence & ~AVSEEK_FORCE) == SEEK_END ? size + offset : offset;
}

// To the picture that a seek shows: the plan and the first unit of each lane.
void seeks(const char* scratch, const std::vector<Named>& all) {
  for (const double megabits : {8.0, 25.0}) {
    Recipe recipe;
    recipe.megabits = megabits;
    recipe.seconds = 480 / megabits;
    const auto film = std::make_unique<Film>(recipe);
    writeFilm(scratch, *film);
    const auto repeats = static_cast<std::uint64_t>(7200 / recipe.seconds);
    const auto ticksOf = static_cast<std::uint64_t>(recipe.seconds * kClock);
    std::vector<std::vector<std::string>> table{{"two hours of " + shown(megabits) + " Mbit/s, cold disk", "Minstr", "Mcycles", "ms", "worst ms", "reads", "KiB read", "KiB disk"}};
    const auto line = [&](const std::string& name, const std::vector<Spent>& runs) {
      std::vector<std::string> row{name};
      const auto column = [&](double Spent::* field, double part = 0.5) {
        std::vector<double> values;
        for (const Spent& run : runs) values.push_back(run.*field);
        row.push_back(shown(middle(values, part)));
      };
      column(&Spent::minstr);
      column(&Spent::mcycles);
      column(&Spent::ms);
      column(&Spent::ms, 1.0);
      column(&Spent::reads);
      column(&Spent::kib);
      column(&Spent::disk);
      table.push_back(row);
    };
    const auto run = [&](Counted& counted, const auto& body) {
      counted.forget();
      counted.reads = counted.bytes = 0;
      Spent spent = spend(body);
      spent.reads = static_cast<double>(counted.reads);
      spent.kib = static_cast<double>(counted.bytes) / 1024;
      return spent;
    };
    const auto target = [&](int i) { return MediaTime{static_cast<std::int64_t>((i * 2897 + 1291) % 7190) * 90'000 + 1234, 90'000}; };
    for (const Named& one : all) {
      std::vector<Spent> opens;
      std::vector<Spent> first;
      std::vector<Spent> later;
      for (int turn = 0; turn < 3; ++turn) {
        const auto counted = std::make_shared<Counted>(scratch, film->file.size(), repeats, ticksOf, film.get());
        std::unique_ptr<Asset> asset;
        opens.push_back(run(*counted, [&] { asset = opened(*one.code, counted); }));
        for (int i = 0; i < 15; ++i) {
          const Spent spent = run(*counted, [&] {
            const auto lanes = asset->seek(target(turn * 15 + i), MediaSeekMode::Accurate, {});
            Unit unit;
            if (!lanes || lanes->next(true, unit, {}) != Got::Unit || lanes->next(false, unit, {}) != Got::Unit) giveUp("seek failed");
          });
          (i == 0 ? first : later).push_back(spent);
        }
      }
      line(one.name + ": open", opens);
      line(one.name + ": first seek", first);
      line(one.name + ": later seeks", later);
    }
    {
      Counted counted(scratch, film->file.size(), repeats, ticksOf, film.get());
      Stdio stdio{&counted};
      AVFormatContext* context = avformat_alloc_context();
      context->pb = avio_alloc_context(static_cast<std::uint8_t*>(av_malloc(32768)), 32768, 0, &stdio, ffmpegRead, nullptr, ffmpegSeek);
      std::vector<Spent> opens{run(counted, [&] { if (avformat_open_input(&context, "film.ts", nullptr, nullptr) < 0 || avformat_find_stream_info(context, nullptr) < 0) giveUp("FFmpeg"); })};
      std::vector<Spent> later;
      AVPacket* packet = av_packet_alloc();
      const int video = av_find_best_stream(context, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
      for (int i = 0; i < 15; ++i) {
        later.push_back(run(counted, [&] {
          if (av_seek_frame(context, video, context->streams[video]->start_time + target(i).value, AVSEEK_FLAG_BACKWARD) < 0) giveUp("FFmpeg seek");
          bool found = false;
          while (!found && av_read_frame(context, packet) >= 0) {
            found = packet->stream_index == video && (packet->flags & AV_PKT_FLAG_KEY) != 0;
            av_packet_unref(packet);
          }
        }));
      }
      line("FFmpeg: open", opens);
      line("FFmpeg: seeks to a key frame", later);
      av_packet_free(&packet);
      avformat_close_input(&context);
    }
    trial::printTable(table);
    std::printf("\n");
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) giveUp("bench <scratch file> <name>=<implementation>...");
  av_log_set_level(AV_LOG_QUIET);
  std::vector<Named> all;
  for (int i = 2; i < argc; ++i) {
    const std::string argument = argv[i];
    const std::size_t equals = argument.find('=');
    Named named{argument.substr(0, equals), std::make_unique<trial::Library>(argument.substr(equals + 1)), nullptr};
    named.code = reinterpret_cast<Implementation* (*)()>(named.library->symbol("implementation"))();
    all.push_back(std::move(named));
  }
  const char* const only = std::getenv("ONLY");
  if (only == nullptr || *only == 'p') playback(argv[1], all);
  if (only == nullptr || *only == 's') seeks(argv[1], all);
  ::unlink(argv[1]);
  return sink == 0 ? 1 : 0;
}
