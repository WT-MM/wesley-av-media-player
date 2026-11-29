#pragma once
// HTTP(S) range-request byte source for network playback (WAMKit and the app).
//
// A SeekableByteReader over NSURLSession: every read is served from a bounded
// block cache (the wamnet Rust crate) and missing blocks are fetched with
// Range requests, with read-ahead. The server is treated as hostile: every
// status, Content-Range, length and identity header is validated, bodies are
// capped at what was asked for, and total buffered bytes are capped. Any
// failure is sticky and named; readAt() then fails fast.
#include "media/byte_source.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace wam::macos {

struct HttpReaderOptions {
  double timeoutSeconds{15};           // idle timeout of one request
  std::uint64_t maximumBufferBytes{32u << 20};
  std::uint32_t blockBytes{256u << 10};
  std::uint64_t readAheadBytes{1u << 20};
  unsigned maximumRedirects{5};
  // One credential header ("Name", "value"), e.g. an API key or bearer token
  // the host supplies; like URL credentials it is sent to the URL's origin
  // only and removed from any cross-origin redirect.
  std::string credentialHeaderName, credentialHeaderValue;
  // Test-support builds only (identity-gated seam): an extra trust anchor in
  // PEM, added beside the system roots for server-trust evaluation. Hostname,
  // validity and usage checks are unchanged. Empty in product use.
  std::string testTrustAnchorPem;
};

struct HttpReaderFailure {
  // A WAMKit refusal name: NetworkUnavailable, NetworkTimeout, HttpStatus,
  // RangeRequestsUnsupported, ResourceChanged, ResourceTruncated,
  // RedirectRefused, NetworkResponseInvalid or TlsCertificateRefused.
  std::string name;
  std::string detail;
};

struct HttpReaderStatus {
  bool buffering{false};
  std::uint64_t contentLength{0};
  std::uint64_t residentBytes{0};
  std::uint64_t fetchedBytes{0};
  std::uint64_t requests{0};
  int lastStatus{0};
};

class HttpReader final : public wam::media::SeekableByteReader {
 public:
  // Called from network threads when buffering starts or stops.
  using Observer = std::function<void()>;
  // Null for a URL that is not absolute http(s).
  static std::shared_ptr<HttpReader> create(const std::string& url, HttpReaderOptions options,
                                            Observer observer);
  ~HttpReader() override;

  // Blocking: fetches the first block, learning the length and identity.
  [[nodiscard]] bool probe() noexcept;
  [[nodiscard]] std::uint64_t size() const noexcept override;
  [[nodiscard]] bool readAt(std::uint64_t offset, std::span<std::byte> destination) noexcept override;
  // Fails every pending and later read promptly (stop, close, replacement).
  void cancel() noexcept;
  [[nodiscard]] std::optional<HttpReaderFailure> failure() const;
  [[nodiscard]] HttpReaderStatus status() const;
  // The URL's last path component, for container routing hints.
  [[nodiscard]] std::string name() const;

  struct Core;

 private:
  explicit HttpReader(std::shared_ptr<Core> core) : core_(std::move(core)) {}
  std::shared_ptr<Core> core_;
};

}  // namespace wam::macos
