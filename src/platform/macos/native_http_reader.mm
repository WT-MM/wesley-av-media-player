#import "platform/macos/native_http_reader.hpp"
#include "wamkit/rust/wamnet.h"
#import <Foundation/Foundation.h>
#import <Security/Security.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <vector>

using namespace std::chrono_literals;

namespace wam::macos {

struct HttpReader::Core {
  NSURL* url{nil};             // without credentials
  NSString* origin{nil};       // scheme://host:port of `url`
  NSString* authorization{nil};  // Basic credentials, origin requests only
  NSString* credentialName{nil};   // the host's credential header, origin only
  NSString* credentialValue{nil};
  id anchor{nil};                  // SecCertificateRef; test-support seam only
  std::string tlsFailure;          // why the seam's trust evaluation refused
  HttpReaderOptions options;
  Observer observer;
  NSURLSession* session{nil};

  mutable std::mutex mutex;  // everything below
  std::condition_variable changed;
  // The single request in flight (fetchMutex serializes requests).
  std::mutex fetchMutex;
  NSURLSessionDataTask* task{nil};
  std::uint64_t expected{0};
  std::vector<std::uint8_t> body;
  NSHTTPURLResponse* response{nil};
  NSError* error{nil};
  bool done{false}, overflow{false}, redirectRefused{false}, rangeIgnored{false};
  unsigned redirects{0};

  wamnet_cache* cache{nullptr};
  std::uint64_t total{0};
  NSString* etag{nil};
  NSString* lastModified{nil};
  std::optional<HttpReaderFailure> failure;
  std::atomic<bool> cancelled{false};
  std::atomic<bool> buffering{false};
  std::atomic<std::uint64_t> fetched{0}, requests{0};
  std::atomic<int> lastStatus{0};

  ~Core() { wamnet_cache_free(cache); }

  void fail(const char* name, std::string detail) {
    std::lock_guard lock(mutex);
    if (!failure) failure = HttpReaderFailure{name, std::move(detail)};
  }
  static NSString* originOf(NSURL* url) {
    NSNumber* port = url.port;
    return [NSString stringWithFormat:@"%@://%@:%@", url.scheme.lowercaseString, url.host.lowercaseString,
                                      port ?: ([url.scheme.lowercaseString isEqualToString:@"https"] ? @443 : @80)];
  }

  // One Range request for [offset, offset + length). Blocking, bounded by the
  // session timeouts and by cancel(). Validates and caches the body.
  bool fetch(std::uint64_t offset, std::uint64_t length, bool probing);
  bool fetchInPool(std::uint64_t offset, std::uint64_t length, bool probing);
};

}  // namespace wam::macos

@interface WAMHttpReaderDelegate : NSObject <NSURLSessionDataDelegate>
@end
@implementation WAMHttpReaderDelegate {
  std::weak_ptr<wam::macos::HttpReader::Core> _core;
}
- (instancetype)initWithCore:(std::shared_ptr<wam::macos::HttpReader::Core>)core {
  if ((self = [super init])) _core = core;
  return self;
}
- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task
    willPerformHTTPRedirection:(NSHTTPURLResponse*)response newRequest:(NSURLRequest*)request
             completionHandler:(void (^)(NSURLRequest*))completion {
  auto core = _core.lock();
  if (!core) return completion(nil);
  NSString* scheme = request.URL.scheme.lowercaseString;
  std::unique_lock lock(core->mutex);
  ++core->redirects;
  // Only http(s), never more than the limit (which also ends loops).
  if (core->redirects > core->options.maximumRedirects ||
      !([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"])) {
    core->redirectRefused = true;
    return completion(nil);
  }
  // Credentials never leave the origin they were given for.
  NSMutableURLRequest* next = [request mutableCopy];
  if (![wam::macos::HttpReader::Core::originOf(request.URL) isEqualToString:core->origin]) {
    [next setValue:nil forHTTPHeaderField:@"Authorization"];
    if (core->credentialName) [next setValue:nil forHTTPHeaderField:core->credentialName];
  }
  completion(next);
}
#if defined(WAMKIT_ENABLE_TEST_SUPPORT)
// Test seam: evaluates server trust with the test CA as an extra anchor. The
// system's own checks (hostname, validity, usage) all still apply.
- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task
    didReceiveChallenge:(NSURLAuthenticationChallenge*)challenge
      completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition, NSURLCredential*))completion {
  auto core = _core.lock();
  SecTrustRef trust = challenge.protectionSpace.serverTrust;
  if (!core || !core->anchor || !trust ||
      ![challenge.protectionSpace.authenticationMethod isEqualToString:NSURLAuthenticationMethodServerTrust])
    return completion(NSURLSessionAuthChallengePerformDefaultHandling, nil);
  SecTrustSetAnchorCertificates(trust, (__bridge CFArrayRef)@[ core->anchor ]);
  SecTrustSetAnchorCertificatesOnly(trust, false);
  CFErrorRef error = nullptr;
  if (SecTrustEvaluateWithError(trust, &error))
    return completion(NSURLSessionAuthChallengeUseCredential, [NSURLCredential credentialForTrust:trust]);
  {
    std::lock_guard lock(core->mutex);
    NSError* reason = (__bridge_transfer NSError*)error;
    const char* kind = reason.code == errSecCertificateExpired ? "CertificateExpired"
                     : reason.code == errSecHostNameMismatch ? "CertificateHostMismatch"
                     : "CertificateUntrusted";
    core->tlsFailure = std::string(kind) + ": " + (reason.localizedDescription.UTF8String ?: "");
  }
  completion(NSURLSessionAuthChallengeCancelAuthenticationChallenge, nil);
}
#endif
- (void)URLSession:(NSURLSession*)session dataTask:(NSURLSessionDataTask*)task
    didReceiveResponse:(NSURLResponse*)response
     completionHandler:(void (^)(NSURLSessionResponseDisposition))completion {
  auto core = _core.lock();
  if (!core) return completion(NSURLSessionResponseCancel);
  std::lock_guard lock(core->mutex);
  core->response = [response isKindOfClass:NSHTTPURLResponse.class] ? (NSHTTPURLResponse*)response : nil;
  // A 200 to a Range request is the whole resource: stop before downloading it.
  if (core->response.statusCode == 200) {
    core->rangeIgnored = true;
    return completion(NSURLSessionResponseCancel);
  }
  completion(core->response.statusCode == 206 ? NSURLSessionResponseAllow : NSURLSessionResponseCancel);
}
- (void)URLSession:(NSURLSession*)session dataTask:(NSURLSessionDataTask*)task didReceiveData:(NSData*)data {
  auto core = _core.lock();
  if (!core) return;
  std::lock_guard lock(core->mutex);
  // Never hold more than was asked for.
  if (core->body.size() + data.length > core->expected) {
    core->overflow = true;
    [task cancel];
    return;
  }
  const auto* bytes = static_cast<const std::uint8_t*>(data.bytes);
  core->body.insert(core->body.end(), bytes, bytes + data.length);
}
- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)error {
  auto core = _core.lock();
  if (!core) return;
  {
    std::lock_guard lock(core->mutex);
    if (task != core->task) return;
    core->error = error;
    core->done = true;
  }
  core->changed.notify_all();
}
@end

namespace wam::macos {

bool HttpReader::Core::fetch(std::uint64_t offset, std::uint64_t length, bool probing) {
  // Demux workers read through here and have no autorelease pool of their
  // own; without one each request's Foundation objects would pile up until
  // the thread exits.
  @autoreleasepool {
    return fetchInPool(offset, length, probing);
  }
}

bool HttpReader::Core::fetchInPool(std::uint64_t offset, std::uint64_t length, bool probing) {
  NSMutableURLRequest* request = [NSMutableURLRequest requestWithURL:url
                                                         cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                                                     timeoutInterval:options.timeoutSeconds];
  [request setValue:[NSString stringWithFormat:@"bytes=%llu-%llu", offset, offset + length - 1]
      forHTTPHeaderField:@"Range"];
  // A transfer encoding would change what the byte offsets mean.
  [request setValue:@"identity" forHTTPHeaderField:@"Accept-Encoding"];
  if (authorization) [request setValue:authorization forHTTPHeaderField:@"Authorization"];
  if (credentialName) [request setValue:credentialValue forHTTPHeaderField:credentialName];
  {
    std::lock_guard lock(mutex);
    if (cancelled || failure) return false;
    body.clear();
    body.reserve(std::size_t(std::min<std::uint64_t>(length, 4u << 20)));
    expected = length;
    response = nil;
    error = nil;
    done = overflow = redirectRefused = rangeIgnored = false;
    tlsFailure.clear();
    redirects = 0;
    task = [session dataTaskWithRequest:request];
  }
  ++requests;
  [task resume];
  const auto began = std::chrono::steady_clock::now();
  bool announced = false;
  {
    std::unique_lock lock(mutex);
    while (!done) {
      changed.wait_for(lock, 50ms);
      if (cancelled) {
        [task cancel];
        break;
      }
      // Buffering is a read that has waited on the network for 200 ms.
      if (!announced && std::chrono::steady_clock::now() - began > 200ms) {
        announced = true;
        buffering = true;
        lock.unlock();
        if (observer) observer();
        lock.lock();
      }
    }
  }
  if (announced) {
    buffering = false;
    if (observer) observer();
  }
  std::unique_lock lock(mutex);
  task = nil;
  if (cancelled) return false;
  const int statusCode = response ? int(response.statusCode) : 0;
  lastStatus = statusCode;
  const auto refuse = [&](const char* name, std::string detail) {
    if (!failure) failure = HttpReaderFailure{name, std::move(detail)};
    return false;
  };
  if (!tlsFailure.empty()) return refuse("TlsCertificateRefused", tlsFailure);
  if (error && error.code <= NSURLErrorSecureConnectionFailed && error.code >= NSURLErrorClientCertificateRequired) {
    const char* kind = error.code == NSURLErrorServerCertificateHasBadDate ||
                               error.code == NSURLErrorServerCertificateNotYetValid
                           ? "CertificateExpired"
                           : "CertificateUntrusted";
    return refuse("TlsCertificateRefused", std::string(kind) + ": " + error.localizedDescription.UTF8String);
  }
  if (error && error.code == NSURLErrorTimedOut) return refuse("NetworkTimeout", error.localizedDescription.UTF8String);
  if (redirectRefused) return refuse("RedirectRefused", "a redirect left http(s) or exceeded the limit");
  if (rangeIgnored) return refuse("RangeRequestsUnsupported", "the server answered a Range request with the whole resource");
  if (overflow) return refuse("NetworkResponseInvalid", "the response body exceeded the requested range");
  if (statusCode >= 300 && statusCode != 206)
    return refuse("HttpStatus", "HTTP " + std::to_string(statusCode));
  if (error && !response) return refuse("NetworkUnavailable", error.localizedDescription.UTF8String);
  NSString* encoding = [response valueForHTTPHeaderField:@"Content-Encoding"];
  if (encoding.length && ![encoding.lowercaseString isEqualToString:@"identity"])
    return refuse("NetworkResponseInvalid", "the response is content-encoded");
  NSString* range = [response valueForHTTPHeaderField:@"Content-Range"];
  const char* rangeText = range.UTF8String ?: "";
  std::uint64_t first = 0, last = 0, size = 0;
  if (!wamnet_parse_content_range(rangeText, std::strlen(rangeText), &first, &last, &size) ||
      first != offset || last >= offset + length)
    return refuse("NetworkResponseInvalid", std::string("unusable Content-Range: ") + rangeText);
  // Identity: the same length and validators as the first response.
  NSString* tag = [response valueForHTTPHeaderField:@"ETag"];
  NSString* modified = [response valueForHTTPHeaderField:@"Last-Modified"];
  if (probing) {
    total = size;
    etag = tag;
    lastModified = modified;
    cache = wamnet_cache_new(total, options.blockBytes,
                             std::max<std::uint64_t>(options.maximumBufferBytes, options.blockBytes));
    if (!cache) return refuse("NetworkResponseInvalid", "unusable resource length");
  } else if (size != total || (etag && ![tag isEqualToString:etag]) ||
             (lastModified && ![modified isEqualToString:lastModified])) {
    return refuse("ResourceChanged", "the resource changed while it was being read");
  }
  // A response may stop early only at the resource's end.
  const std::uint64_t delivered = last - first + 1;
  if (error || body.size() != delivered || (delivered != length && last + 1 != total))
    return refuse("ResourceTruncated", "received " + std::to_string(body.size()) + " of " +
                                           std::to_string(delivered) + " bytes");
  // The probe may ask past a short resource's end; it then stores what exists.
  if (!wamnet_cache_insert(cache, first, body.data(), body.size()))
    return refuse("NetworkResponseInvalid", "a response did not fit the block grid");
  fetched += body.size();
  return true;
}

std::shared_ptr<HttpReader> HttpReader::create(const std::string& text, HttpReaderOptions options,
                                               Observer observer) {
  NSURLComponents* components = [NSURLComponents componentsWithString:@(text.c_str())];
  NSString* scheme = components.scheme.lowercaseString;
  if (!components.host.length || !([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"]))
    return nullptr;
  if (options.blockBytes == 0 || options.timeoutSeconds <= 0) return nullptr;
  auto core = std::make_shared<Core>();
  if (components.user.length) {
    NSString* pair = [NSString stringWithFormat:@"%@:%@", components.user, components.password ?: @""];
    core->authorization = [@"Basic " stringByAppendingString:
        [[pair dataUsingEncoding:NSUTF8StringEncoding] base64EncodedStringWithOptions:0]];
  }
  components.user = nil;
  components.password = nil;
  if (!options.credentialHeaderName.empty()) {
    core->credentialName = @(options.credentialHeaderName.c_str());
    core->credentialValue = @(options.credentialHeaderValue.c_str());
  }
#if defined(WAMKIT_ENABLE_TEST_SUPPORT)
  if (!options.testTrustAnchorPem.empty()) {
    NSString* pem = @(options.testTrustAnchorPem.c_str());
    NSRange begin = [pem rangeOfString:@"-----BEGIN CERTIFICATE-----"];
    NSRange end = [pem rangeOfString:@"-----END CERTIFICATE-----"];
    if (begin.location != NSNotFound && end.location != NSNotFound && end.location > begin.location) {
      NSString* body = [pem substringWithRange:NSMakeRange(NSMaxRange(begin), end.location - NSMaxRange(begin))];
      NSData* der = [[NSData alloc] initWithBase64EncodedString:body options:NSDataBase64DecodingIgnoreUnknownCharacters];
      if (der) core->anchor = (__bridge_transfer id)SecCertificateCreateWithData(nullptr, (__bridge CFDataRef)der);
    }
  }
#endif
  core->url = components.URL;
  if (!core->url) return nullptr;
  core->origin = Core::originOf(core->url);
  core->options = options;
  core->observer = std::move(observer);
  NSURLSessionConfiguration* configuration = NSURLSessionConfiguration.ephemeralSessionConfiguration;
  configuration.timeoutIntervalForRequest = options.timeoutSeconds;
  configuration.timeoutIntervalForResource = options.timeoutSeconds * 8;
  configuration.HTTPShouldSetCookies = NO;
  configuration.HTTPCookieStorage = nil;
  configuration.URLCredentialStorage = nil;
  configuration.URLCache = nil;
  configuration.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
  NSOperationQueue* queue = [NSOperationQueue new];
  queue.maxConcurrentOperationCount = 1;
  core->session = [NSURLSession sessionWithConfiguration:configuration
                                                delegate:[[WAMHttpReaderDelegate alloc] initWithCore:core]
                                           delegateQueue:queue];
  return std::shared_ptr<HttpReader>(new HttpReader(std::move(core)));
}

HttpReader::~HttpReader() {
  cancel();
  [core_->session invalidateAndCancel];
}

bool HttpReader::probe() noexcept {
  std::lock_guard fetching(core_->fetchMutex);
  return core_->fetch(0, core_->options.blockBytes, true);
}

std::uint64_t HttpReader::size() const noexcept {
  std::lock_guard lock(core_->mutex);
  return core_->total;
}

bool HttpReader::readAt(std::uint64_t offset, std::span<std::byte> destination) noexcept {
  auto& core = *core_;
  std::uint64_t copied = 0;
  const std::uint64_t length = destination.size();
  for (;;) {
    std::uint64_t at = 0, span = 0;
    {
      std::lock_guard lock(core.mutex);
      if (core.cancelled || core.failure || !core.cache) return false;
      if (offset > core.total || length > core.total - offset) return false;
      copied += wamnet_cache_read(core.cache, offset + copied,
                                  reinterpret_cast<std::uint8_t*>(destination.data()) + copied,
                                  std::size_t(length - copied));
      if (copied == length) return true;
      if (!wamnet_cache_missing(core.cache, offset + copied, length - copied, core.options.readAheadBytes, &at,
                                &span))
        return false;
    }
    std::lock_guard fetching(core.fetchMutex);
    {
      // Another reader may have fetched it while this one waited.
      std::lock_guard lock(core.mutex);
      std::uint64_t again = 0, againSpan = 0;
      if (!wamnet_cache_missing(core.cache, at, span, span, &again, &againSpan)) continue;
      at = again;
      span = againSpan;
    }
    if (!core.fetch(at, span, false)) return false;
  }
}

void HttpReader::cancel() noexcept {
  {
    std::lock_guard lock(core_->mutex);
    core_->cancelled = true;
    [core_->task cancel];
  }
  core_->changed.notify_all();
}

std::optional<HttpReaderFailure> HttpReader::failure() const {
  std::lock_guard lock(core_->mutex);
  return core_->failure;
}

HttpReaderStatus HttpReader::status() const {
  std::lock_guard lock(core_->mutex);
  return {core_->buffering, core_->total, core_->cache ? wamnet_cache_resident_bytes(core_->cache) : 0,
          core_->fetched, core_->requests, core_->lastStatus};
}

std::string HttpReader::name() const {
  NSString* last = core_->url.lastPathComponent;
  return last.length && ![last isEqualToString:@"/"] ? last.UTF8String : "media";
}

}  // namespace wam::macos
