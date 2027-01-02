#include "state_store.hpp"

#include "jobs.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <string_view>
#include <system_error>
#include <vector>

namespace wam {
namespace {

constexpr std::size_t kMaxLineBytes =
    4U * StateStore::kMaxSourceBytes + 160U;
constexpr std::size_t kMaxRecords =
    StateStore::kMaxPositions + 3U * StateStore::kMaxFileMemories +
    StateStore::kMaxSavedQueue + 32U;

// Two framing lines, up to twenty settings and the recent-file list
// must still fit when every variable-length cache is full. A file memory is
// up to three records.
static_assert(kMaxRecords >= 22U + StateStore::kMaxRecentFiles + StateStore::kMaxPositions +
                             3U * StateStore::kMaxFileMemories + StateStore::kMaxSavedQueue);
// Keep the existing full position snapshot writable, even when each source
// byte needs escaping. save() also checks the actual combined snapshot size.
static_assert(StateStore::kMaxFileBytes >= (StateStore::kMaxPositions + 22U) *
                                           (2U * StateStore::kMaxSourceBytes + 128U));

bool isLanguageCode(std::string_view code) {
  return !code.empty() && code.size() <= 8 && std::all_of(code.begin(), code.end(), [](char c) {
    return c == '-' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
  });
}

// What one memory costs against kMaxFileMemoryBytes: its key, its subtitle
// file name and a fixed allowance for the numbers.
std::size_t memoryBytes(const std::string& source, const FileMemory& memory) {
  return source.size() + memory.subtitle_file.size() + 64U;
}

constexpr std::string_view kSnapshotHeader = "wam-state 1";
constexpr std::string_view kSnapshotEnd = "end-state";

// Qt stores Windows drive and UNC paths with forward slashes.
bool absoluteQueuePath(std::string_view source) noexcept {
#ifdef _WIN32
  if (source.size() >= 3 && source[1] == ':' && source[2] == '/' &&
      ((source[0] >= 'A' && source[0] <= 'Z') || (source[0] >= 'a' && source[0] <= 'z')))
    return true;
#endif
  return source.starts_with('/');
}

bool lineSafeSource(std::string_view source) noexcept {
  return std::none_of(source.begin(), source.end(), [](char character) {
    return character == '\n' || character == '\r' || character == '\0';
  });
}

void trimLeft(std::string_view& value) {
  const auto first = value.find_first_not_of(" \t\r");
  value.remove_prefix(first == std::string_view::npos ? value.size() : first);
}

void trim(std::string_view& value) {
  trimLeft(value);
  const auto last = value.find_last_not_of(" \t\r");
  if (last == std::string_view::npos) {
    value = {};
    return;
  }
  value.remove_suffix(value.size() - last - 1U);
}

std::string_view takeToken(std::string_view& input) {
  trimLeft(input);
  const auto end = input.find_first_of(" \t\r");
  if (end == std::string_view::npos) {
    const auto token = input;
    input = {};
    return token;
  }
  const auto token = input.substr(0, end);
  input.remove_prefix(end);
  return token;
}

template <typename Number>
bool parseNumber(std::string_view input, Number& result) {
  trim(input);
  if (input.empty()) return false;
  Number parsed{};
  const auto [end, error] =
      std::from_chars(input.data(), input.data() + input.size(), parsed);
  if (error != std::errc{} || end != input.data() + input.size()) return false;
  result = parsed;
  return true;
}

bool parseNumber(std::string_view input, double& result) {
  trim(input);
  if (input.empty()) return false;

  // Floating-point std::from_chars is unavailable at WAM's macOS 13
  // deployment target. The copied token is bounded by kMaxLineBytes, and a
  // fixed classic locale keeps state files independent of the user's decimal
  // separator.
  std::istringstream stream{std::string(input)};
  stream.imbue(std::locale::classic());
  double parsed = 0.0;
  stream >> parsed;
  if (!stream) return false;
  stream >> std::ws;
  if (!stream.eof()) return false;
  result = parsed;
  return true;
}

bool parseQuotedSource(std::string_view& input, std::string& source) {
  trimLeft(input);
  if (input.empty() || input.front() != '"') return false;
  input.remove_prefix(1);
  source.clear();
  source.reserve(std::min(input.size(), StateStore::kMaxSourceBytes));

  while (!input.empty()) {
    char character = input.front();
    input.remove_prefix(1);
    if (character == '"') return true;
    if (character == '\\') {
      if (input.empty()) return false;
      character = input.front();
      input.remove_prefix(1);
    }
    if (source.size() == StateStore::kMaxSourceBytes) return false;
    source.push_back(character);
  }
  return false;
}

std::string_view themeName(AppearanceTheme theme) {
  switch (theme) {
    case AppearanceTheme::Dark:
      return "dark";
    case AppearanceTheme::System:
      return "system";
    case AppearanceTheme::Light:
    default:
      return "light";
  }
}

bool parseTheme(std::string_view value, AppearanceTheme& theme) {
  if (value == "light" || value == "0") {
    theme = AppearanceTheme::Light;
    return true;
  }
  if (value == "dark" || value == "1") {
    theme = AppearanceTheme::Dark;
    return true;
  }
  if (value == "system" || value == "2") {
    theme = AppearanceTheme::System;
    return true;
  }
  return false;
}

bool parseMemory(std::string_view line, PersistentState& state,
                 std::size_t& memory_records, std::size_t& memory_bytes) {
  if (memory_records == StateStore::kMaxFileMemories) return false;
  ++memory_records;
  std::string source;
  if (!parseQuotedSource(line, source) || source.empty() || !lineSafeSource(source))
    return false;
  FileMemory memory;
  long long audio = 0;
  unsigned long long audio_id = 0;
  int subtitle = 0;
  int subtitle_index = 0;
  int volume = 0;
  double delay = 0.0;
  double speed = 0.0;
  const auto number = [&line](auto& value) { return parseNumber(takeToken(line), value); };
  if (!number(audio) || !number(audio_id) || !number(subtitle) || !number(subtitle_index) ||
      !number(delay) || !number(volume) || !number(speed) ||
      !std::isfinite(delay) || !std::isfinite(speed))
    return false;
  if (!parseQuotedSource(line, memory.subtitle_file) || !lineSafeSource(memory.subtitle_file))
    return false;
  trim(line);
  if (!line.empty()) return false;
  memory.audio_track = static_cast<int>(std::clamp<long long>(audio, -1, kMaximumRememberedTrack));
  memory.audio_number = audio_id;
  memory.subtitle = static_cast<FileMemory::Subtitle>(std::clamp(subtitle, 0, 4));
  memory.subtitle_index = subtitle_index;
  memory.subtitle_delay = delay;
  memory.volume = volume;
  memory.speed = speed;
  memory.used = memory_records;
  memory = StateStore::clamped(std::move(memory));
  memory_bytes += memoryBytes(source, memory);
  if (memory_bytes > StateStore::kMaxFileMemoryBytes) return false;
  state.file_memories.insert_or_assign(std::move(source), std::move(memory));
  return true;
}

// The loop of a file whose `memory` record came before it.
bool parseLoop(std::string_view line, PersistentState& state) {
  std::string source;
  double start = 0.0;
  double end = 0.0;
  if (!parseQuotedSource(line, source) || !parseNumber(takeToken(line), start) ||
      !parseNumber(line, end))
    return false;
  const auto found = state.file_memories.find(source);
  if (found == state.file_memories.end()) return true;
  found->second.loop_start = start;
  found->second.loop_end = end;
  found->second = StateStore::clamped(std::move(found->second));
  return true;
}

// The number of the chosen subtitle track of a file whose `memory` record came
// before it.
void parseSubtitleNumber(std::string_view line, PersistentState& state) {
  std::string source;
  unsigned long long number = 0;
  if (!parseQuotedSource(line, source) || !parseNumber(line, number)) return;
  const auto found = state.file_memories.find(source);
  if (found == state.file_memories.end()) return;
  found->second.subtitle_number = number;
  found->second = StateStore::clamped(std::move(found->second));
}

// The turn of a file whose `memory` record came before it. Anything but a
// turn WAM makes leaves the picture upright; it costs no other record.
void parseRotation(std::string_view line, PersistentState& state) {
  std::string source;
  int rotation = 0;
  int horizontal = 0;
  int vertical = 0;
  if (!parseQuotedSource(line, source) || !parseNumber(takeToken(line), rotation) ||
      !parseNumber(takeToken(line), horizontal) || !parseNumber(line, vertical))
    return;
  const auto found = state.file_memories.find(source);
  if (found == state.file_memories.end()) return;
  found->second.rotation = rotation;
  found->second.flip_horizontal = horizontal == 1;
  found->second.flip_vertical = vertical == 1;
  found->second = StateStore::clamped(std::move(found->second));
}

bool parseRecord(std::string_view line, PersistentState& state,
                 std::size_t& position_records, std::size_t& memory_records,
                 std::size_t& memory_bytes) {
  const std::string_view key = takeToken(line);
  if (key.empty()) return true;

  if (key == "volume") {
    int value = 0;
    if (!parseNumber(line, value)) return false;
    // Admits the whole boost range the maximum-volume setting can open up.
    // A new window starts at most at 100% (AppSettings::initialVolume),
    // so a recorded boost cannot make a fresh window loud.
    state.volume = std::clamp(value, 0, kMaximumVolumePercent);
    return true;
  }
  if (key == "max_volume") {
    int value = 0;
    if (!parseNumber(line, value)) return false;
    state.maximum_volume = std::clamp(value, kUnityVolumePercent, kMaximumVolumePercent);
    return true;
  }
  if (key == "profile") {
    int value = 0;
    if (!parseNumber(line, value)) return false;
    state.performance_profile = std::clamp(value, 0, 2);
    return true;
  }
  if (key == "restore") {
    int value = 0;
    if (!parseNumber(line, value)) return false;
    state.restore_positions = value != 0;
    return true;
  }
  if (key == "seek_step") {
    int value = 0;
    if (!parseNumber(line, value)) return false;
    state.seek_step_seconds = std::clamp(value, kMinimumSeekStepSeconds, kMaximumSeekStepSeconds);
    return true;
  }
  if (key == "hugs_video") {
    int value = 0;
    if (!parseNumber(line, value)) return false;
    state.window_hugs_video = value != 0;
    return true;
  }
  if (key == "preserve_pitch") {
    int value = 0;
    if (!parseNumber(line, value)) return false;
    state.preserve_pitch = value != 0;
    return true;
  }
  // Not the older `auto_advance`: it was on by default and always written, so
  // it says nothing about what the user chose.
  if (key == "at_end") {
    int value = 0;
    if (!parseNumber(line, value)) return false;
    state.at_end = atEnd(value);
    return true;
  }
  if (key == "remember_volume" || key == "remember_speed") {
    int value = 0;
    if (!parseNumber(line, value)) return false;
    (key == "remember_volume" ? state.remember_volume : state.remember_speed) = value != 0;
    return true;
  }
  if (key == "memory")
    return parseMemory(line, state, memory_records, memory_bytes);
  if (key == "loop") return parseLoop(line, state);
  if (key == "subtitle") {
    parseSubtitleNumber(line, state);
    return true;
  }
  if (key == "rotation") {
    parseRotation(line, state);
    return true;
  }
  if (key == "remember_rotation") {
    int value = 0;
    if (!parseNumber(line, value)) return false;
    state.remember_rotation = value != 0;
    return true;
  }
  if (key == "output_device") {
    std::string uid;
    std::string name;
    if (!parseQuotedSource(line, uid) || !parseQuotedSource(line, name) ||
        uid.size() > StateStore::kMaxDeviceTextBytes ||
        name.size() > StateStore::kMaxDeviceTextBytes || !lineSafeSource(uid) ||
        !lineSafeSource(name))
      return false;
    trim(line);
    if (!line.empty()) return false;
    state.output_device_uid = std::move(uid);
    state.output_device_name = std::move(name);
    if (state.output_device_uid.empty()) state.output_device_name.clear();
    return true;
  }
  if (key == "scroll_gestures") {
    int value = 0;
    if (!parseNumber(line, value)) return false;
    state.scroll_gestures = value != 0;
    return true;
  }
  if (key == "speak_subtitles") {
    int value = 0;
    if (!parseNumber(line, value)) return false;
    state.speak_subtitles = value != 0;
    return true;
  }
  if (key == "theme") {
    const std::string_view value = takeToken(line);
    trim(line);
    AppearanceTheme parsed = AppearanceTheme::Light;
    if (value.empty() || !line.empty() || !parseTheme(value, parsed))
      return false;
    state.appearance_theme = parsed;
    return true;
  }
  if (key == "recent") {
    // Stored newest first; past the cap the file is not one WAM wrote.
    if (state.recent_files.size() == StateStore::kMaxRecentFiles) return false;
    std::string source;
    if (!parseQuotedSource(line, source) || source.empty() ||
        !lineSafeSource(source))
      return false;
    trim(line);
    if (!line.empty()) return false;
    if (std::find(state.recent_files.begin(), state.recent_files.end(), source) ==
        state.recent_files.end())
      state.recent_files.push_back(std::move(source));
    return true;
  }
  if (key == "subtitle_scale") {
    int value = 0;
    if (!parseNumber(line, value)) return false;
    state.subtitle_scale = std::clamp(value, kMinimumSubtitleScalePercent, kMaximumSubtitleScalePercent);
    return true;
  }
  if (key == "caption_translation") {
    state.caption_translation = takeToken(line);
    return isLanguageCode(state.caption_translation);
  }
  if (key == "subtitle_raise") {
    int value = 0;
    if (!parseNumber(line, value)) return false;
    state.subtitle_raise = std::clamp(value, 0, kMaximumSubtitleRaisePercent);
    return true;
  }
  if (key == "remember_queue") {
    int value = 0;
    if (!parseNumber(line, value)) return false;
    state.remember_queue = value != 0;
    return true;
  }
  if (key == "queue_current") {
    int value = 0;
    if (!parseNumber(line, value)) return false;
    state.saved_queue_current = std::clamp(value, 0, static_cast<int>(StateStore::kMaxSavedQueue) - 1);
    return true;
  }
  if (key == "queue") {
    if (state.saved_queue.size() == StateStore::kMaxSavedQueue) return false;
    std::string source;
    if (!parseQuotedSource(line, source) || source.empty() ||
        !lineSafeSource(source) || !absoluteQueuePath(source))
      return false;
    trim(line);
    if (!line.empty()) return false;
    state.saved_queue.push_back(std::move(source));
    return true;
  }
  if (key != "position") {
    // Unknown records are ignored for forward compatibility, but still count
    // toward the bounded record and byte budgets enforced by load().
    return true;
  }

  if (position_records == StateStore::kMaxPositions) return false;
  ++position_records;
  std::string source;
  if (!parseQuotedSource(line, source) || source.empty() ||
      !lineSafeSource(source))
    return false;
  double seconds = 0.0;
  if (!parseNumber(line, seconds) || !std::isfinite(seconds) || seconds < 0.0)
    return false;
  state.positions.insert_or_assign(std::move(source),
                                   ResumePosition{seconds, static_cast<std::uint64_t>(position_records)});
  return true;
}

}  // namespace

StateStore::StateStore(std::filesystem::path path) : path_(std::move(path)) {}

std::filesystem::path StateStore::defaultPath() {
#ifdef _WIN32
  if (const char* appdata = std::getenv("APPDATA")) return std::filesystem::path(appdata) / "WAM" / "state.tsv";
#elif defined(__APPLE__)
  if (const char* user_home = std::getenv("HOME"))
    return std::filesystem::path(user_home) / "Library/Application Support/WAM/state.tsv";
#else
  if (const char* xdg = std::getenv("XDG_STATE_HOME")) return std::filesystem::path(xdg) / "wam/state.tsv";
  if (const char* user_home = std::getenv("HOME")) return std::filesystem::path(user_home) / ".local/state/wam/state.tsv";
#endif
  return std::filesystem::temp_directory_path() / "wam-state.tsv";
}

bool StateStore::load() {
  std::ifstream input(path_, std::ios::binary);
  if (!input) return false;

  bool valid = true;
  std::error_code size_error;
  const auto file_bytes = std::filesystem::file_size(path_, size_error);
  if (!size_error && file_bytes > kMaxFileBytes) valid = false;

  PersistentState loaded;
  std::size_t position_records = 0;
  std::size_t memory_records = 0;
  std::size_t memory_bytes = 0;
  std::size_t record_count = 0;
  bool framed = false;
  bool saw_end = false;
  std::uintmax_t bytes_read = 0;
  std::array<char, kMaxLineBytes + 1U> line_buffer{};

  while (record_count < kMaxRecords && bytes_read <= kMaxFileBytes) {
    input.getline(line_buffer.data(),
                  static_cast<std::streamsize>(line_buffer.size()));
    const auto extracted = input.gcount();
    if (extracted <= 0) break;

    const auto extracted_bytes = static_cast<std::uintmax_t>(extracted);
    if (extracted_bytes > kMaxFileBytes - bytes_read) {
      valid = false;
      break;
    }
    bytes_read += extracted_bytes;

    if (input.fail() || input.eof()) {
      // All writers terminate every record. Even a parseable final digit may
      // be the first digit of a value that was cut short.
      valid = false;
      break;
    }

    const auto line_size = static_cast<std::size_t>(extracted) - 1;  // Exclude LF.
    if (std::memchr(line_buffer.data(), '\0', line_size) != nullptr) {
      valid = false;
      break;
    }
    ++record_count;
    std::string_view line(line_buffer.data(), line_size);
    if (line.ends_with('\r')) line.remove_suffix(1);
    if (record_count == 1 && line == kSnapshotHeader) {
      framed = true;
    } else if (saw_end) {
      valid = false;
    } else if (framed && line == kSnapshotEnd) {
      saw_end = true;
    } else if (!parseRecord(line, loaded, position_records, memory_records, memory_bytes)) {
      valid = false;
    }
  }

  if (input.bad() || record_count == 0 || (framed && !saw_end)) valid = false;
  if (record_count == kMaxRecords && input.peek() != std::char_traits<char>::eof())
    valid = false;

  // Resume positions are expendable cache data. A partially parsed cache can
  // seek to the wrong place, so retain valid core preferences but discard all
  // positions (and the recent files, the same kind of data) if any record or
  // size limit failed.
  if (!valid) {
    loaded.positions.clear();
    loaded.recent_files.clear();
    loaded.file_memories.clear();
    loaded.saved_queue.clear();
  }
  if (loaded.saved_queue.empty() ||
      loaded.saved_queue_current >= static_cast<int>(loaded.saved_queue.size()))
    loaded.saved_queue_current = 0;
  state_ = std::move(loaded);
  next_use_ = position_records + 1;
  next_memory_use_ = memory_records + 1;
  rewrite_required_ = !valid;
  if (valid) persisted_state_ = state_;
  return valid;
}

bool StateStore::save() const {
  // Serialize a stable snapshot and mark only that snapshot as persisted. If
  // state changes while the filesystem operation is in progress, dirty()
  // therefore remains true and the checkpoint gate will schedule it again.
  const PersistentState snapshot = state_;
  if (snapshot.positions.size() > kMaxPositions) return false;
  if (snapshot.recent_files.size() > kMaxRecentFiles) return false;
  if (snapshot.saved_queue.size() > kMaxSavedQueue) return false;
  for (const std::string& source : snapshot.saved_queue)
    if (source.empty() || source.size() > kMaxSourceBytes || !lineSafeSource(source))
      return false;
  for (const std::string& source : snapshot.recent_files)
    if (source.empty() || source.size() > kMaxSourceBytes || !lineSafeSource(source))
      return false;
  std::vector<const std::pair<const std::string, ResumePosition>*> oldest_first;
  oldest_first.reserve(snapshot.positions.size());
  for (const auto& entry : snapshot.positions) {
    const auto& [source, position] = entry;
    if (source.empty() || source.size() > kMaxSourceBytes ||
        !lineSafeSource(source) ||
        !std::isfinite(position.seconds) || position.seconds < 0.0)
      return false;
    oldest_first.push_back(&entry);
  }
  std::sort(oldest_first.begin(), oldest_first.end(),
            [](const auto* a, const auto* b) {
              return a->second.used < b->second.used;
            });
  if (snapshot.file_memories.size() > kMaxFileMemories) return false;
  std::vector<const std::pair<const std::string, FileMemory>*> memories;
  memories.reserve(snapshot.file_memories.size());
  for (const auto& entry : snapshot.file_memories) {
    if (entry.first.empty() || entry.first.size() > kMaxSourceBytes ||
        !lineSafeSource(entry.first) || !lineSafeSource(entry.second.subtitle_file) ||
        entry.second.subtitle_file.size() > kMaxSourceBytes)
      return false;
    memories.push_back(&entry);
  }
  std::sort(memories.begin(), memories.end(), [](const auto* a, const auto* b) {
    return a->second.used < b->second.used;
  });

  std::error_code error;
  std::filesystem::create_directories(path_.parent_path(), error);
  if (error) return false;
  const auto temporary = reserveExportStagingFile(path_, nullptr);
  if (temporary.empty()) return false;
  bool written = false;
  {
    std::ofstream output(temporary, std::ios::trunc);
    output.imbue(std::locale::classic());
    output << kSnapshotHeader << '\n';
    output << "volume " << snapshot.volume << '\n';
    output << "profile " << snapshot.performance_profile << '\n';
    output << "restore " << (snapshot.restore_positions ? 1 : 0) << '\n';
    output << "theme " << themeName(snapshot.appearance_theme) << '\n';
    output << "seek_step " << snapshot.seek_step_seconds << '\n';
    output << "hugs_video " << (snapshot.window_hugs_video ? 1 : 0) << '\n';
    output << "preserve_pitch " << (snapshot.preserve_pitch ? 1 : 0) << '\n';
    output << "scroll_gestures " << (snapshot.scroll_gestures ? 1 : 0)
           << '\n';
    output << "speak_subtitles " << (snapshot.speak_subtitles ? 1 : 0)
           << '\n';
    output << "max_volume " << snapshot.maximum_volume << '\n';
    output << "at_end " << static_cast<int>(snapshot.at_end) << '\n';
    output << "remember_volume " << (snapshot.remember_volume ? 1 : 0) << '\n';
    output << "remember_speed " << (snapshot.remember_speed ? 1 : 0) << '\n';
    output << "remember_rotation " << (snapshot.remember_rotation ? 1 : 0) << '\n';
    if (!snapshot.output_device_uid.empty() &&
        snapshot.output_device_uid.size() <= kMaxDeviceTextBytes &&
        snapshot.output_device_name.size() <= kMaxDeviceTextBytes &&
        lineSafeSource(snapshot.output_device_uid) && lineSafeSource(snapshot.output_device_name))
      output << "output_device " << std::quoted(snapshot.output_device_uid) << ' '
             << std::quoted(snapshot.output_device_name) << '\n';
    for (const std::string& source : snapshot.recent_files)
      output << "recent " << std::quoted(source) << '\n';
    output << "subtitle_scale " << snapshot.subtitle_scale << '\n';
    output << "subtitle_raise " << snapshot.subtitle_raise << '\n';
    if (isLanguageCode(snapshot.caption_translation))
      output << "caption_translation " << snapshot.caption_translation << '\n';
    if (snapshot.remember_queue) output << "remember_queue 1\n";
    if (!snapshot.saved_queue.empty())
      output << "queue_current " << snapshot.saved_queue_current << '\n';
    for (const std::string& source : snapshot.saved_queue)
      output << "queue " << std::quoted(source) << '\n';
    output << std::setprecision(std::numeric_limits<double>::max_digits10);
    for (const auto* entry : oldest_first)
      output << "position " << std::quoted(entry->first) << ' '
             << entry->second.seconds << '\n';
    for (const auto* entry : memories) {
      const FileMemory& m = entry->second;
      output << "memory " << std::quoted(entry->first) << ' ' << m.audio_track << ' '
             << m.audio_number << ' ' << static_cast<int>(m.subtitle) << ' '
             << m.subtitle_index << ' ' << m.subtitle_delay << ' ' << m.volume << ' '
             << m.speed << ' ' << std::quoted(m.subtitle_file) << '\n';
      if (m.subtitle_number != 0)
        output << "subtitle " << std::quoted(entry->first) << ' ' << m.subtitle_number << '\n';
      if (m.loop_end > 0.0)
        output << "loop " << std::quoted(entry->first) << ' ' << m.loop_start << ' '
               << m.loop_end << '\n';
      if (m.rotation != 0 || m.flip_horizontal || m.flip_vertical)
        output << "rotation " << std::quoted(entry->first) << ' ' << m.rotation << ' '
               << m.flip_horizontal << ' ' << m.flip_vertical << '\n';
    }
    output << kSnapshotEnd << '\n';
    output.close();
    written = output && std::filesystem::file_size(temporary, error) <= kMaxFileBytes && !error;
  }
  if (!written || !commitExportStagingFile(temporary, path_, nullptr)) {
    removeExportStagingFile(temporary);
    return false;
  }
  persisted_state_ = snapshot;
  rewrite_required_ = false;
  return true;
}

bool StateStore::dirty() const {
  return rewrite_required_ || state_ != persisted_state_;
}

double StateStore::positionFor(const std::string& source) const {
  if (!state_.restore_positions) return 0;
  const auto found = state_.positions.find(source);
  return found == state_.positions.end() ? 0 : found->second.seconds;
}

void StateStore::remember(const std::string& source, double seconds) {
  if (source.empty() || source.size() > kMaxSourceBytes ||
      !lineSafeSource(source) || source.find("://") != std::string::npos ||
      !std::isfinite(seconds) || seconds < 5.0)
    return;
  const auto [found, inserted] = state_.positions.try_emplace(source);
  ResumePosition& position = found->second;
  position.seconds = seconds;
  // Re-stamp only when another entry became newer, so re-remembering the
  // newest entry at an unchanged position leaves the store clean.
  if (inserted || position.used + 1 != next_use_) position.used = next_use_++;
  if (state_.positions.size() <= kMaxPositions) return;
  // Linear scan: the cache is bounded at kMaxPositions and this runs only
  // when a new entry overflows it.
  const auto oldest = std::min_element(
      state_.positions.begin(), state_.positions.end(),
      [](const auto& a, const auto& b) { return a.second.used < b.second.used; });
  state_.positions.erase(oldest);
}

void StateStore::forget(const std::string& source) { state_.positions.erase(source); }

FileMemory StateStore::clamped(FileMemory m) {
  m.audio_track = std::clamp(m.audio_track, -1, kMaximumRememberedTrack);
  if (m.audio_track < 0) m.audio_number = 0;
  if (m.subtitle < FileMemory::Subtitle::Unset || m.subtitle > FileMemory::Subtitle::ClosedCaptions)
    m.subtitle = FileMemory::Subtitle::Unset;
  m.subtitle_index = std::clamp(m.subtitle_index, 0, kMaximumRememberedTrack);
  // Keep adjacent files relocatable. Other explicit choices use the full path.
  const bool absolute = absoluteQueuePath(m.subtitle_file);
  if (m.subtitle != FileMemory::Subtitle::File || !lineSafeSource(m.subtitle_file) ||
      (!absolute && m.subtitle_file.find_first_of("/\\") != std::string::npos) ||
      m.subtitle_file == "." || m.subtitle_file == ".." ||
      m.subtitle_file.size() > (absolute ? kMaxSourceBytes : 255U))
    m.subtitle_file.clear();
  if (m.subtitle == FileMemory::Subtitle::File && m.subtitle_file.empty())
    m.subtitle = FileMemory::Subtitle::Unset;
  if (m.subtitle != FileMemory::Subtitle::Embedded) {
    m.subtitle_index = 0;
    m.subtitle_number = 0;
  }
  m.subtitle_delay = std::isfinite(m.subtitle_delay)
                         ? std::clamp(m.subtitle_delay, -kMaximumRememberedSubtitleDelay,
                                      kMaximumRememberedSubtitleDelay)
                         : 0.0;
  m.volume = m.volume < 0 ? -1 : std::min(m.volume, kMaximumVolumePercent);
  m.speed = std::isfinite(m.speed) && m.speed > 0.0
                ? std::clamp(m.speed, kMinimumRememberedSpeed, kMaximumRememberedSpeed)
                : 0.0;
  if (!std::isfinite(m.loop_start) || !std::isfinite(m.loop_end) || m.loop_start < 0.0 ||
      m.loop_end <= m.loop_start)
    m.loop_start = m.loop_end = -1.0;
  if (m.rotation != 90 && m.rotation != 180 && m.rotation != 270) m.rotation = 0;
  return m;
}

const FileMemory* StateStore::memoryFor(const std::string& source) const {
  const auto found = state_.file_memories.find(source);
  return found == state_.file_memories.end() ? nullptr : &found->second;
}

void StateStore::rememberFile(const std::string& source, FileMemory memory) {
  if (source.empty() || source.size() > kMaxSourceBytes ||
      !lineSafeSource(source) || source.find("://") != std::string::npos)
    return;
  memory = clamped(std::move(memory));
  auto& memories = state_.file_memories;
  const auto [found, inserted] = memories.try_emplace(source);
  memory.used = found->second.used;
  // Re-stamp only when another entry became newer, as remember() does.
  if (inserted || memory.used + 1 != next_memory_use_) memory.used = next_memory_use_++;
  found->second = std::move(memory);
  // Linear scans: bounded by kMaxFileMemories and run only on a change.
  const auto bytes = [&memories] {
    std::size_t total = 0;
    for (const auto& [key, value] : memories) total += memoryBytes(key, value);
    return total;
  };
  while (memories.size() > 1 &&
         (memories.size() > kMaxFileMemories || bytes() > kMaxFileMemoryBytes)) {
    memories.erase(std::min_element(
        memories.begin(), memories.end(),
        [](const auto& a, const auto& b) { return a.second.used < b.second.used; }));
  }
}

void StateStore::noteRecent(const std::string& source) {
  if (source.empty() || source.size() > kMaxSourceBytes ||
      !lineSafeSource(source) || source.find("://") != std::string::npos)
    return;
  auto& recent = state_.recent_files;
  const auto found = std::find(recent.begin(), recent.end(), source);
  if (found == recent.begin() && found != recent.end()) return;
  if (found != recent.end()) recent.erase(found);
  recent.insert(recent.begin(), source);
  if (recent.size() > kMaxRecentFiles) recent.resize(kMaxRecentFiles);
}

void StateStore::rememberQueue(const std::vector<std::string>& entries, int current) {
  std::vector<std::string> kept;
  int kept_current = 0;
  for (std::size_t i = 0; i < entries.size(); ++i) {
    const std::string& source = entries[i];
    if (source.empty() || !absoluteQueuePath(source) || source.size() > kMaxSourceBytes ||
        !lineSafeSource(source))
      continue;
    if (static_cast<int>(i) == current) kept_current = static_cast<int>(kept.size());
    kept.push_back(source);
  }
  if (kept.size() > kMaxSavedQueue) {
    const int window = static_cast<int>(kMaxSavedQueue);
    const int start = std::clamp(kept_current - window / 2, 0, static_cast<int>(kept.size()) - window);
    kept = std::vector<std::string>(kept.begin() + start, kept.begin() + start + window);
    kept_current -= start;
  }
  state_.saved_queue = std::move(kept);
  state_.saved_queue_current = state_.saved_queue.empty() ? 0 : kept_current;
}

void StateStore::forgetRecent(const std::string& source) {
  auto& recent = state_.recent_files;
  recent.erase(std::remove(recent.begin(), recent.end(), source), recent.end());
}

}  // namespace wam
