// A value that does not just vanish: it is taken out by whoever sees to what it
// leaves behind. What Blood's `linear` checks when compiling is checked here as
// far as C++ goes: a dropped `take` is a warning, and `put` over another one
// stops a debug build.
#pragma once

#include <cassert>
#include <optional>
#include <utility>

namespace app_core {

template <class T> class Held {
 public:
  void put(T value) {
    assert(!value_ && "what was held would be lost");
    value_.emplace(std::move(value));
  }
  [[nodiscard]] T take() {
    assert(value_);
    T value = std::move(*value_);
    value_.reset();
    return value;
  }
  explicit operator bool() const { return value_.has_value(); }
  T& operator*() { return *value_; }
  const T& operator*() const { return *value_; }
  T* operator->() { return &*value_; }
  const T* operator->() const { return &*value_; }

 private:
  std::optional<T> value_;
};

}  // namespace app_core
