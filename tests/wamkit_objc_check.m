// Runtime check of the Objective-C WAMPlayer facade (no media, no window).
#import <WAMKit/WAMKitObjC.h>
#include <stdio.h>
#include <stdlib.h>

static int checks = 0;
#define EXPECT(condition) do { if (!(condition)) { fprintf(stderr, "WAMPlayer check failed: line %d: %s\n", __LINE__, #condition); exit(1); } ++checks; } while (0)

static void expectRefusal(NSError *error, wam_status_t status, NSString *name) {
  EXPECT([error.domain isEqualToString:@"WAMKitErrorDomain"]);
  EXPECT(error.code == status);
  EXPECT([error.userInfo[WAMKitStatusKey] unsignedIntValue] == status);
  EXPECT([error.userInfo[WAMKitRefusalNameKey] isEqualToString:name]);
}

int main(void) {
  @autoreleasepool {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
    NSError *error = nil;
    WAMPlayer *player = [[WAMPlayer alloc] initWithError:&error];
    EXPECT(player && !error);
    EXPECT(player.presentationView != nil);
    EXPECT(player.snapshot.state == WAM_EMPTY && player.snapshot.requested_paused == 1);

    EXPECT(![player setVolume:5 error:&error]);
    expectRefusal(error, WAM_INVALID_ARGUMENT, @"InvalidVolume");
    EXPECT([error.userInfo[WAMKitRefusalCodeKey] unsignedIntValue] == WAM_REASON_INVALID_VOLUME);
    EXPECT(![player setRateUnitsPer64:8 preservePitch:YES error:&error]);
    expectRefusal(error, WAM_INVALID_ARGUMENT, @"RateUnsupported");
    EXPECT([player setVolume:0.5f error:&error]);
    EXPECT([player setMuted:YES error:&error]);
    EXPECT([player setRateUnitsPer64:96 preservePitch:NO error:&error]);
    EXPECT([player setMetricsEnabled:YES error:&error]);
    EXPECT([player setMetricsEnabled:NO error:&error]);
    EXPECT([player stopWithError:&error]);

    __block unsigned results = 0;
    __block BOOL closed = NO;
    player.eventHandler = ^(const wam_event_t *event) {
      if (event->kind == WAM_EVENT_RESULT) ++results;
      if (event->kind == WAM_EVENT_RESULT && event->snapshot.state == WAM_PLAYER_CLOSED) closed = YES;
    };
    EXPECT([player closeWithError:&error]);
    NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:15];
    while (!closed && [deadline timeIntervalSinceNow] > 0)
      [[NSRunLoop mainRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
    EXPECT(closed && results == 5); // volume, mute, rate, stop and close
    EXPECT(![player setPaused:NO error:&error]);
    expectRefusal(error, WAM_CLOSED, @"");
    printf("WAMPlayer checks passed: %d\n", checks);
  }
  return 0;
}
