#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace huxerui::alphavideo::detail {

struct JsonValue {
  using Array = std::vector<JsonValue>;
  using Object = std::map<std::string, JsonValue, std::less<>>;
  using Storage = std::variant<std::nullptr_t, bool, double, std::string, Array, Object>;

  Storage storage = nullptr;

  bool IsNull() const noexcept { return std::holds_alternative<std::nullptr_t>(storage); }
  bool IsBool() const noexcept { return std::holds_alternative<bool>(storage); }
  bool IsNumber() const noexcept { return std::holds_alternative<double>(storage); }
  bool IsString() const noexcept { return std::holds_alternative<std::string>(storage); }
  bool IsArray() const noexcept { return std::holds_alternative<Array>(storage); }
  bool IsObject() const noexcept { return std::holds_alternative<Object>(storage); }

  const Object* AsObject() const noexcept { return std::get_if<Object>(&storage); }
  const Array* AsArray() const noexcept { return std::get_if<Array>(&storage); }
  const std::string* AsString() const noexcept { return std::get_if<std::string>(&storage); }
  std::optional<double> AsNumber() const noexcept;
  std::optional<std::int64_t> AsInt64() const noexcept;
  std::optional<bool> AsBool() const noexcept;

  const JsonValue* Find(std::string_view key) const noexcept;
};

struct JsonParseResult {
  std::optional<JsonValue> value;
  std::string error;

  bool Succeeded() const noexcept { return value.has_value(); }
};

JsonParseResult ParseJson(std::string_view text);

} // namespace huxerui::alphavideo::detail
