// check <oracle> <control> [seeds=<dir>]... [<implementation>]...
// check write=<dir>     writes the generated inputs as seeds for fuzz.cpp
//
// Proves the oracle against the generator's own record, today's code against
// the oracle, and the oracle's breaks against itself; then holds every given
// implementation to the oracle's exact stream. Exit status 0 means all of it.
#include "film.hpp"

namespace {

using namespace mkw;
using trial::Faults;
using trial::Match;

int failures{0};

void report(const std::string& who, const std::string& what, const std::string& found) {
  if (found.empty()) return;
  if (++failures <= 20) std::printf("  %s: %s: %s\n", who.c_str(), what.c_str(), found.c_str());
}

// Today's code validates a whole Cluster of a Segment before its first Block,
// and its lace reader looks up to 256 bytes ahead. Both can only end a faulty
// walk early (CONTRACT.md, "Today's code differs").
Match rule(bool control, const Case& input, const Faults& faults) {
  return control && (input.scope == MKW_SEGMENT_DATA || faults.badByte != trial::kNever)
             ? Match::MayStopEarly : Match::Exact;
}

struct Tally {
  std::uint64_t runs{0};
  std::uint64_t events{0};
  std::uint64_t ends[7]{};
};

using Visit = std::function<void(const Case&, const Faults&, bool resumes)>;

// Inputs that get every fault at every position.
class Everywhere {
 public:
  explicit Everywhere(std::size_t inputs, bool chargesAgain = false) : left_(inputs), chargesAgain_(chargesAgain) {}
  bool operator()(const Case& input) {
    const bool chosen = left_ > 0 && input.bytes.size() <= 260 &&
                        (!chargesAgain_ || input.limits.max_elements == kAppLimits.max_elements);
    left_ -= chosen ? 1 : 0;
    return chosen;
  }

 private:
  std::size_t left_;
  bool chargesAgain_;
};

void withFaults(const Case& input, std::uint64_t reads, bool everywhere, const Visit& visit) {
  visit(input, {}, false);
  for (const std::size_t largest : {1U, 3U, 7U}) visit(input, {.largestRead = largest}, false);
  if (!everywhere) return;
  for (std::uint64_t at = 0; at < input.bytes.size(); ++at) visit(input, {.badByte = at}, false);
  for (std::uint64_t at = 0; at < reads; ++at) {
    visit(input, {.failOnce = at}, true);
    visit(input, {.cancelAt = at}, true);
  }
}

std::vector<Case> smallCases(const std::vector<std::string>& seedDirectories) {
  std::vector<Case> cases = handWritten();
  for (std::uint64_t seed = 0; seed < 600; ++seed) {
    trial::Stream ignored;
    cases.push_back(generated(seed, ignored));
  }
  const std::size_t whole = cases.size();
  Random random(99);
  for (std::size_t i = 0; i < 20'000; ++i) {
    Case damaged = cases[random.below(whole)];
    if (damaged.bytes.size() > 4096) continue;
    damage(random, damaged);
    cases.push_back(std::move(damaged));
  }
  for (const std::string& directory : seedDirectories) {
    std::size_t files = 0;
    for (const auto& file : std::filesystem::recursive_directory_iterator(directory)) {
      if (!file.is_regular_file() || file.file_size() > (1U << 20U)) continue;
      for (Case& item : fromFile(file.path())) cases.push_back(std::move(item));
      ++files;
    }
    std::printf("seeds: %zu files in %s\n", files, directory.c_str());
  }
  return cases;
}

void compareAll(const Api& oracle, const Api& subject, const std::string& name, bool control,
                const std::vector<Case>& cases, Tally* tally) {
  Everywhere everywhere(500, subject.chargesAgain);
  for (const Case& input : cases) {
    std::uint64_t reads = 0;
    static_cast<void>(run(subject, input, {}, &reads));
    withFaults(input, reads, everywhere(input), [&](const Case& item, const Faults& faults, bool resumes) {
      // A walk that is resumed must say what an undisturbed one says.
      const trial::Stream want = run(oracle, item, resumes ? Faults{} : faults);
      trial::Stream got = run(subject, item, faults);
      // Today's code does not look at a header once the budget is spent.
      if (control && got.status == MKW_LIMIT && item.limits.max_elements != kAppLimits.max_elements) got.status = want.status;
      std::string what = item.name;
      if (faults.badByte != trial::kNever) what += ", bad byte " + std::to_string(faults.badByte);
      if (faults.failOnce != trial::kNever) what += ", read " + std::to_string(faults.failOnce) + " fails once";
      if (faults.cancelAt != trial::kNever) what += ", cancelled in read " + std::to_string(faults.cancelAt);
      if (faults.largestRead != SIZE_MAX) what += ", reads of " + std::to_string(faults.largestRead);
      report(name, what, difference(want, got, rule(control, item, faults), MKW_IO));
      if (tally != nullptr) {
        ++tally->runs;
        tally->events += want.ends.size();
        ++tally->ends[want.status];
      }
    });
  }
}

void compareFilms(const Api& oracle, const Api& subject, const std::string& name) {
  for (const auto& [kind, label] : {std::pair{FilmKind::Plain, "plain film"}, std::pair{FilmKind::Laced, "laced film"},
                                    std::pair{FilmKind::Unknown, "film of unknown-size Clusters"}}) {
    Film film(kind, 1200);
    for (const std::uint64_t track : {1U, 2U, 3U}) {
      Case input;
      input.scope = MKW_SEGMENT_DATA;
      input.offset = film.segment.offset;
      input.size = film.segment.size;
      const auto tracks = Film::tracks(track);
      input.tracks.assign(tracks.begin(), tracks.end());
      report(name, std::string(label) + ", track " + std::to_string(track),
             difference(run(oracle, film, input), run(subject, film, input), Match::Exact, MKW_IO));
    }
  }
}

int writeFuzzSeeds(const std::filesystem::path& directory) {
  std::vector<Case> cases = handWritten();
  for (std::uint64_t seed = 0; seed < 300; ++seed) {
    trial::Stream ignored;
    cases.push_back(generated(seed, ignored));
  }
  std::filesystem::create_directories(directory);
  for (std::size_t i = 0; i < cases.size(); ++i) {
    if (cases[i].bytes.size() > 4096 || cases[i].offset > 7) continue;
    std::ofstream file(directory / ("seed-" + std::to_string(i)), std::ios::binary);
    const char settings[]{static_cast<char>((cases[i].scope == MKW_SEGMENT_DATA ? 1U : 0U) | (cases[i].offset << 5U)),
                          0x0D, 0, 0, 0, 0};
    file.write(settings, sizeof settings);
    file.write(reinterpret_cast<const char*>(cases[i].bytes.data()), static_cast<std::streamsize>(cases[i].bytes.size()));
  }
  return 0;
}

}  // namespace

int main(int count, char** arguments) {
  if (count == 2 && std::string_view(arguments[1]).starts_with("write=")) {
    return writeFuzzSeeds(arguments[1] + 6);
  }
  if (count < 3) {
    std::fprintf(stderr, "check <oracle> <control> [seeds=<dir>]... [<implementation>]...\n");
    return 2;
  }
  const Api oracle(arguments[1]);
  Api control(arguments[2]);
  control.chargesAgain = true;
  std::vector<std::string> seeds;
  std::vector<std::string> subjects;
  for (int i = 3; i < count; ++i) {
    const std::string argument = arguments[i];
    if (argument.starts_with("seeds=")) seeds.push_back(argument.substr(6));
    else subjects.push_back(argument);
  }

  for (std::uint64_t seed = 0; seed < 5000; ++seed) {
    trial::Stream expected;
    const Case input = generated(seed, expected);
    report("oracle", input.name, difference(expected, run(oracle, input), Match::Exact, MKW_IO));
  }
  std::printf("oracle against the generator's own record: 5,000 inputs, %d differences\n", failures);

  const std::vector<Case> cases = smallCases(seeds);
  int before = failures;
  Tally tally;
  compareAll(oracle, control, "control", true, cases, &tally);
  compareFilms(oracle, control, "control");
  std::printf("today's code against the oracle: %s runs over %s inputs, %s events; ended END %s, IO %s, INVALID %s, LIMIT %s; %d differences\n",
              trial::grouped(tally.runs).c_str(), trial::grouped(cases.size()).c_str(), trial::grouped(tally.events).c_str(),
              trial::grouped(tally.ends[MKW_END]).c_str(), trial::grouped(tally.ends[MKW_IO]).c_str(),
              trial::grouped(tally.ends[MKW_INVALID]).c_str(), trial::grouped(tally.ends[MKW_LIMIT]).c_str(), failures - before);

  auto* const breakNumber = static_cast<int*>(oracle.library.symbol("mkw_break"));
  static constexpr const char* kBreaks[]{
      "Xiph size that is a multiple of 255 ends early", "EBML lace: negative delta off by one",
      "Block time read as unsigned", "Block with references reported as key",
      "unknown-size Cluster ends only at another Cluster", "DiscardPadding without its sign",
      "a cancelled call loses an event", "read error reported as the end",
      "second Timestamp accepted", "frame exactly at its cap refused",
      "FlagLacing 0 ignored", "element budget ignored",
      "short read taken as complete", "failure of a byte that was not needed is reported"};
  const int missed = trial::missedBreaks(kBreaks, [&](int number) -> std::string {
    Everywhere everywhere(200);
    for (const Case& input : cases) {
      std::uint64_t reads = 0;
      static_cast<void>(run(oracle, input, {}, &reads));
      std::string found;
      withFaults(input, reads, everywhere(input), [&](const Case& item, const Faults& faults, bool resumes) {
        if (!found.empty()) return;
        const trial::Stream want = run(oracle, item, resumes ? Faults{} : faults);
        *breakNumber = number;
        const trial::Stream got = run(oracle, item, faults);
        *breakNumber = 0;
        found = difference(want, got, Match::Exact, MKW_IO);
        if (!found.empty()) found = item.name + ": " + found;
      });
      if (!found.empty()) return found;
    }
    return {};
  });
  std::printf("breaks caught: %zu of %zu\n", std::size(kBreaks) - static_cast<std::size_t>(missed), std::size(kBreaks));

  for (const std::string& path : subjects) {
    before = failures;
    const Api subject(path);
    compareAll(oracle, subject, path, false, cases, nullptr);
    compareFilms(oracle, subject, path);
    std::printf("%s: %d differences\n", path.c_str(), failures - before);
  }
  return failures == 0 && missed == 0 ? 0 : 1;
}
