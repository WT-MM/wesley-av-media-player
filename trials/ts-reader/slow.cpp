// slow <name>=<implementation>...
//
// Seeks in a film of two hours on a medium that answers late: every read of
// something that was not read before waits, as on a network share or a hard
// disk. What was read stays in memory, as the system keeps it, with 64 KB
// around it. The time is added up, not waited for, and given twice: with a wait
// for every jump, which is what a system that reads ahead well comes to, and
// with one for every read.
#include "../harness/harness.hpp"
#include "damage.hpp"
#include "seam.hpp"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <set>

namespace {

using namespace tsr;

// A film in memory, repeated with later clocks.
class Slow final : public SeekableByteReader {
 public:
  Slow(const Film& film, std::uint64_t repeats, std::uint64_t ticks) : film_(film), repeats_(repeats), ticks_(ticks) {
    for (const auto at : film.clocks) fields_.push_back({at, true});
    for (const auto at : film.stamps) fields_.push_back({at, false});
    std::sort(fields_.begin(), fields_.end());
  }
  std::uint64_t size() const noexcept override { return film_.file.size() * repeats_; }
  bool readAt(std::uint64_t offset, std::span<std::byte> into) noexcept override {
    if (offset > size() || into.size() > size() - offset) return false;
    constexpr std::uint64_t kBlock{64U << 10U};
    std::uint64_t fresh = 0;
    for (std::uint64_t block = offset / kBlock; block <= (offset + into.size() - 1) / kBlock; ++block) fresh += have_.insert(block).second ? 1 : 0;
    if (fresh > 0) {
      ++waits;
      bytes += fresh * kBlock;
      if (offset / kBlock != last_ && offset / kBlock != last_ + 1) ++jumps;
    }
    last_ = (offset + into.size() - 1) / kBlock;
    for (std::size_t done = 0; done < into.size();) {
      const std::uint64_t round = (offset + done) / film_.file.size();
      const std::uint64_t at = (offset + done) % film_.file.size();
      const std::size_t take = std::min<std::uint64_t>(into.size() - done, film_.file.size() - at);
      std::memcpy(into.data() + done, film_.file.data() + at, take);
      for (auto field = std::lower_bound(fields_.begin(), fields_.end(), std::pair{at > 5 ? at - 5 : 0, false}); field != fields_.end() && field->first < at + take; ++field) {
        std::byte whole[5];
        std::memcpy(whole, film_.file.data() + field->first, 5);
        addTo(whole, field->second, round * ticks_);
        for (std::uint64_t i = 0; i < 5; ++i) if (field->first + i >= at && field->first + i < at + take) into[done + field->first + i - at] = whole[i];
      }
      done += take;
    }
    return true;
  }
  void forget() {
    have_.clear();
    waits = jumps = bytes = 0;
  }
  std::uint64_t waits{0};
  std::uint64_t jumps{0};
  std::uint64_t bytes{0};

 private:
  const Film& film_;
  std::uint64_t repeats_;
  std::uint64_t ticks_;
  std::vector<std::pair<std::uint64_t, bool>> fields_;
  std::set<std::uint64_t> have_;
  std::uint64_t last_{0};
};

}  // namespace

int main(int argc, char** argv) {
  struct Medium {
    const char* name;
    double wait;  // ms for a read, and MB/s after it
    double rate;
  };
  const Medium media[]{{"share on a wire", 2, 110}, {"share on Wi-Fi", 8, 40}, {"hard disk", 12, 150}};
  std::vector<std::vector<std::string>> table{{"seek to the picture, two hours", "jumps", "reads", "MB", media[0].name, media[1].name, media[2].name}};
  for (const double megabits : {8.0, 25.0}) {
    Recipe recipe;
    recipe.megabits = megabits;
    recipe.seconds = 240 / megabits;
    const auto film = std::make_unique<Film>(recipe);
    for (int i = 1; i < argc; ++i) {
      const std::string argument = argv[i];
      const trial::Library library(argument.substr(argument.find('=') + 1));
      auto* const code = reinterpret_cast<Implementation* (*)()>(library.symbol("implementation"))();
      for (const bool first : {true, false}) {
        std::vector<double> waits;
        std::vector<double> megabytes;
        std::vector<double> jumps;
        std::vector<double> least[3];
        std::vector<double> most[3];
        std::shared_ptr<Slow> file;
        std::unique_ptr<Asset> asset;
        for (int turn = 0; turn < 24; ++turn) {
          if (first || !asset) {
            file = std::make_shared<Slow>(*film, static_cast<std::uint64_t>(7200 / recipe.seconds), static_cast<std::uint64_t>(recipe.seconds * kClock));
            MediaRefusalClass error{};
            std::string message;
            asset = code->open(file, {}, error, message);
            if (!asset) return 1;
          }
          file->forget();
          const auto lanes = asset->seek({((turn * 2897LL + 1291) % 7190) * 90'000 + 1234, 90'000}, MediaSeekMode::Accurate, {});
          Unit unit;
          if (!lanes || lanes->next(true, unit, {}) != Got::Unit || lanes->next(false, unit, {}) != Got::Unit) return 1;
          waits.push_back(static_cast<double>(file->waits));
          megabytes.push_back(static_cast<double>(file->bytes) / 1e6);
          jumps.push_back(static_cast<double>(file->jumps));
          for (int m = 0; m < 3; ++m) {
            least[m].push_back(jumps.back() * media[m].wait + megabytes.back() / media[m].rate * 1000);
            most[m].push_back(waits.back() * media[m].wait + megabytes.back() / media[m].rate * 1000);
          }
        }
        const auto middle = [](std::vector<double> values) {
          std::sort(values.begin(), values.end());
          return values[values.size() / 2];
        };
        const auto shown = [](const char* format, double value) {
          char text[32];
          std::snprintf(text, sizeof text, format, value);
          return std::string(text);
        };
        std::vector<std::string> row{std::to_string(static_cast<int>(megabits)) + " Mbit/s, " + argument.substr(0, argument.find('=')) + (first ? ", first" : ", later"), shown("%.0f", middle(jumps)), shown("%.0f", middle(waits)), shown("%.1f", middle(megabytes))};
        for (int m = 0; m < 3; ++m) row.push_back(shown("%.2f", middle(least[m]) / 1000) + " to " + shown("%.2f s", middle(most[m]) / 1000));
        table.push_back(row);
      }
    }
  }
  trial::printTable(table);
  return 0;
}
