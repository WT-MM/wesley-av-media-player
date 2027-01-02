#include "codec.hpp"

#include <bit>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <type_traits>
#include <utility>

namespace app_core {
namespace {

template <class T> struct ListOf : std::false_type {};
template <class T> struct ListOf<std::vector<T>> : std::true_type {};
template <class T> struct MaybeOf : std::false_type {};
template <class T> struct MaybeOf<std::optional<T>> : std::true_type {};
template <class T> concept Choice = requires { typename T::Value; T::kNames; };
template <class T> concept Record = requires { T::each([](auto&&...) {}); };

template <class T, class F> void eachField(T& record, F&& visit) {
  std::remove_const_t<T>::each([&](auto&&... parts) {
    const auto pairs = [&]<class Name, class Member, class... Rest>(auto& self, Name name, Member member, Rest... rest) -> void {
      visit(name, record.*member);
      if constexpr (sizeof...(Rest) != 0) self(self, rest...);
    };
    if constexpr (sizeof...(parts) != 0) pairs(pairs, parts...);
  });
}

template <class T, class F> void choose(T& choice, std::size_t index, F&& visit) {
  [&]<std::size_t... I>(std::index_sequence<I...>) {
    ((I == index ? visit(choice.value.template emplace<I>()) : void()), ...);
  }(std::make_index_sequence<std::variant_size_v<typename T::Value>>{});
}

// --- Bytes

inline void putCount(Bytes& out, std::uint64_t value) {
  for (; value >= 0x80; value >>= 7) out.push_back(static_cast<std::uint8_t>(value | 0x80));
  out.push_back(static_cast<std::uint8_t>(value));
}

template <class T> void put(Bytes& out, const T& value) {
  if constexpr (std::is_same_v<T, bool>) out.push_back(value);
  else if constexpr (std::is_enum_v<T>) out.push_back(static_cast<std::uint8_t>(value));
  else if constexpr (std::is_same_v<T, std::int32_t>)
    putCount(out, static_cast<std::uint32_t>(value) << 1 ^ static_cast<std::uint32_t>(value >> 31));
  else if constexpr (std::is_unsigned_v<T>) putCount(out, value);
  else if constexpr (std::is_same_v<T, double>) {
    const auto bits = std::bit_cast<std::uint64_t>(value);
    for (int i = 0; i != 8; ++i) out.push_back(static_cast<std::uint8_t>(bits >> 8 * i));
  } else if constexpr (std::is_same_v<T, std::string>) {
    putCount(out, value.size());
    out.insert(out.end(), value.begin(), value.end());
  } else if constexpr (ListOf<T>::value) {
    putCount(out, value.size());
    for (const auto& each : value) put(out, each);
  } else if constexpr (MaybeOf<T>::value) {
    out.push_back(value.has_value());
    if (value) put(out, *value);
  } else if constexpr (Choice<T>) {
    out.push_back(static_cast<std::uint8_t>(value.value.index()));
    std::visit([&](const auto& each) { put(out, each); }, value.value);
  } else {
    static_assert(Record<T>);
    eachField(value, [&](const char*, const auto& field) { put(out, field); });
  }
}

class Unpacker {
 public:
  explicit Unpacker(std::span<const std::uint8_t> bytes) : rest_(bytes) {}
  [[nodiscard]] bool finished() const { return good_ && rest_.empty(); }

  template <class T> void read(T& value) {
    if constexpr (std::is_same_v<T, bool>) value = byte(1) != 0;
    else if constexpr (std::is_enum_v<T>) value = static_cast<T>(byte(names(T{}).size() - 1));
    else if constexpr (std::is_same_v<T, std::int32_t>) {
      const auto raw = static_cast<std::uint32_t>(count(UINT32_MAX));
      value = static_cast<std::int32_t>(raw >> 1 ^ (0U - (raw & 1)));
    } else if constexpr (std::is_unsigned_v<T>) value = static_cast<T>(count(std::numeric_limits<T>::max()));
    else if constexpr (std::is_same_v<T, double>) {
      std::uint64_t bits = 0;
      for (int i = 0; i != 8; ++i) bits |= static_cast<std::uint64_t>(byte(255)) << 8 * i;
      value = std::bit_cast<double>(bits);
    } else if constexpr (std::is_same_v<T, std::string>) {
      const std::size_t size = count(rest_.size());
      if (!good_) return;
      value.assign(reinterpret_cast<const char*>(rest_.data()), size);
      rest_ = rest_.subspan(size);
    } else if constexpr (ListOf<T>::value) {
      value.clear();
      for (std::uint64_t left = count(rest_.size()); good_ && left != 0; --left) read(value.emplace_back());
    } else if constexpr (MaybeOf<T>::value) {
      value.reset();
      if (byte(1) != 0) read(value.emplace());
    } else if constexpr (Choice<T>) {
      choose(value, byte(std::size(T::kNames) - 1), [&](auto& each) { read(each); });
    } else {
      static_assert(Record<T>);
      eachField(value, [&](const char*, auto& field) { read(field); });
    }
  }

 private:
  std::uint8_t byte(std::size_t largest) {
    if (rest_.empty() || rest_.front() > largest) good_ = false;
    if (!good_) return 0;
    const std::uint8_t value = rest_.front();
    rest_ = rest_.subspan(1);
    return value;
  }
  std::uint64_t count(std::uint64_t largest) {
    std::uint64_t value = 0;
    for (int shift = 0;; shift += 7) {
      const std::uint8_t next = byte(255);
      if (!good_ || shift > 63 || (shift == 63 && next > 1)) return good_ = false, 0;
      value |= static_cast<std::uint64_t>(next & 0x7f) << shift;
      if (next < 0x80) break;
    }
    if (value > largest) good_ = false;
    return good_ ? value : 0;
  }

  std::span<const std::uint8_t> rest_;
  bool good_{true};
};

// --- Text: Open{source:{name:"a",local:true,folder:true},memory:-,resume:0,text:[]}

template <class T> void print(std::string& out, const T& value) {
  if constexpr (std::is_same_v<T, bool>) out += value ? "true" : "false";
  else if constexpr (std::is_enum_v<T>) out += names(T{})[static_cast<std::size_t>(value)];
  else if constexpr (std::is_same_v<T, double>) {
    char digits[32];
    std::snprintf(digits, sizeof digits, "%.17g", value);
    for (int precision = 1; precision != 17; ++precision) {
      char shorter[32];
      std::snprintf(shorter, sizeof shorter, "%.*g", precision, value);
      if (std::strtod(shorter, nullptr) == value) { std::memcpy(digits, shorter, sizeof shorter); break; }
    }
    out += digits;
  } else if constexpr (std::is_integral_v<T>) out += std::to_string(value);
  else if constexpr (std::is_same_v<T, std::string>) {
    out += '"';
    for (const char c : value) {
      if (c == '"' || c == '\\') out += '\\';
      out += c == '\n' ? ' ' : c;
    }
    out += '"';
  } else if constexpr (ListOf<T>::value) {
    out += '[';
    for (const auto& each : value) { if (&each != value.data()) out += ','; print(out, each); }
    out += ']';
  } else if constexpr (MaybeOf<T>::value) {
    if (value) print(out, *value); else out += '-';
  } else if constexpr (Choice<T>) {
    out += T::kNames[value.value.index()];
    std::visit([&]<class V>(const V& each) { if constexpr (!std::is_empty_v<V>) print(out, each); }, value.value);
  } else {
    static_assert(Record<T>);
    out += '{';
    eachField(value, [&](const char* name, const auto& field) {
      if (out.back() != '{') out += ',';
      out += name; out += ':';
      print(out, field);
    });
    out += '}';
  }
}
class Reader {
 public:
  explicit Reader(std::string_view line) : rest_(line) {}
  [[nodiscard]] bool finished() const { return good_ && rest_.empty(); }

  template <class T> void read(T& value) {
    if constexpr (std::is_same_v<T, bool>) value = word() == "true";
    else if constexpr (std::is_enum_v<T>) value = static_cast<T>(nameIn(names(T{})));
    else if constexpr (std::is_arithmetic_v<T>) {
      const std::string digits(number());
      if constexpr (std::is_same_v<T, double>) value = std::strtod(digits.c_str(), nullptr);
      else if (std::from_chars(digits.data(), digits.data() + digits.size(), value).ec != std::errc{}) good_ = false;
    } else if constexpr (std::is_same_v<T, std::string>) {
      value.clear();
      take('"');
      while (good_ && !rest_.empty() && rest_.front() != '"') {
        if (rest_.front() == '\\') rest_.remove_prefix(1);
        if (rest_.empty()) break;
        value += rest_.front();
        rest_.remove_prefix(1);
      }
      take('"');
    } else if constexpr (ListOf<T>::value) {
      value.clear();
      take('[');
      while (good_ && !is(']')) { if (!value.empty()) take(','); read(value.emplace_back()); }
      take(']');
    } else if constexpr (MaybeOf<T>::value) {
      value.reset();
      if (is('-') && (rest_.size() == 1 || rest_[1] == ',' || rest_[1] == '}' || rest_[1] == ']')) take('-');
      else read(value.emplace());
    } else if constexpr (Choice<T>) {
      choose(value, nameIn(std::span(T::kNames)), [&]<class V>(V& each) { if constexpr (!std::is_empty_v<V>) read(each); });
    } else {
      static_assert(Record<T>);
      take('{');
      bool first = true;
      eachField(value, [&](const char* name, auto& field) {
        if (!std::exchange(first, false)) take(',');
        if (word() != name) good_ = false;
        take(':');
        read(field);
      });
      take('}');
    }
  }

 private:
  [[nodiscard]] bool is(char c) const { return !rest_.empty() && rest_.front() == c; }
  void take(char c) { if (is(c)) rest_.remove_prefix(1); else good_ = false; }
  std::string_view span(auto&& keep) {
    std::size_t size = 0;
    while (size != rest_.size() && keep(rest_[size])) ++size;
    const auto found = rest_.substr(0, size);
    rest_.remove_prefix(size);
    return found;
  }
  std::string_view word() { return span([](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }); }
  std::string_view number() { return span([](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '.' || c == '-' || c == '+'; }); }
  std::size_t nameIn(auto all) {
    const auto name = word();
    for (std::size_t i = 0; i != all.size(); ++i) if (name == all[i]) return i;
    return good_ = false, 0;
  }

  std::string_view rest_;
  bool good_{true};
};

}  // namespace

template <class T> Bytes pack(const T& value) { Bytes out; put(out, value); return out; }
template <class T> std::optional<T> unpack(std::span<const std::uint8_t> bytes) {
  Unpacker in(bytes);
  T value;
  in.read(value);
  return in.finished() ? std::optional(std::move(value)) : std::nullopt;
}
template <class T> std::string text(const T& value) { std::string out; print(out, value); return out; }
template <class T> std::optional<T> parse(std::string_view line) {
  Reader in(line);
  T value;
  in.read(value);
  return in.finished() ? std::optional(std::move(value)) : std::nullopt;
}

template Bytes pack(const Event&);
template Bytes pack(const Effects&);
template Bytes pack(const View&);
template std::optional<Event> unpack(std::span<const std::uint8_t>);
template std::optional<Effects> unpack(std::span<const std::uint8_t>);
template std::optional<View> unpack(std::span<const std::uint8_t>);
template std::string text(const Event&);
template std::string text(const Effect&);
template std::string text(const Effects&);
template std::string text(const View&);
template std::string text(const Settings&);
template std::optional<Event> parse(std::string_view);
template std::optional<View> parse(std::string_view);

}  // namespace app_core
