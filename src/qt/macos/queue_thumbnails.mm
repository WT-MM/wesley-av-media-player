#include "qt/queue_thumbnails.hpp"

#include <QImage>
#include <QQmlEngine>
#include <QQuickImageProvider>
#include <QUrl>

#import <Foundation/Foundation.h>
#import <QuickLookThumbnailing/QuickLookThumbnailing.h>

#include <algorithm>

namespace wam::qt {
namespace {

// Drawn into an ARGB32 premultiplied QImage, the format Qt uploads directly.
QImage imageFrom(CGImageRef cg) {
  if (cg == nullptr)
    return {};
  const int width = static_cast<int>(std::min<size_t>(CGImageGetWidth(cg), kQueueThumbnailMaxEdge));
  const int height = static_cast<int>(std::min<size_t>(CGImageGetHeight(cg), kQueueThumbnailMaxEdge));
  if (width <= 0 || height <= 0)
    return {};
  QImage image(width, height, QImage::Format_ARGB32_Premultiplied);
  if (image.isNull())
    return {};
  image.fill(Qt::transparent);
  CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef context = CGBitmapContextCreate(
      image.bits(), static_cast<size_t>(width), static_cast<size_t>(height), 8,
      static_cast<size_t>(image.bytesPerLine()), space,
      static_cast<uint32_t>(kCGImageAlphaPremultipliedFirst) | static_cast<uint32_t>(kCGBitmapByteOrder32Host));
  CGColorSpaceRelease(space);
  if (context == nullptr)
    return {};
  CGContextDrawImage(context, CGRectMake(0, 0, width, height), cg);
  CGContextRelease(context);
  return image;
}

class ThumbnailResponse final : public QQuickImageResponse {
public:
  // QuickLook calls back on its own queue. The engine keeps a response alive
  // until finished() is emitted, which may be from any thread; the image is
  // written before that and read only after it.
  ThumbnailResponse(const QString &path, QSize size) {
    @autoreleasepool {
      NSURL *url = [NSURL fileURLWithPath:path.toNSString()];
      QLThumbnailGenerationRequest *request = [[QLThumbnailGenerationRequest alloc]
            initWithFileAtURL:url
                         size:CGSizeMake(size.width(), size.height())
                        scale:1.0
          representationTypes:QLThumbnailGenerationRequestRepresentationTypeThumbnail];
      ThumbnailResponse *self = this;
      [QLThumbnailGenerator.sharedGenerator
          generateBestRepresentationForRequest:request
                             completionHandler:^(QLThumbnailRepresentation *thumbnail, NSError *) {
                               if (thumbnail != nil)
                                 self->image_ = imageFrom(thumbnail.CGImage);
                               emit self->finished();
                             }];
    }
  }

  QQuickTextureFactory *textureFactory() const override {
    return QQuickTextureFactory::textureFactoryForImage(image_);
  }
  // No error for a file QuickLook cannot picture: that is an ordinary
  // outcome (the row keeps its glyph), not a warning for the log.

private:
  QImage image_;
};

class ThumbnailProvider final : public QQuickAsyncImageProvider {
public:
  QQuickImageResponse *requestImageResponse(const QString &id, const QSize &requested) override {
    const QString path = QUrl::fromPercentEncoding(id.toUtf8());
    const QSize size(std::clamp(requested.width() > 0 ? requested.width() : 160, 16, kQueueThumbnailMaxEdge),
                     std::clamp(requested.height() > 0 ? requested.height() : 90, 16, kQueueThumbnailMaxEdge));
    return new ThumbnailResponse(path, size);
  }
};

} // namespace

void registerQueueThumbnailProvider(QQmlEngine &engine) {
  engine.addImageProvider(QStringLiteral("queuethumb"), new ThumbnailProvider);
}

} // namespace wam::qt
