#include "shown_picture.hpp"

#import <AVFoundation/AVFoundation.h>

std::vector<unsigned char> shownPicture(const std::filesystem::path& file, int width,
                                        int height, double seconds) {
  @autoreleasepool {
    AVURLAsset* asset = [AVURLAsset assetWithURL:[NSURL fileURLWithPath:@(file.c_str())]];
    AVAssetImageGenerator* generator =
        [AVAssetImageGenerator assetImageGeneratorWithAsset:asset];
    generator.appliesPreferredTrackTransform = YES;
    generator.requestedTimeToleranceBefore = generator.requestedTimeToleranceAfter = kCMTimeZero;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CGImageRef image = [generator copyCGImageAtTime:CMTimeMakeWithSeconds(seconds, 600) actualTime:nullptr error:nil];
#pragma clang diagnostic pop
    if (image == nullptr) return {};
    std::vector<unsigned char> pixels(static_cast<std::size_t>(width) * height * 4);
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context =
        CGBitmapContextCreate(pixels.data(), width, height, 8, width * 4, srgb,
                              static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipLast));
    CGContextDrawImage(context, CGRectMake(0, 0, width, height), image);
    CGContextRelease(context);
    CGColorSpaceRelease(srgb);
    CGImageRelease(image);
    std::vector<unsigned char> rgb;
    for (std::size_t i = 0; i < pixels.size(); ++i)
      if (i % 4 != 3) rgb.push_back(pixels[i]);
    return rgb;
  }
}
