// The core of a window. An event changes what is wished; then `settle` tells the
// engine the difference. DESIGN-BLOOD.md says why, CONTRACT.md what.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "file.hpp"
#include "held.hpp"
#include "messages.hpp"
#include "news.hpp"
#include "queue.hpp"

namespace app_core {

// A track that a job makes. `offer`: it is shown when it appears, for nobody chose anything since.
struct Promise {
  std::uint64_t track;
  std::optional<TrackKey> of{};
  bool offer{true};
};

// An export, captions or a translation: one at a time.
struct Job {
  std::uint64_t number;
  std::string source;
  JobKind kind;
  std::optional<std::uint64_t> audio;  // the track that it listens to
  std::vector<Promise> makes;
  std::vector<Added> away{};  // what it made for its file while that is not open
  std::vector<Question> questions{};
  bool past{false};  // the entry of a playlist that it was ordered for is over: nothing of it is listed any more

  // Whether its tracks belong to this file as it is now.
  [[nodiscard]] bool isOf(const File& file) const { return !past && source == file.source.name; }
};

class WindowCore {
 public:
  WindowCore() = default;
  WindowCore(const WindowCore&) = delete;
  WindowCore& operator=(const WindowCore&) = delete;

  // Everything that happens comes through here: wishes change, what is remembered is
  // saved if it changed, and the engine is told the difference.
  [[nodiscard]] std::vector<Effect> update(const Event& event);
  [[nodiscard]] View view() const;

 private:
  // What is remembered of a file, and which file and entry it is about.
  struct Record { std::uint64_t begun; Memory memory; };

  template <class E> [[nodiscard]] bool isLate(const E& e) const;
  // A row for each event: what an engine that is up says, what is about the file, and the rest.
  auto reports(File& file, Live& live, News& news);
  auto commands(File& file, News& news);
  auto others(News& news);

  void open(const event::Open& e, News& news);
  [[nodiscard]] Kept leave(bool for_good, News& news);
  void give(File& file, const std::string& path);
  void chooseText(File& file, const std::optional<TrackKey>& key);

  void letGo(const File& file, bool past, News& news);
  template <class Order> [[nodiscard]] std::optional<Order> takeAsked(News& news);
  void startExport(const ExportOrder& order, const std::string& path, News& news);
  void startCaptions(const CaptionOrder& order, const std::string& path, News& news);
  [[nodiscard]] std::variant<Why, TextTrack> translatable(const File& file, const std::string& to) const;
  void translate(File& file, const std::string& to, News& news);
  void made(const event::MadeTrack& e);
  void jobEnded(const JobEnd& end, News& news);

  [[nodiscard]] std::optional<Record> record() const;
  void conclude(const std::optional<Record>& before, News& news);
  [[nodiscard]] Settings wanted(const File& file) const;
  [[nodiscard]] bool cannot(const File& file, const Settings& wanted) const;
  void settle(std::vector<Effect>& out);

  [[nodiscard]] std::optional<TrackKey> shown(const File& file) const { return file.tracks.shown(prefs_.captions_for_deaf); }
  [[nodiscard]] Shown view(const File& file) const;

  Numbers numbers_;
  double volume_{1}, rate_{1};
  bool muted_{false};
  Device device_{0, false, "auto"};
  Format format_{Format::Mp4H264};
  Prefs prefs_{AtEnd::Stop, true, 2, false, false, false, false, "", false};
  Queue queue_;
  std::variant<std::monostate, ExportOrder, CaptionOrder> asked_;  // what the panel is open for
  std::optional<Session> session_;  // there is one whenever there is a file, but for the length of an event
  Held<File> file_;
  Held<Job> job_;
};

}  // namespace app_core
