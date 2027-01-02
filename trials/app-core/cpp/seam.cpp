// app_core.h for the core. Nothing is thrown across it.
#include <algorithm>
#include <span>

#include "app_core.h"
#include "codec.hpp"
#include "core.hpp"

namespace {

app_core::WindowCore* core(std::uint64_t handle) { return reinterpret_cast<app_core::WindowCore*>(static_cast<std::uintptr_t>(handle)); }

// One more than the number of bytes, or minus the bytes that did not fit, minus one.
std::int64_t give(const app_core::Bytes& bytes, std::uint8_t* into, std::size_t room) {
  const auto size = static_cast<std::int64_t>(bytes.size());
  if (bytes.size() > room) return -size - 1;
  std::copy(bytes.begin(), bytes.end(), into);
  return size + 1;
}

}  // namespace

extern "C" {

std::uint64_t app_core_new(void) try {
  return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(new app_core::WindowCore));
} catch (...) { return 0; }

std::int64_t app_core_send(std::uint64_t handle, const std::uint8_t* event, std::size_t length, std::uint8_t* into, std::size_t room) try {
  const auto message = app_core::unpack<app_core::Event>(std::span(event, length));
  return message ? give(app_core::pack(core(handle)->update(*message)), into, room) : APP_CORE_UNREADABLE;
} catch (...) { return 0; }

std::int64_t app_core_show(std::uint64_t handle, std::uint8_t* into, std::size_t room) try {
  return give(app_core::pack(core(handle)->view()), into, room);
} catch (...) { return 0; }

std::int32_t app_core_free(std::uint64_t handle) {
  delete core(handle);
  return handle != 0 ? 1 : 2;
}

}  // extern "C"
