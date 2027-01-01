#pragma once

#include "cancellation.hpp"

#include <string>
#include <vector>

namespace wam {

// Translates text on this computer. Calls block, so they belong on a worker.
class Translator {
public:
  // NoAnswer: the system did not say in time, or the question was cancelled.
  enum class Readiness { Unsupported, NeedsDownload, Ready, NoAnswer };
  struct Result {
    // One per text, in order; empty for a text that could not be translated.
    std::vector<std::string> texts;
    // Why there are none. Empty after success and after a cancel.
    std::string error;
  };

  virtual ~Translator() = default;
  virtual Readiness readiness(const std::string &from, const std::string &to,
                              const detail::CancellationFlag &cancellation) = 0;
  // The language `text` is in, as a code; empty when it cannot be told.
  virtual std::string identify(const std::string &text) = 0;
  virtual Result translate(const std::vector<std::string> &texts,
                           const std::string &from, const std::string &to,
                           const detail::CancellationFlag &cancellation) = 0;
};

} // namespace wam
