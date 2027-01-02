#pragma once

// Whether this process is keeping an idle Mac awake, as macOS itself lists it.

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <unistd.h>

inline bool preventsIdleSleep() {
  CFDictionaryRef processes = nullptr;
  if (IOPMCopyAssertionsByProcess(&processes) != kIOReturnSuccess || !processes) return false;
  const int pid = getpid();
  const CFNumberRef key = CFNumberCreate(nullptr, kCFNumberIntType, &pid);
  const auto held = static_cast<CFArrayRef>(CFDictionaryGetValue(processes, key));
  bool found = false;
  for (CFIndex i = 0; held && i < CFArrayGetCount(held); ++i) {
    const auto assertion = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(held, i));
    const auto type = CFDictionaryGetValue(assertion, kIOPMAssertionTypeKey);
    found |= type && CFEqual(type, kIOPMAssertPreventUserIdleSystemSleep);
  }
  CFRelease(key);
  CFRelease(processes);
  return found;
}
