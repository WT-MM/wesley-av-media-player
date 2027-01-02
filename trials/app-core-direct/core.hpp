// The direct C++ route of trials/app-core: wishes and facts are kept, all else
// is worked out. Not for the agent that writes the Blood version.
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

#include "codec.hpp"
#include "play_queue.hpp"

namespace app_core::direct {

struct Automatic { bool operator==(const Automatic&) const = default; };
struct Off { bool operator==(const Off&) const = default; };
struct Place { std::uint32_t place; bool operator==(const Place&) const = default; };  // an older WAM's memory, until the list is there
using AudioWish = std::variant<Automatic, Place, TrackPlace>;
using TextWish = std::variant<Automatic, Off, Place, TrackKey>;

// A subtitle file or a made track, in the order they came.
struct Added {
  TextTrack track;
  bool exact{false};
  // Made tracks: of which job, from what, into which language, and where it is saved.
  std::uint64_t job{0};
  std::optional<TrackKey> from;
  std::string path;
  bool complete{true};
};

struct Edit {
  double from{0};
  std::optional<double> to;
  double speed{1};
  bool keep_pitch{true};
  Crop crop{0, 0, 1, 1};
};

struct Waiting { std::uint64_t id; double target; };  // a seek, or a step from `target`
struct Dragging { double target{0}, drawn{-1}; };

struct Opening {
  std::uint64_t session;
  Settings told;
  double asked;  // where the engine was told to start
  double at;     // where to be when it has; a seek moves it
};
struct Live {
  std::uint64_t session;
  Settings told;
  double position{0};  // as the engine last said
  double left{0};
  std::optional<Waiting> waiting;
  std::uint64_t drawing{0};  // a preview that is not answered
};

struct File {
  Source source;
  bool wants{true}, ended{false};
  bool goes_on{false};  // ended, and only the folder's list was missing (rule 46)
  AudioWish audio;
  TextWish text, text_before;  // before the last file was added
  std::optional<TrackKey> last_text;
  double text_delay{0}, audio_delay{0};
  Loop loop;
  bool loop_untold{false};
  double resumed{0};
  Picture picture;
  Edit edit;
  std::variant<Opening, Live> stage;
  bool opened{false};
  Facts facts;
  std::uint32_t entry{0};
  // Its tracks.
  bool known{false};
  std::vector<AudioTrack> audio_tracks;
  std::vector<TextTrack> text_tracks;
  std::vector<double> chapters;
  bool captions{false};
  std::vector<Added> added;
  std::optional<std::uint64_t> better_audio;  // rule 40: what was asked for
  bool better_tried{false};
  bool touched_text{false};  // since the running job began
  std::optional<std::pair<std::uint64_t, std::string>> caption_language, heard;
  Memory saved;
};

struct Running {
  std::uint64_t id;
  JobKind kind;
  Source source;
  std::uint64_t track{0}, translated{0};
  std::string to;
  std::optional<TrackKey> from;
  std::array<bool, 2> asked{};
  std::set<std::uint64_t> shown;
};

class Core {
 public:
  [[nodiscard]] Effects send(const Event& event);
  [[nodiscard]] View view() const;

 private:
  // What goes out, put in order at the end.
  struct Out {
    bool stop{false};
    std::optional<effect::OpenSession> open;
    std::optional<Effect> move;
    std::optional<effect::Apply> apply;
    std::optional<effect::Preview> preview;
    Effects rest;
  };
#define APP_CORE_ON(name) void on(const event::name&);
  APP_CORE_ON(Open) APP_CORE_ON(Close) APP_CORE_ON(Checkpoint) APP_CORE_ON(Play) APP_CORE_ON(Pause) APP_CORE_ON(Toggle)
  APP_CORE_ON(Seek) APP_CORE_ON(Skip) APP_CORE_ON(Step) APP_CORE_ON(Drag) APP_CORE_ON(DragEnd) APP_CORE_ON(GoChapter)
  APP_CORE_ON(NextChapter) APP_CORE_ON(PreviousChapter) APP_CORE_ON(Volume) APP_CORE_ON(Mute) APP_CORE_ON(Rate)
  APP_CORE_ON(ChooseAudio) APP_CORE_ON(ChooseText) APP_CORE_ON(ToggleText) APP_CORE_ON(AddText) APP_CORE_ON(TextDelay)
  APP_CORE_ON(AudioDelay) APP_CORE_ON(Turn) APP_CORE_ON(Flip) APP_CORE_ON(ResetPicture) APP_CORE_ON(Deinterlace)
  APP_CORE_ON(LoopKey) APP_CORE_ON(LoopPoint) APP_CORE_ON(LoopRange) APP_CORE_ON(ClearLoop) APP_CORE_ON(EditFrom)
  APP_CORE_ON(EditTo) APP_CORE_ON(EditCrop) APP_CORE_ON(EditSpeed) APP_CORE_ON(EditPitch) APP_CORE_ON(EditFormat)
  APP_CORE_ON(Next) APP_CORE_ON(Previous) APP_CORE_ON(Jump) APP_CORE_ON(QueueOpen) APP_CORE_ON(QueueAdd)
  APP_CORE_ON(QueueFolder) APP_CORE_ON(QueueMove) APP_CORE_ON(QueueRemove) APP_CORE_ON(QueueClear) APP_CORE_ON(QueueShuffle)
  APP_CORE_ON(QueueRepeat) APP_CORE_ON(QueueRestore) APP_CORE_ON(AskExport) APP_CORE_ON(ExportTo) APP_CORE_ON(AskCaptions)
  APP_CORE_ON(CaptionsTo) APP_CORE_ON(AskedNowhere) APP_CORE_ON(Translate) APP_CORE_ON(CaptionLanguage) APP_CORE_ON(CancelJob)
  APP_CORE_ON(Prefs) APP_CORE_ON(AtEndChosen) APP_CORE_ON(Device) APP_CORE_ON(Tracks) APP_CORE_ON(Beside) APP_CORE_ON(Folder)
  APP_CORE_ON(TextUnreadable) APP_CORE_ON(MadeTrack) APP_CORE_ON(JobHeard) APP_CORE_ON(JobAsks) APP_CORE_ON(JobEnded)
  APP_CORE_ON(Opened) APP_CORE_ON(Listed) APP_CORE_ON(AudioIs) APP_CORE_ON(SawCaptions) APP_CORE_ON(At) APP_CORE_ON(SeekDone)
  APP_CORE_ON(SeekFailed) APP_CORE_ON(PreviewDone) APP_CORE_ON(Ended) APP_CORE_ON(Failed)
#undef APP_CORE_ON

  [[nodiscard]] std::uint64_t number() { return ++numbers_; }
  template <class E> void say(E effect) { out_.rest.push_back(std::move(effect)); }
  void tell(Message message) { say(effect::Tell{std::move(message)}); }
  void refuse(Why why) { tell(message::Refused{std::move(why)}); }

  [[nodiscard]] Live* live() { return file_ ? std::get_if<Live>(&file_->stage) : nullptr; }
  [[nodiscard]] const Live* live() const { return file_ ? std::get_if<Live>(&file_->stage) : nullptr; }
  [[nodiscard]] Live* current(std::uint64_t session) { Live* now = live(); return now && now->session == session ? now : nullptr; }
  [[nodiscard]] double duration() const { return file_->facts.duration; }
  [[nodiscard]] double inside(double to) const;
  [[nodiscard]] double here() const;
  [[nodiscard]] bool playing() const;
  [[nodiscard]] bool loopsAtEnd() const;
  [[nodiscard]] bool loopTakesBack() const;

  [[nodiscard]] std::vector<TextTrack> texts() const;
  [[nodiscard]] bool listed(const TrackKey& key) const;
  [[nodiscard]] std::optional<TrackKey> automaticText() const;
  [[nodiscard]] std::optional<TrackKey> text() const;
  [[nodiscard]] std::optional<std::uint64_t> audio() const;
  [[nodiscard]] std::uint32_t audioPlace() const;
  [[nodiscard]] Settings settings() const;
  [[nodiscard]] Memory memory() const;
  [[nodiscard]] TextMemory textMemory(const TextWish& wish) const;
  [[nodiscard]] std::string captionLanguage() const;
  [[nodiscard]] std::optional<Why> obstacle() const;
  [[nodiscard]] bool copies() const;
  [[nodiscard]] std::optional<Why> untranslatable() const;

  void openSession(double at);
  void seek(double to);
  void moveTo(double to);
  void play();
  void goOn();
  void move(int index);
  void syncQueue();
  void byHand() { by_hand_ = true; restored_ = false; }
  void append(const std::vector<std::string>& names);
  void adoptLoop(Loop loop);
  void chooseText(TextWish wish);
  void addText(const std::string& path, bool exact);
  void tookAudio(std::optional<std::uint64_t> before, std::optional<std::uint64_t> asked);
  void tracksCame();
  void sayLoopKept();
  void savePosition();
  void leave();
  void start(JobKind kind);
  void settle();

  Prefs prefs_{AtEnd::Stop, true, 2, false, false, false, false, "", false};
  double volume_{1}, rate_{1};
  bool muted_{false};
  Device device_{0, false, "auto"};
  Format format_{Format::Mp4H264};
  std::optional<File> file_;
  std::optional<Dragging> drag_;  // only with a file

  wam::PlayQueue queue_;
  std::map<std::string, std::vector<std::string>> queue_text_;
  std::optional<Repeat> repeat_;
  bool by_hand_{false}, restored_{false};
  std::optional<std::string> neighbours_of_, awaited_;
  std::deque<std::string> folders_;

  std::optional<Running> job_;
  std::variant<std::monostate, ExportOrder, CaptionOrder> asking_;

  std::uint64_t numbers_{0};
  Out out_;
};

}  // namespace app_core::direct
