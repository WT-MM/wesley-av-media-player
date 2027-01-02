// Chapter lists, read on every open of a Matroska or MP4 file: Matroska
// EditionEntry/ChapterAtom, the QuickTime chapter track (tref/'chap', then
// stsz/stco/stsc/stts), Nero's 'chpl' box, and the title sanitizer they share
// with audio track names. The input is a whole file, so the Matroska and MP4
// harnesses' corpora work here too.
#include "fuzz_support.hpp"

#include "media/chapters.hpp"
#include "media/matroska_subtitles.hpp"
#include "media/mp4_subtitles.hpp"

namespace {

using namespace wam::media;

void checkTitle(const std::string& title) {
  WAM_FUZZ_CHECK(title.size() <= chapters::kMaximumTitleBytes);
  for (std::size_t i = 0; i < title.size();) {
    const auto lead = static_cast<unsigned char>(title[i]);
    WAM_FUZZ_CHECK(lead >= 0x20 && lead != 0x7F);
    const std::size_t length = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
    WAM_FUZZ_CHECK(lead < 0x80 || (lead >= 0xC2 && lead <= 0xF4));
    WAM_FUZZ_CHECK(length <= title.size() - i);
    for (std::size_t k = 1; k < length; ++k)
      WAM_FUZZ_CHECK((static_cast<unsigned char>(title[i + k]) & 0xC0) == 0x80);
    i += length;
  }
}

void check(const chapters::ChapterLoad& load) {
  if (!load.ok || load.deferToEngine) WAM_FUZZ_CHECK(load.chapters.empty());
  WAM_FUZZ_CHECK(load.chapters.size() <= chapters::kMaximumChapters);
  std::int64_t previous = -1;
  for (const auto& chapter : load.chapters) {
    WAM_FUZZ_CHECK(chapter.startNanoseconds > previous);
    previous = chapter.startNanoseconds;
    checkTitle(chapter.title);
  }
  if (wam::fuzz::verbose())
    std::fprintf(stderr, "chapters: ok=%d defer=%d %zu\n", load.ok, load.deferToEngine,
                 load.chapters.size());
}

}  // namespace

WAM_FUZZ_TARGET(chapters) {
  const std::string_view bytes = wam::fuzz::asText({data, size});
  checkTitle(chapters::sanitizeTitle(bytes));
  wam::fuzz::MemoryReader reader({data, size});
  check(matroska::loadMatroskaChapters(reader));

  const auto memory = mp4::loadMp4ChaptersInMemory(bytes);
  check(memory);
  if (!memory.ok) return 0;
  // The app reads by path; both forms must agree.
  const auto path = wam::fuzz::stage("wam-fuzz-chapters", {data, size});
  const auto file = mp4::loadMp4Chapters(path);
  std::error_code ignored;
  std::filesystem::remove(path, ignored);
  WAM_FUZZ_CHECK(file.ok && file.chapters.size() == memory.chapters.size());
  for (std::size_t i = 0; i < file.chapters.size(); ++i) {
    WAM_FUZZ_CHECK(file.chapters[i].startNanoseconds == memory.chapters[i].startNanoseconds);
    WAM_FUZZ_CHECK(file.chapters[i].title == memory.chapters[i].title);
  }
  return 0;
}
