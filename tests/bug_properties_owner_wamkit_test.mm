// The WAMKit half of the owner bug properties (bug_properties_owner_test.mm
// runs it). WAMKit's Engine -- the NativePlaybackOwner the C ABI embeds -- is
// private to src/wamkit/wamkit.mm, so this translation unit compiles that file
// itself with its private members opened, instead of linking the framework.
// Every header wamkit.mm includes is included first, so the access macro
// reaches only wamkit.mm's own text. ObjC++ with ARC.

#import <AppKit/AppKit.h>
#import "WAMKit/WAMKitObjC.h"
#include "media/environment_truth.hpp"
#include "platform/macos/native_embedding_support.hpp"
#include "platform/macos/native_layer_host_view.hpp"
#include "platform/macos/native_layer_video_output.hpp"
#include "platform/macos/native_open_preflight.hpp"
#include "platform/macos/native_playback_owner.hpp"
#include "platform/macos/native_surface_budget.hpp"
#include "platform/macos/native_test_seams.hpp"

#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wkeyword-macro"
#define private public
#include "wamkit/wamkit.mm"  // NOLINT(bugprone-suspicious-include)
#undef private
#pragma clang diagnostic pop

#include "support/property.hpp"
#include "support/process_wait.hpp"

namespace {

using wam::test::Random;
using wam::test::forAll;

// The public ABI code of each typed owner error, restated from WAMKit.h
// rather than read from wamkit.mm's table.
wam_refusal_t abiCode(NativeOwnerError error) {
  switch (error) {
    case NativeOwnerError::InternalProtocolViolation:
      return WAM_REASON_INTERNAL_PROTOCOL_VIOLATION;
    case NativeOwnerError::SessionBudgetExceeded:
      return WAM_REASON_SESSION_BUDGET_EXCEEDED;
    case NativeOwnerError::RetirementCapacityUnavailable:
      return WAM_REASON_RETIREMENT_CAPACITY_UNAVAILABLE;
    case NativeOwnerError::PresentationUnavailable:
      return WAM_REASON_PRESENTATION_UNAVAILABLE;
  }
  return WAM_REASON_NATIVE_DETAIL;
}

// Detail prose of every shape the owner and the session factory hand over:
// plain sentences, a refusal name (any of the ABI's, not only the code's own)
// alone or as a "Name: ..." prefix, chains of symbolic names, and nothing.
std::string detailText(Random& random) {
  static const char* const names[] = {
      "UnsupportedSourceScheme", "SourceAccessDenied", "UnsupportedContainer",
      "DecoderUnavailable", "PresentationUnavailable", "InvalidTime",
      "SeekOutOfRange", "SessionBudgetExceeded",
      "RetirementCapacityUnavailable", "AudioOutputUnavailable",
      "InternalProtocolViolation", "HeAacSbrDecoderDelayUnproven", "None"};
  static const char* const prose[] = {
      "Unable to create native playback.",
      "Native playback rejected media preparation.",
      "system tracked native video arbiter creation failed",
      "layer host refused", ""};
  std::string text;
  switch (random.range(0, 4)) {
    case 0: return random.pick(prose);
    case 1: return random.pick(names);
    case 2:
      text = std::string(random.pick(names)) + ": " + random.pick(prose);
      break;
    case 3:
      text = std::string(random.pick(names)) + ": " + random.pick(names) +
             ": " + random.pick(prose);
      break;
    default:
      text = std::string(random.pick(prose)) + " (" + random.pick(names) + ")";
      break;
  }
  return text;
}

// OW-02 (B105, f1d9f0b): WAMKit recovered its C ABI error code by
// prefix-matching the refusal prose against its name table, so the code
// depended on what the detail text happened to start with.
// Rule: the ABI code an owner refusal reaches the host with is a function of
// the typed NativeOwnerError alone; the detail text (whatever names it
// contains) only travels as detail. ownerError is InternalProtocolViolation.
void abiCodeIsAFunctionOfTheTypedCode(Engine& engine) {
  forAll("OW-02 ABI error code depends only on the typed owner code", 0xB9100,
         400, [&](Random& random, std::ostream& describe) {
    const auto code = static_cast<NativeOwnerError>(random.range(0, 3));
    const std::string detail = detailText(random);
    const bool generic = random.chance(1, 5);
    describe << (generic ? "ownerError" : nativeOwnerErrorName(code)) << " \""
             << detail << '"';
    engine.refusal = {};
    if (generic) {
      engine.ownerError(detail.c_str());
    } else {
      engine.surfaceNativeError(code, detail.c_str());
    }
    const wam_refusal_t expected =
        generic ? WAM_REASON_INTERNAL_PROTOCOL_VIOLATION : abiCode(code);
    describe << " -> " << engine.refusal.code << " (" << engine.refusal.name
             << "), expected " << expected;
    return engine.refusal.code == expected &&
           std::strcmp(engine.refusal.detail, detail.c_str()) == 0;
  });
}

// ARC can drop the last reference on any thread. The detached view's
// lifetime witnesses the public wrapper's ownership of the native handle.
void offMainReleaseDisposesPlayer() {
  __weak WAMPresentationView* view;
  @autoreleasepool {
    WAMPlayer* player = [[WAMPlayer alloc] initWithError:nullptr];
    REQUIRE(player != nil);
    view = player.presentationView;
    REQUIRE(view != nil);
    std::thread([&player] { @autoreleasepool { player = nil; } }).join();
  }
  EXPECT(waitUntil([&] { @autoreleasepool { return view == nil; } },
                   std::chrono::seconds(2), [] {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.002, true);
  }));
}

}  // namespace

int bugPropertiesOwnerWamkitMain() {
  const int before = failures;
  offMainReleaseDisposesPlayer();
  std::shared_ptr<Engine> engine;
  try {
    engine = std::make_shared<Engine>();
  } catch (const std::exception& exception) {
    std::cerr << "FAIL: WAMKit engine construction: " << exception.what()
              << '\n';
    return 1;
  }
  abiCodeIsAFunctionOfTheTypedCode(*engine);
  engine->dispose();
  return failures == before ? 0 : 1;
}
