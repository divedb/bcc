#pragma once

#include <cassert>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace bcc {

/// \brief True if \p cp is a '+' or '-' sign character.
constexpr bool IsSign(uint32_t cp) noexcept { return cp == '+' || cp == '-'; }

/// \brief True if \p cp is an ASCII whitespace character other than a newline
///        (' ', '\t', '\v', or '\f').
constexpr bool IsWhitespace(uint32_t cp) noexcept {
  return cp == ' ' || cp == '\t' || cp == '\v' || cp == '\f';
}

/// \brief True if \p cp is a newline character ('\n' or '\r').
constexpr bool IsNewLine(uint32_t cp) noexcept {
  return cp == '\n' || cp == '\r';
}

/// \brief True if \p cp is an ASCII decimal digit ('0'-'9').
constexpr bool IsDigit(uint32_t cp) noexcept { return cp >= '0' && cp <= '9'; }

/// \brief The numeric value (0-9) of an ASCII decimal digit.
///
/// \param cp Must satisfy IsDigit(\p cp); asserted in debug builds.
/// \return   The digit's numeric value.
constexpr int DigitValue(uint32_t cp) noexcept {
  assert(IsDigit(cp) && "Expected a decimal digit");

  return cp - '0';
}

/// \brief True if \p cp is an ASCII hexadecimal digit ('0'-'9', 'a'-'f',
///        or 'A'-'F').
constexpr bool IsHexDigit(uint32_t cp) noexcept {
  return (cp >= '0' && cp <= '9') || (cp >= 'a' && cp <= 'f') ||
         (cp >= 'A' && cp <= 'F');
}

/// \brief The numeric value (0-15) of an ASCII hexadecimal digit.
///
/// \param cp Must satisfy IsHexDigit(\p cp); asserted in debug builds.
/// \return   The digit's numeric value.
constexpr int HexDigitValue(uint32_t cp) noexcept {
  assert(IsHexDigit(cp) && "Expected a hex digit");

  if (cp >= '0' && cp <= '9') return cp - '0';
  if (cp >= 'a' && cp <= 'f') return cp - 'a' + 10;
  if (cp >= 'A' && cp <= 'F') return cp - 'A' + 10;

  __builtin_unreachable();
}

/// \brief The byte length of one backslash-newline splice starting at \p p,
///        including any spaces/tabs between the backslash and the newline.
///
/// \param p   Position of a potential splice; may equal \p end.
/// \param end End of the buffer.
/// \return    The splice length in bytes, or 0 if there is no splice at \p p.
inline std::size_t LineSpliceLength(const char* p, const char* end) noexcept {
  if (p == end || *p != '\\') return 0;

  const char* start = p++;

  while (p != end && (*p == ' ' || *p == '\t')) ++p;

  if (p == end || !IsNewLine(*p)) return 0;
  if (*p++ == '\r' && p != end && *p == '\n') ++p;

  return static_cast<std::size_t>(p - start);
}

/// \brief True if [\p p, \p end) contains at least one backslash-newline
///        splice.
///
/// \param p   Start of the range to search; may equal \p end.
/// \param end End of the range.
/// \return    True if any byte in the range begins a splice.
inline bool ContainsLineSplice(const char* p, const char* end) noexcept {
  while (const char* b =
             static_cast<const char*>(std::memchr(p, '\\', end - p))) {
    if (LineSpliceLength(b, end)) return true;
    p = b + 1;
  }

  return false;
}

/// \brief Removes translation-phase backslash-newline splices in a single
///        pass.
///
/// \param raw The raw source text, possibly containing splices.
/// \return    A copy of \p raw with every splice removed.
inline std::string RemoveLineSplices(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  const char* end = raw.data() + raw.size();

  for (const char* p = raw.data(); p != end;) {
    if (auto length = LineSpliceLength(p, end)) {
      p += length;
    } else {
      out += *p++;
    }
  }
  
  return out;
}

/// \brief Appends the UTF-8 encoding of codepoint \p cp to \p out.
///
/// \param cp  The Unicode codepoint to encode.
/// \param out The string the encoded bytes are appended to.
inline void AppendUtf8(uint32_t cp, std::string& out) {
  if (cp <= 0x7F) {
    out += static_cast<char>(cp);
  } else if (cp <= 0x7FF) {
    out += static_cast<char>(0xC0 | (cp >> 6));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else if (cp <= 0xFFFF) {
    out += static_cast<char>(0xE0 | (cp >> 12));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    out += static_cast<char>(0xF0 | (cp >> 18));
    out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  }
}

/// \brief Decodes \uXXXX and \UXXXXXXXX universal-character-names in an
///        identifier's spelling to their UTF-8 encoding, matching how Clang
///        prints identifiers in -E output.
///
/// Other backslash sequences are left untouched.
///
/// \param s The identifier's raw spelling.
/// \return  A copy of \p s with all UCNs replaced by their UTF-8 encoding.
inline std::string DecodeIdentifierUCNs(std::string_view s) {
  std::string out;
  out.reserve(s.size());

  for (std::size_t i = 0; i < s.size();) {
    if (s[i] == '\\' && i + 1 < s.size() &&
        (s[i + 1] == 'u' || s[i + 1] == 'U')) {
      int digits = (s[i + 1] == 'u') ? 4 : 8;
      std::size_t j = i + 2;
      uint32_t cp = 0;
      bool ok = true;

      for (int k = 0; k < digits; ++k) {
        if (j + k >= s.size() ||
            !IsHexDigit(static_cast<unsigned char>(s[j + k]))) {
          ok = false;
          break;
        }

        cp = (cp << 4) + HexDigitValue(static_cast<unsigned char>(s[j + k]));
      }

      if (ok) {
        AppendUtf8(cp, out);
        i = j + digits;
        continue;
      }
    }

    out += s[i++];
  }

  return out;
}

}  // namespace bcc
