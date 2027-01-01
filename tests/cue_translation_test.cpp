// Joining cues into sentences and dividing a translation over them again.
#include "translation/cue_translation.hpp"
#include "support/expect.hpp"

#include <algorithm>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

using wam::media::subtitles::Cue;

namespace {

constexpr std::int64_t kSecond = 1'000'000'000;

std::vector<Cue> spoken(const std::vector<std::string> &texts, std::int64_t pause = 0) {
  std::vector<Cue> cues;
  std::int64_t at = 0;
  for (const auto &text : texts) {
    cues.push_back({at, at + 2 * kSecond, text});
    at += 2 * kSecond + pause;
  }
  return cues;
}

std::vector<std::string> sentences(const std::vector<Cue> &cues) {
  std::vector<std::string> texts;
  for (const auto &sentence : wam::joinCues(cues))
    texts.push_back(sentence.text);
  return texts;
}

std::vector<std::string> textsOf(const std::vector<Cue> &cues) {
  std::vector<std::string> texts;
  for (const auto &cue : cues)
    texts.push_back(cue.text);
  return texts;
}

std::string shown(const std::vector<std::string> &texts) {
  std::string all;
  for (const auto &text : texts)
    all += "[" + text + "]";
  return all;
}

void same(const std::vector<std::string> &got, const std::vector<std::string> &wanted, const char *why) {
  expect(got == wanted, std::string(why) + ": " + shown(got));
}

// Answers from a function, and keeps what it was asked.
struct Fake final : wam::Translator {
  std::function<std::string(const std::string &)> answer = [](const std::string &text) { return text; };
  std::vector<std::vector<std::string>> asked;
  std::string failure;
  Readiness readiness(const std::string &, const std::string &,
                      const wam::detail::CancellationFlag &) override { return Readiness::Ready; }
  std::string identify(const std::string &) override { return "es"; }
  Result translate(const std::vector<std::string> &texts, const std::string &, const std::string &,
                   const wam::detail::CancellationFlag &) override {
    asked.push_back(texts);
    if (!failure.empty())
      return {{}, failure};
    Result result;
    for (const auto &text : texts)
      result.texts.push_back(answer(text));
    return result;
  }
};

std::vector<Cue> translated(std::vector<Cue> cues, Fake &fake, double playhead = 0, std::size_t left = 0) {
  const auto before = cues;
  const wam::detail::CancellationFlag running;
  double done = 0;
  const auto result = wam::translateCues(cues, "es", "en", fake, running, [&] { return playhead; },
      [&](const std::vector<Cue> &now, double fraction) {
        expect(now.size() == before.size() && fraction > done, "every step has every cue");
        done = fraction;
      });
  expect(result.error.empty(), result.error);
  expect(result.left == left, std::to_string(result.left) + " lines are said to be left");
  for (std::size_t i = 0; i < before.size(); ++i)
    expect(cues[i].startNanoseconds == before[i].startNanoseconds &&
               cues[i].endNanoseconds == before[i].endNanoseconds && !cues[i].text.empty(),
           "every cue keeps its times and has text");
  return cues;
}

void joining() {
  same(sentences(spoken({"Cuando llegué", "a la estación", "no había nadie.", "Esperé."})),
       {"Cuando llegué a la estación no había nadie.", "Esperé."}, "a sentence runs over cues");
  same(sentences(spoken({"«¿Vienes?»", "\"Sí.\"", "Bien"})), {"«¿Vienes?»", "\"Sí.\"", "Bien"},
       "a closing quote may follow the full stop");
  same(sentences(spoken({"Pero yo...", "...no quería.", "Y...", "Basta."})),
       {"Pero yo... ...no quería.", "Y...", "Basta."}, "dots that trail off go on only where the next line does");
  same(sentences(spoken({"uno", "dos"}, 4 * kSecond)), {"uno", "dos"}, "a long silence ends a sentence");
  same(sentences(spoken({"- ¿Quién es?\n- Soy yo,", "tu hermano."})), {"¿Quién es?", "Soy yo, tu hermano."},
       "each speaker has a sentence");
  same(sentences(spoken({"antes", "♪ ♪", "- 1984 -", "después"})), {"antes", "después"}, "no word, nothing to translate");
  same(sentences(spoken({"今日は", "天気が", "いい。", "はい"})), {"今日は天気がいい。", "はい"}, "no spaces are added to Japanese");
  same(sentences(spoken({"هل أنت", "بخير؟", "نعم"})), {"هل أنت بخير؟", "نعم"}, "an Arabic question mark ends one");
  expect(sentences(spoken(std::vector<std::string>(500, "palabra"))).size() >= 500 / 8,
         "speech without punctuation is still cut");
}

void dividing() {
  same(wam::divideText("When I got to the station there was nobody.", {13, 13, 15}),
       {"When I got to", "the station", "there was nobody."}, "about its share each, between words");
  same(wam::divideText("Yes, of course I will come.", {5, 15}), {"Yes,", "of course I will come."}, "a pause is a good place");
  same(wam::divideText("Right.", {2, 3, 7}), {"Right.", "Right.", "Right."}, "too few words: all of it, all the time");
  same(wam::divideText("今日は天気がいいです。", {1, 1}), {"今日は天気", "がいいです。"}, "between characters in Japanese");
  for (const auto &piece : wam::divideText("「はい」。「いいえ」。", {1, 1, 1}))
    expect(!piece.starts_with("」") && !piece.starts_with("。") && !piece.ends_with("「"),
           "brackets stay with their text: " + piece);
  for (const auto &piece : wam::divideText("ที่นี่เป็นบ้านของฉัน", {1, 1, 1}))
    expect(!piece.starts_with("\u0e35") && !piece.starts_with("\u0e48") && !piece.ends_with("\u0e40"),
           "Thai marks stay with their letter: " + piece);
  same(wam::divideText("👩‍👩‍👧 👍🏽 ok", {1, 1}), {"👩‍👩‍👧", "👍🏽 ok"}, "emoji stay whole");
  same(wam::divideText("", {1, 1}), {"", ""}, "nothing");
  same(wam::divideText("one two", {}), {}, "nowhere");
  expect(wam::divideText("one two", {0, 0}).size() == 2, "no widths");
}

void splitting() {
  const Cue paragraph{kSecond, 13 * kSecond,
                      "Good morning. Today we are going to talk about the weather. Tomorrow it will rain in the north of the "
                      "country. But in the south it will be sunny. If you travel this weekend, take an umbrella."};
  const auto parts = wam::splitCue(paragraph);
  same(textsOf(parts), {"Good morning. Today we are going to talk about the weather.",
                        "Tomorrow it will rain in the north of the country. But in the south",
                        "it will be sunny. If you travel this weekend, take an umbrella."},
       "a paragraph is shown in turns of two lines");
  bool joined = parts.front().startNanoseconds == paragraph.startNanoseconds && parts.back().endNanoseconds == paragraph.endNanoseconds;
  for (std::size_t i = 0; i < parts.size(); ++i)
    joined &= parts[i].endNanoseconds - parts[i].startNanoseconds > 2 * kSecond &&
              (i == 0 || parts[i].startNanoseconds == parts[i - 1].endNanoseconds);
  expect(joined, "one after the other, over the same time");
  same(textsOf(wam::splitCue({0, kSecond, "Short."})), {"Short."}, "a short one stays");
  same(textsOf(wam::splitCue({0, kSecond, std::string(300, 'a')})), {std::string(300, 'a')}, "so does one with no place to cut");
  same(textsOf(wam::splitCue({0, kSecond, ""})), {""}, "and nothing stays nothing");
}

void wholeCues() {
  Fake fake;
  fake.answer = [](const std::string &text) {
    return text == "Hola, ¿cómo estás hoy?" ? "Hello, how are you today?" : "<" + text + ">";
  };
  same(textsOf(translated(spoken({"Hola, ¿cómo", "estás hoy?", "♪♪", "- Bien.\n- Mal.", "♪ La la ♪", "12:30"}), fake)),
       {"Hello, how are", "you today?", "♪♪", "- <Bien.>\n- <Mal.>", "♪ <La la> ♪", "12:30"},
       "translated cues keep dashes, notes and numbers");
  fake.answer = [](const std::string &) { return "The first half of this is long and so is the second half of it."; };
  same(textsOf(translated(spoken({"Uno dos tres\ncuatro cinco."}), fake)),
       {"The first half of this is long\nand so is the second half of it."}, "a wrapped cue is wrapped again");
  same(textsOf(translated(spoken({"Uno dos tres cuatro cinco."}), fake)),
       {"The first half of this is long and so is the second half of it."}, "and only a wrapped one");
  fake.answer = [](const std::string &text) { return text.starts_with("Hola") ? " \n" : "Yes."; };
  same(textsOf(translated(spoken({"Hola,", "amigo.", "Sí.", "♪"}), fake, 0, 2)), {"Hola,", "amigo.", "Yes.", "♪"},
       "a sentence without an answer keeps its own text, and its lines are counted");
}

void order() {
  Fake fake;
  std::vector<std::string> texts;
  for (int i = 0; i < 100; ++i)
    texts.push_back("Cue " + std::to_string(i) + ".");
  static_cast<void>(translated(spoken(texts), fake, 101.0));
  same(fake.asked.front(), {"Cue 50.", "Cue 51.", "Cue 49.", "Cue 52."}, "the playhead first, then outwards");
  expect(fake.asked.size() > 3, "and in steps");
}

void stopping() {
  Fake fake;
  fake.failure = "No.";
  auto cues = spoken({"Hola."});
  wam::detail::CancellationFlag flag;
  const auto run = [&] {
    return wam::translateCues(cues, "es", "en", fake, flag, {},
                              [](const auto &, double) { expect(false, "published after a failure"); }).error;
  };
  expect(run() == "No.", "a failure is reported");
  fake.failure.clear();
  fake.answer = [](const std::string &) { return std::string(); };
  cues = spoken({"Hola."});
  wam::detail::CancellationFlag silent;
  expect(!wam::translateCues(cues, "es", "en", fake, silent, {}, [](const auto &, double) {}).error.empty() &&
             cues[0].text == "Hola.", "and so is a translator with nothing to say");
  fake.asked.clear();
  fake.asked.push_back({});
  fake.failure.clear();
  fake.answer = [&](const std::string &) { flag.request(); return std::string("Hello."); };
  expect(run().empty() && cues[0].text == "Hola.", "a cancel during a batch ends it there");
  expect(run().empty() && fake.asked.size() == 2, "and nothing more is asked");
}

// Whatever a file holds, no cue is lost and every byte sequence is survived.
void hostile() {
  Fake fake;
  fake.answer = [](const std::string &text) { return std::string(text.rbegin(), text.rend()); };
  std::string huge;
  for (int i = 0; i < 4000; ++i)
    huge += "palabra ";
  static_cast<void>(translated(spoken({huge, huge, "\xff\xfe\x80", "a\xc3", "\xe2\x82", "\n\n", "-\n-\n-", "👍🏽",
                                       "\u202eabc\u202c", "- a\n\n- b", std::string(3, '\0') + "a", "...", "\"", "a", "(",
                                       "❤️ te quiero ❤️"}), fake));
  static_cast<void>(translated(std::vector<Cue>(20'000, Cue{0, kSecond, "igual"}), fake));
  static_cast<void>(translated({}, fake));
}

} // namespace

int main() {
  joining();
  dividing();
  splitting();
  wholeCues();
  order();
  stopping();
  hostile();
  if (failures == 0)
    std::cout << "cue translation checks passed\n";
  return failures == 0 ? 0 : 1;
}
