#include "metadata/json_lite.h"

#include <cmath>
#include <cstdlib>
#include <limits>

namespace huxerui::alphavideo::detail {

namespace {

constexpr int kMaxJsonDepth = 64;

void AppendUtf8(std::string& out, std::uint32_t cp) {
  if (cp <= 0x7Fu) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FFu) {
    out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else if (cp <= 0xFFFFu) {
    out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else if (cp <= 0x10FFFFu) {
    out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  }
}

class JsonParser final {
public:
  explicit JsonParser(std::string_view text) : text_(text) {
    if (text_.size() >= 3 && static_cast<unsigned char>(text_[0]) == 0xEF &&
        static_cast<unsigned char>(text_[1]) == 0xBB && static_cast<unsigned char>(text_[2]) == 0xBF) {
      pos_ = 3;
    }
  }

  JsonParseResult Parse() {
    SkipWhitespace();
    auto value = ParseValue(0);
    if (!value) {
      return {{}, error_.empty() ? "Invalid JSON syntax" : error_};
    }
    SkipWhitespace();
    if (pos_ != text_.size()) {
      return {{}, "Unexpected trailing characters after JSON document"};
    }
    return {std::move(*value), {}};
  }

private:
  void SkipWhitespace() noexcept {
    while (pos_ < text_.size()) {
      const char c = text_[pos_];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
        ++pos_;
      } else {
        break;
      }
    }
  }

  bool Fail(std::string message) {
    if (error_.empty()) {
      error_ = std::move(message);
    }
    return false;
  }

  std::optional<JsonValue> ParseValue(int depth) {
    if (depth > kMaxJsonDepth) {
      Fail("JSON nesting depth exceeded");
      return std::nullopt;
    }
    SkipWhitespace();
    if (pos_ >= text_.size()) {
      Fail("Unexpected end of JSON input");
      return std::nullopt;
    }
    const char c = text_[pos_];
    if (c == '{') {
      return ParseObject(depth + 1);
    }
    if (c == '[') {
      return ParseArray(depth + 1);
    }
    if (c == '"') {
      auto str = ParseString();
      if (!str) {
        return std::nullopt;
      }
      return JsonValue{std::move(*str)};
    }
    if (c == 't') {
      if (text_.substr(pos_, 4) == "true") {
        pos_ += 4;
        return JsonValue{true};
      }
      Fail("Invalid literal starting with 't'");
      return std::nullopt;
    }
    if (c == 'f') {
      if (text_.substr(pos_, 5) == "false") {
        pos_ += 5;
        return JsonValue{false};
      }
      Fail("Invalid literal starting with 'f'");
      return std::nullopt;
    }
    if (c == 'n') {
      if (text_.substr(pos_, 4) == "null") {
        pos_ += 4;
        return JsonValue{nullptr};
      }
      Fail("Invalid literal starting with 'n'");
      return std::nullopt;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
      return ParseNumber();
    }
    Fail("Unexpected character in JSON value");
    return std::nullopt;
  }

  std::optional<JsonValue> ParseObject(int depth) {
    ++pos_; // '{'
    JsonValue::Object object;
    SkipWhitespace();
    if (pos_ < text_.size() && text_[pos_] == '}') {
      ++pos_;
      return JsonValue{std::move(object)};
    }
    for (;;) {
      SkipWhitespace();
      if (pos_ >= text_.size() || text_[pos_] != '"') {
        Fail("Expected string key in JSON object");
        return std::nullopt;
      }
      auto key = ParseString();
      if (!key) {
        return std::nullopt;
      }
      SkipWhitespace();
      if (pos_ >= text_.size() || text_[pos_] != ':') {
        Fail("Expected ':' after JSON object key");
        return std::nullopt;
      }
      ++pos_;
      auto value = ParseValue(depth);
      if (!value) {
        return std::nullopt;
      }
      object.insert_or_assign(std::move(*key), std::move(*value));
      SkipWhitespace();
      if (pos_ >= text_.size()) {
        Fail("Unterminated JSON object");
        return std::nullopt;
      }
      if (text_[pos_] == '}') {
        ++pos_;
        return JsonValue{std::move(object)};
      }
      if (text_[pos_] != ',') {
        Fail("Expected ',' or '}' in JSON object");
        return std::nullopt;
      }
      ++pos_;
      SkipWhitespace();
      if (pos_ < text_.size() && text_[pos_] == '}') {
        ++pos_;
        return JsonValue{std::move(object)};
      }
    }
  }

  std::optional<JsonValue> ParseArray(int depth) {
    ++pos_; // '['
    JsonValue::Array array;
    SkipWhitespace();
    if (pos_ < text_.size() && text_[pos_] == ']') {
      ++pos_;
      return JsonValue{std::move(array)};
    }
    for (;;) {
      auto item = ParseValue(depth);
      if (!item) {
        return std::nullopt;
      }
      array.push_back(std::move(*item));
      SkipWhitespace();
      if (pos_ >= text_.size()) {
        Fail("Unterminated JSON array");
        return std::nullopt;
      }
      if (text_[pos_] == ']') {
        ++pos_;
        return JsonValue{std::move(array)};
      }
      if (text_[pos_] != ',') {
        Fail("Expected ',' or ']' in JSON array");
        return std::nullopt;
      }
      ++pos_;
      SkipWhitespace();
      if (pos_ < text_.size() && text_[pos_] == ']') {
        ++pos_;
        return JsonValue{std::move(array)};
      }
    }
  }

  std::optional<std::uint16_t> ParseHex4() {
    if (pos_ + 4 > text_.size()) {
      Fail("Truncated unicode escape in JSON string");
      return std::nullopt;
    }
    std::uint16_t value = 0;
    for (int i = 0; i < 4; ++i) {
      const char c = text_[pos_++];
      value <<= 4;
      if (c >= '0' && c <= '9') {
        value |= static_cast<std::uint16_t>(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        value |= static_cast<std::uint16_t>(10 + (c - 'a'));
      } else if (c >= 'A' && c <= 'F') {
        value |= static_cast<std::uint16_t>(10 + (c - 'A'));
      } else {
        Fail("Invalid hex digit in JSON unicode escape");
        return std::nullopt;
      }
    }
    return value;
  }

  std::optional<std::string> ParseString() {
    ++pos_; // '"'
    std::string result;
    while (pos_ < text_.size()) {
      const unsigned char ch = static_cast<unsigned char>(text_[pos_++]);
      if (ch == '"') {
        return result;
      }
      if (ch < 0x20u) {
        Fail("Unescaped control character in JSON string");
        return std::nullopt;
      }
      if (ch != '\\') {
        result.push_back(static_cast<char>(ch));
        continue;
      }
      if (pos_ >= text_.size()) {
        Fail("Truncated escape sequence in JSON string");
        return std::nullopt;
      }
      const char esc = text_[pos_++];
      switch (esc) {
      case '"': result.push_back('"'); break;
      case '\\': result.push_back('\\'); break;
      case '/': result.push_back('/'); break;
      case 'b': result.push_back('\b'); break;
      case 'f': result.push_back('\f'); break;
      case 'n': result.push_back('\n'); break;
      case 'r': result.push_back('\r'); break;
      case 't': result.push_back('\t'); break;
      case 'u': {
        auto code = ParseHex4();
        if (!code) {
          return std::nullopt;
        }
        std::uint32_t cp = *code;
        if (cp >= 0xD800u && cp <= 0xDBFFu) {
          if (pos_ + 2 > text_.size() || text_[pos_] != '\\' || text_[pos_ + 1] != 'u') {
            Fail("Missing low surrogate in JSON string");
            return std::nullopt;
          }
          pos_ += 2;
          auto low = ParseHex4();
          if (!low || *low < 0xDC00u || *low > 0xDFFFu) {
            Fail("Invalid low surrogate in JSON string");
            return std::nullopt;
          }
          cp = 0x10000u + (((cp - 0xD800u) << 10) | (*low - 0xDC00u));
        } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
          Fail("Unexpected lone low surrogate in JSON string");
          return std::nullopt;
        }
        AppendUtf8(result, cp);
        break;
      }
      default:
        Fail("Invalid escape sequence in JSON string");
        return std::nullopt;
      }
    }
    Fail("Unterminated JSON string");
    return std::nullopt;
  }

  std::optional<JsonValue> ParseNumber() {
    const std::size_t start = pos_;
    if (text_[pos_] == '-') {
      ++pos_;
    }
    if (pos_ >= text_.size()) {
      Fail("Incomplete JSON number");
      return std::nullopt;
    }
    if (text_[pos_] == '0') {
      ++pos_;
    } else if (text_[pos_] >= '1' && text_[pos_] <= '9') {
      while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
        ++pos_;
      }
    } else {
      Fail("Invalid JSON number");
      return std::nullopt;
    }
    if (pos_ < text_.size() && text_[pos_] == '.') {
      ++pos_;
      if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9') {
        Fail("Invalid JSON fractional number");
        return std::nullopt;
      }
      while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
        ++pos_;
      }
    }
    if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
      ++pos_;
      if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) {
        ++pos_;
      }
      if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9') {
        Fail("Invalid JSON exponent");
        return std::nullopt;
      }
      while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
        ++pos_;
      }
    }
    const std::string token(text_.substr(start, pos_ - start));
    char* end = nullptr;
    const double number = std::strtod(token.c_str(), &end);
    if (!end || end != token.c_str() + token.size() || !std::isfinite(number)) {
      Fail("JSON number out of range");
      return std::nullopt;
    }
    return JsonValue{number};
  }

  std::string_view text_;
  std::size_t pos_ = 0;
  std::string error_;
};

} // namespace

std::optional<double> JsonValue::AsNumber() const noexcept {
  if (const auto* number = std::get_if<double>(&storage)) {
    return *number;
  }
  return std::nullopt;
}

std::optional<std::int64_t> JsonValue::AsInt64() const noexcept {
  if (const auto* number = std::get_if<double>(&storage)) {
    const double rounded = std::trunc(*number);
    if (rounded == *number && rounded >= static_cast<double>(std::numeric_limits<std::int64_t>::min()) &&
        rounded <= static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
      return static_cast<std::int64_t>(rounded);
    }
  }
  return std::nullopt;
}

std::optional<bool> JsonValue::AsBool() const noexcept {
  if (const auto* flag = std::get_if<bool>(&storage)) {
    return *flag;
  }
  return std::nullopt;
}

const JsonValue* JsonValue::Find(std::string_view key) const noexcept {
  const auto* object = AsObject();
  if (!object) {
    return nullptr;
  }
  const auto it = object->find(key);
  return it == object->end() ? nullptr : &it->second;
}

JsonParseResult ParseJson(std::string_view text) {
  return JsonParser(text).Parse();
}

} // namespace huxerui::alphavideo::detail
