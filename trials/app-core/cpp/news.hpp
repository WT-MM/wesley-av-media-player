// What is said to the rest of the app. Whoever holds a `News` cannot talk to an
// engine: it takes no effect that is for one.
#pragma once

#include <iterator>
#include <utility>
#include <vector>

#include "messages.hpp"

namespace app_core {

template <class E> inline constexpr bool kForEngine = indexOf<Effect, E> <= indexOf<Effect, effect::Preview>;

class News {
 public:
  template <class E> requires(!kForEngine<E>) void say(E effect) { said_.emplace_back(std::move(effect)); }
  template <class M> void tell(M message) { say(effect::Tell{std::move(message)}); }
  void into(std::vector<Effect>& out) { std::move(said_.begin(), said_.end(), std::back_inserter(out)); }

 private:
  std::vector<Effect> said_;
};

}  // namespace app_core
