#pragma once

#include <cassert>
#include <cstdint>
#include <string_view>

#include "bcc/common/string_util.hh"

namespace bcc {

/// \brief A Unicode code point decoded from a UTF-8 byte stream.
///
/// Decoding failures are reported through sentinel codepoint values rather
/// than a separate channel: kEOF for end of input and kInvalid for a
/// rejected UTF-8 sequence. Both sentinels are ordered above every valid
/// code point (which never exceeds U+10FFFF), so IsValid() is a single
/// comparison.
struct DecodedChar {
  /// The decoded code point, or one of the kEOF / kInvalid sentinels.
  uint32_t codepoint;

  /// \brief True at end of input.
  bool IsEOF() const noexcept { return codepoint == kEOF; }

  /// \brief True for a rejected UTF-8 sequence.
  bool IsInvalidUTF8() const noexcept { return codepoint == kInvalid; }

  /// \brief True for a successfully decoded code point.
  bool IsValid() const noexcept { return codepoint < kEOF; }

  /// Sentinel returned at end of input.
  static constexpr uint32_t kEOF = 0xFFFF'FFFE;

  /// Sentinel returned for a rejected UTF-8 sequence.
  static constexpr uint32_t kInvalid = 0xFFFF'FFFF;
};

/// \brief A non-owning read cursor over a source buffer.
///
/// Cursor decodes UTF-8 code points from a byte range while transparently
/// applying translation-phase line splicing: backslash-newline sequences
/// are skipped as if they were never present. It is a plain value type —
/// callers implement look-ahead and backtracking by copying the cursor
/// and committing the copy only when a token is complete.
class Cursor {
 public:
  /// \brief Constructs a cursor positioned at the start of \p buffer.
  explicit Cursor(std::string_view buffer) noexcept
      : begin_(buffer.data()),
        end_(buffer.data() + buffer.size()),
        current_(buffer.data()) {};

  /// \brief Decodes the next Unicode code point and advances the cursor.
  ///
  /// Always advances: by the byte length of the encoded character on success,
  /// by exactly one byte on invalid UTF-8. Does not advance on EOF.
  ///
  /// Any backslash-newline line splices are removed transparently before each
  /// byte is consumed. Splices between bytes of a multi-byte sequence are not
  /// removed; such a sequence decodes as invalid UTF-8.
  ///
  /// On invalid UTF-8 the cursor is placed exactly one byte past the lead
  /// byte of the rejected sequence, so the caller never needs a manual
  /// Advance() call to make progress.
  ///
  /// \return The decoded Unicode code point, kEOF, or kInvalid.
  DecodedChar Next() noexcept;

  /// \brief Advances the cursor by \p n raw bytes without decoding.
  ///
  /// Unlike Next(), no line splices are skipped. Only use this for byte
  /// ranges whose contents are already known (e.g. a validated UCN or a
  /// conflict-marker line being skipped wholesale).
  ///
  /// \param n The number of bytes to advance; must not exceed Remaining().
  void Advance(std::size_t n = 1) noexcept {
    assert(n <= Remaining());

    current_ += n;
  }

  /// \brief True if the cursor has reached the end of the buffer.
  bool AtEnd() const noexcept { return current_ >= end_; }

  /// \brief The start of the buffer.
  const char* Begin() const noexcept { return begin_; }

  /// \brief One past the last byte of the buffer.
  const char* End() const noexcept { return end_; }

  /// \brief The current read position.
  const char* Current() const noexcept { return current_; }

 private:
  /// \brief The number of bytes between the current position and the end.
  std::size_t Remaining() const noexcept {
    return static_cast<std::size_t>(end_ - current_);
  }

  /// \brief Skips consecutive C/C++ backslash-newline line splices.
  ///
  /// Removes one or more line splices starting at the current position.
  /// A line splice consists of a backslash, optional horizontal whitespace,
  /// and a newline sequence:
  ///
  ///   "\\\n"
  ///   "\\\r"
  ///   "\\\r\n"
  ///   "\\<spaces>\n"   (extension)
  ///
  /// For example, given:
  ///
  ///   "abc\\\n"
  ///   "def"
  ///
  /// the splice is removed and the logical character stream becomes:
  ///
  ///   "abcdef"
  ///
  /// Multiple adjacent line splices are skipped in a single call.
  void SkipLineSplice() noexcept {
    while (auto length = LineSpliceLength(current_, end_)) current_ += length;
  }

  const char* begin_;    ///< Start of the buffer.
  const char* end_;      ///< One past the last byte of the buffer.
  const char* current_;  ///< Current read position.
};

}  // namespace bcc
