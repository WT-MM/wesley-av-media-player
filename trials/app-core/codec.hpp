// The messages of schema.py as bytes, as Blood's bind.Pack writes them, and as
// one line of text, which is what recordings and failures are kept in. Made for
// Event, Effect, Effects, View and Settings; the templates are slow to compile,
// so codec.cpp has them.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "messages.hpp"

namespace app_core {

using Bytes = std::vector<std::uint8_t>;
using Effects = std::vector<Effect>;

template <class T> [[nodiscard]] Bytes pack(const T& value);
template <class T> [[nodiscard]] std::optional<T> unpack(std::span<const std::uint8_t> bytes);
// Open{source:{name:"a",local:true,folder:true},memory:-,resume:0,text:[]}
template <class T> [[nodiscard]] std::string text(const T& value);
template <class T> [[nodiscard]] std::optional<T> parse(std::string_view line);

// Calls visit(name, field) for the fields of a record.
template <class T, class F> void eachField(T& record, F&& visit) {
  std::remove_const_t<T>::each([&](auto&&... parts) {
    const auto pairs = [&]<class Name, class Member, class... Rest>(auto& self, Name name, Member member, Rest... rest) -> void {
      visit(name, record.*member);
      if constexpr (sizeof...(Rest) != 0) self(self, rest...);
    };
    if constexpr (sizeof...(parts) != 0) pairs(pairs, parts...);
  });
}

}  // namespace app_core
