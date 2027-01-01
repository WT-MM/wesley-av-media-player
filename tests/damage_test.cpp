// How much of a damaged film a viewer may miss before another player takes over.
// The numbers in media/damage.hpp are a judgement; these sentences say what they
// come to, so that a change to them is a change here.
#include "media/damage.hpp"
#include "support/expect.hpp"

namespace {
using wam::media::DamageCredit;
using wam::media::PictureDamage;

constexpr double kPicture{1.0 / 25};

// Plays a film of 25 pictures a second with a key frame every second. Every
// `every` seconds a picture is refused, `before` seconds before a key frame.
// Returns when the film was left, or 0.
double leftAt(double every, double before, int seconds = 3600) {
  PictureDamage damage;
  const int distance = static_cast<int>(every * 25);
  const int offset = 25 - static_cast<int>(before * 25);
  for (int i = 0; i < seconds * 25; ++i) {
    const double begin = i * kPicture;
    const double end = begin + kPicture;
    const bool key = i % 25 == 0;
    const bool refused = i > 25 && i % distance == offset;
    const bool goesOn = refused || damage.leavesOut(begin, key) ? damage.drop(begin, end, key) : damage.show(begin, end, key);
    if (!goesOn) return end;
  }
  return 0;
}

void lossesNowAndThenStay() {
  expect(leftAt(10, 0.8) == 0, "a still of 0.8 s every ten seconds goes on for an hour");
  const double often = leftAt(5, 0.8);
  expect(often > 20 && often < 45, "one every five seconds is left after about half a minute");
  const double always = leftAt(1, 0.8);
  expect(always > 3 && always < 8, "a film that stands still most of the time is left within seconds");
}

void oneStillMayLastThreeSeconds() {
  for (const double length : {2.9, 3.1}) {
    PictureDamage damage;
    bool stays = damage.show(0, kPicture, true);
    for (double at = kPicture; at < length + kPicture - 1e-9; at += kPicture) stays = damage.drop(at, at + kPicture, false) && stays;
    expect(stays == (length < DamageCredit::kFull), "a still ends at the credit");
    // The same when the source gives nothing of what it could not read.
    PictureDamage silent;
    stays = silent.show(0, kPicture, true);
    silent.lose();
    stays = silent.show(kPicture + length, 2 * kPicture + length, true) && stays;
    expect(stays == (length < DamageCredit::kFull), "also if nobody saw the pictures in it");
  }
}

void aSeekStartsAnew() {
  PictureDamage damage;
  static_cast<void>(damage.show(0, kPicture, true));
  static_cast<void>(damage.drop(1, 3.9, false));
  damage.restart();
  expect(!damage.waiting() && damage.drop(10, 10.04, true), "a seek waits for nothing and has full credit");
  expect(damage.totals().pictures == 2, "the count goes on");
  damage.restart();
  damage.lose();
  expect(damage.show(900, 900.04, true), "a loss before anything was shown is no still");
}

void theWrongDecoderIsNoDamage() {
  PictureDamage damage;
  expect(!damage.drop(0, kPicture, true), "the first picture of a film that is refused ends it at once");
}

// A decoder answers late. What is right is known only from its answers.
void answersComeLate() {
  PictureDamage damage;
  damage.tries(0);
  static_cast<void>(damage.show(0, kPicture, true));
  // Picture 1 is refused while 2, a key frame and 4 are already in the decoder.
  damage.tries(3);
  expect(!damage.leavesOut(4, false), "what follows a key frame goes to the decoder before its answer is there");
  static_cast<void>(damage.drop(1, 2, false));
  expect(damage.unusable(2, false), "a picture that came out behind a refused one is not shown");
  expect(damage.leavesOut(2.5, false), "one that is shown before the key frame is not even tried");
  expect(!damage.unusable(3, true), "the key frame is");
  static_cast<void>(damage.show(3, 4, true));
  expect(!damage.unusable(4, false) && damage.unusable(2.5, false), "then only what was shown before it needs what was lost");
}
}  // namespace

int main() {
  lossesNowAndThenStay();
  oneStillMayLastThreeSeconds();
  aSeekStartsAnew();
  theWrongDecoderIsNoDamage();
  answersComeLate();
  return failures ? 1 : 0;
}
