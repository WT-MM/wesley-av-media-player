// Stress check of WAMKit's HTTP range reader on its own: random reads over a
// file several times the cache cap, compared byte for byte with the file,
// while the cache never exceeds its cap and the process's resident memory
// stays bounded. Usage: wamkit_http_reader_test <url> <local copy> <cap bytes>
#import "platform/macos/native_http_reader.hpp"
#import <Foundation/Foundation.h>
#include <mach/mach.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <random>
#include <unistd.h>
#include <vector>

static std::uint64_t resident() {
  mach_task_basic_info_data_t info{};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count);
  return info.resident_size;
}

static void fail(const char* what) {
  std::fprintf(stderr, "http reader check failed: %s\n", what);
  std::exit(1);
}

int main(int argc, char** argv) {
  if (argc != 4) fail("usage: <url> <local copy> <cap bytes>");
  @autoreleasepool {
    const std::uint64_t cap = std::strtoull(argv[3], nullptr, 10);
    wam::macos::HttpReaderOptions options;
    options.maximumBufferBytes = cap;
    auto reader = wam::macos::HttpReader::create(argv[1], options, {});
    if (!reader || !reader->probe()) fail("probe");
    const int local = ::open(argv[2], O_RDONLY);
    const std::uint64_t size = reader->size();
    if (local < 0 || size < 4 * cap) fail("the file must be at least four times the cap");
    std::mt19937_64 random(20261129);
    std::vector<std::byte> got(256 << 10), want(256 << 10);
    std::uint64_t read = 0, peakResident = 0, baseline = 0;
    // Back-and-forth seeks: each read lands anywhere in the file.
    for (int i = 0; read < 6 * size; ++i) {
      const std::uint64_t length = 1 + random() % got.size();
      const std::uint64_t offset = random() % (size - length);
      if (!reader->readAt(offset, std::span(got).first(length))) fail("readAt");
      if (::pread(local, want.data(), length, off_t(offset)) != ssize_t(length)) fail("local read");
      if (std::memcmp(got.data(), want.data(), length) != 0) fail("bytes differ from the file");
      read += length;
      const auto status = reader->status();
      if (status.residentBytes > cap) fail("cache exceeded its cap");
      if (i == 50) baseline = resident();  // after the session and cache warm up
      if (i > 50) peakResident = std::max(peakResident, resident());
    }
    const auto status = reader->status();
    std::printf("read %llu bytes of a %llu-byte file through a %llu-byte cache: downloaded %llu in %llu requests, "
                "resident growth %lld bytes\n",
                read, size, cap, status.fetchedBytes, status.requests,
                (long long)(peakResident - baseline));
    if (status.fetchedBytes < 2 * size) fail("the cache never had to evict");
    // Bounded: well under the file size, which an unbounded cache would hold.
    if (peakResident > baseline + size / 4) fail("resident memory grew with the bytes read");
    std::printf("http reader stress passed\n");
  }
  return 0;
}
