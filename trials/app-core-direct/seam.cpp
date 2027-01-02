// The direct route behind app_core.h.
#include <cstring>
#include <memory>

#include "app_core.h"
#include "core.hpp"

namespace {
using app_core::direct::Core;

template <class T> std::int64_t give(const T& value, std::uint8_t* into, std::size_t room) {
  const auto bytes = app_core::pack(value);
  if (bytes.size() > room) return -static_cast<std::int64_t>(bytes.size()) - 1;
  std::memcpy(into, bytes.data(), bytes.size());
  return static_cast<std::int64_t>(bytes.size()) + 1;
}
Core& of(std::uint64_t core) { return *reinterpret_cast<Core*>(core); }  // NOLINT: a handle
}  // namespace

extern "C" {
std::uint64_t app_core_new() { return reinterpret_cast<std::uint64_t>(new Core); }
std::int64_t app_core_send(std::uint64_t core, const std::uint8_t* event, std::size_t length, std::uint8_t* into, std::size_t room) {
  const auto read = app_core::unpack<app_core::Event>({event, length});
  return read ? give(of(core).send(*read), into, room) : APP_CORE_UNREADABLE;
}
std::int64_t app_core_show(std::uint64_t core, std::uint8_t* into, std::size_t room) { return give(of(core).view(), into, room); }
std::int32_t app_core_free(std::uint64_t core) { return delete &of(core), 1; }
}
