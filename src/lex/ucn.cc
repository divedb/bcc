#include "bcc/lex/ucn.hh"

#include <algorithm>
#include <array>
#include <iterator>
#include <string_view>

#include "bcc/common/string_util.hh"
#include "bcc/lex/cursor.hh"
#include "bcc/lex/identifier_util.hh"

namespace bcc {
namespace {

struct NameEntry {
  uint32_t offset;
  uint32_t codepoint;
};

#include "unicode_names.inc"

std::optional<uint32_t> ReadName(Cursor& scan) noexcept {
  if (scan.Next().codepoint != '{') return std::nullopt;

  std::array<char, kMaxName> buffer;
  size_t length = 0;
  while (true) {
    uint32_t cp = scan.Next().codepoint;
    if (cp == '}') break;
    if (cp < ' ' || cp > '~' || length == buffer.size()) return std::nullopt;

    buffer[length++] = static_cast<char>(cp);
  }

  std::string_view name(buffer.data(), length);
  constexpr std::string_view prefix = "CJK UNIFIED IDEOGRAPH-";
  if (name.starts_with(prefix)) {
    name.remove_prefix(prefix.size());
    if (name.empty() || name.size() > 6 || name.front() == '0')
      return std::nullopt;

    uint32_t cp = 0;
    for (char c : name) {
      if (!IsHexDigit(c) || c > 'F') return std::nullopt;

      cp = (cp << 4) | HexDigitValue(c);
    }

    for (auto range : kCJKRanges)
      if (range.Contains(cp)) return cp;

    return std::nullopt;
  }

  auto it =
      std::lower_bound(std::begin(kIndex), std::end(kIndex), name,
                       [](NameEntry entry, std::string_view key) {
                         return std::string_view(kNames + entry.offset) < key;
                       });
  if (it == std::end(kIndex) || name != kNames + it->offset)
    return std::nullopt;

  return it->codepoint;
}

std::optional<uint32_t> ReadUCN(Cursor& scan) noexcept {
  uint32_t prefix = scan.Next().codepoint;
  if (prefix == 'N') return ReadName(scan);
  if (prefix != 'u' && prefix != 'U') return std::nullopt;

  uint32_t digit = scan.Next().codepoint;
  bool delimited = prefix == 'u' && digit == '{';
  if (delimited) digit = scan.Next().codepoint;

  unsigned remaining = prefix == 'u' ? 4 : 8;
  uint32_t value = 0;
  while (true) {
    if (!IsHexDigit(digit)) return std::nullopt;

    // Saturate before shifting so arbitrarily long delimited escapes never
    // wrap back into range. Still consume all digits and the closing brace.
    if (value <= kMaxCodePoint) value = (value << 4) | HexDigitValue(digit);
    if (!delimited && --remaining == 0) return value;

    digit = scan.Next().codepoint;
    if (delimited && digit == '}') return value;
  }
}

}  // namespace

std::optional<uint32_t> DecodeUCN(Cursor& cursor) noexcept {
  Cursor scan = cursor;
  auto value = ReadUCN(scan);
  if (value) cursor = scan;

  return value;
}

std::string DecodeIdentifierUCNs(std::string_view spelling) {
  std::string out;
  out.reserve(spelling.size());
  while (!spelling.empty()) {
    size_t pos = spelling.find('\\');
    out.append(spelling.substr(0, pos));
    if (pos == std::string_view::npos) break;

    spelling.remove_prefix(pos + 1);
    Cursor cursor(spelling);
    auto cp = DecodeUCN(cursor);
    if (cp && IsScalarValue(*cp)) {
      AppendUtf8(*cp, out);
      spelling.remove_prefix(cursor.Current() - cursor.Begin());
    } else {
      out += '\\';
    }
  }

  return out;
}

}  // namespace bcc
