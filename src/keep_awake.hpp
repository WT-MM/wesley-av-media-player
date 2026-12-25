#pragma once

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#endif

namespace wam {

// Keeps an idle Mac from going to sleep while it lives. The display may still
// turn off, and closing the lid or choosing Sleep still works. macOS only.
class KeepAwake {
 public:
#ifdef __APPLE__
  KeepAwake() {
    if (IOPMAssertionCreateWithName(kIOPMAssertPreventUserIdleSystemSleep, kIOPMAssertionLevelOn,
                                    CFSTR("WAM is working on a file"), &assertion_) != kIOReturnSuccess)
      assertion_ = kIOPMNullAssertionID;
  }
  ~KeepAwake() {
    if (assertion_ != kIOPMNullAssertionID) IOPMAssertionRelease(assertion_);
  }
#else
  KeepAwake() {}
#endif
  KeepAwake(const KeepAwake&) = delete;
  KeepAwake& operator=(const KeepAwake&) = delete;

 private:
#ifdef __APPLE__
  IOPMAssertionID assertion_ = kIOPMNullAssertionID;
#endif
};

}  // namespace wam
