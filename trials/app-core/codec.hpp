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

}  // namespace app_core
