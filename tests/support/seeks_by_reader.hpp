#pragma once

#import <AVFoundation/AVFoundation.h>
#import <objc/runtime.h>

// While this lives, every movie seems to keep its media in another file, and
// seeks are served by an asset reader.
class SeeksByReader final {
 public:
  SeeksByReader()
      : method_(class_getInstanceMethod([AVSampleCursor class], @selector(currentChunkStorageURL))),
        real_(method_getImplementation(method_)),
        none_(imp_implementationWithBlock(^NSURL*(AVSampleCursor*) { return nil; })) {
    method_setImplementation(method_, none_);
  }
  ~SeeksByReader() {
    method_setImplementation(method_, real_);
    imp_removeBlock(none_);
  }

 private:
  Method method_;
  IMP real_, none_;
};
