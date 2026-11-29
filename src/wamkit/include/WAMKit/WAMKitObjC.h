#ifndef WAMKIT_OBJC_H
#define WAMKIT_OBJC_H
#if defined(__OBJC__)
#import <AppKit/AppKit.h>
#import <WAMKit/WAMKit.h>
NS_ASSUME_NONNULL_BEGIN
WAM_EXPORT @interface WAMPresentationView : NSView
- (instancetype)initWithFrame:(NSRect)frame NS_UNAVAILABLE;
- (instancetype)initWithCoder:(NSCoder *)coder NS_UNAVAILABLE;
@end
__attribute__((swift_attr("@MainActor"))) WAM_EXPORT @interface WAMPlayer : NSObject
@property(nonatomic, readonly) WAMPresentationView *presentationView;
@property(nonatomic, copy, nullable) void (^eventHandler)(const wam_event_t *event);
- (nullable instancetype)initWithError:(NSError **)error;
- (instancetype)init NS_UNAVAILABLE;
- (BOOL)openFileURL:(NSURL *)url initialPosition:(wam_time_t)position paused:(BOOL)paused error:(NSError **)error;
- (BOOL)setPaused:(BOOL)paused error:(NSError **)error;
- (BOOL)seekToTime:(wam_time_t)target error:(NSError **)error;
- (BOOL)closeWithError:(NSError **)error;
/* Gain 0-4; rate in 64ths (16-256). Like the commands above, YES reports
   acceptance; the terminal result arrives through eventHandler. */
- (BOOL)setVolume:(float)gain error:(NSError **)error;
- (BOOL)setMuted:(BOOL)muted error:(NSError **)error;
- (BOOL)setRateUnitsPer64:(uint32_t)units preservePitch:(BOOL)preservePitch error:(NSError **)error;
- (BOOL)stopWithError:(NSError **)error;
- (BOOL)setMetricsEnabled:(BOOL)enabled error:(NSError **)error;
@property(nonatomic, readonly) wam_snapshot_t snapshot;
@end
/* NSError userInfo keys on every WAMKitErrorDomain error (NSNumber/NSString).
   The NSError code is the wam_refusal_t from -initWithError: but the
   wam_status_t from commands (kept for compatibility); read these keys to get
   either unambiguously. Macros, so they add no exported symbols. */
#define WAMKitStatusKey @"WAMKitStatus"
#define WAMKitRefusalCodeKey @"WAMKitRefusalCode"
#define WAMKitRefusalNameKey @"WAMKitRefusalName"
NS_ASSUME_NONNULL_END
#endif
#endif
