#pragma once

#include <cstdint>
#include <optional>

namespace bcc {

class Cursor;

/// \brief Parses the universal character name that follows a backslash.
///
/// Leaves \p cursor unchanged on malformed input. Values above U+10FFFF are
/// returned as well, so that the caller can diagnose and consume the entire
/// escape.
///
/// \param cursor The cursor positioned just after the initial backslash.
/// \return       The designated code point, or std::nullopt on malformed input.
std::optional<uint32_t> DecodeUCN(Cursor& cursor) noexcept;

}  // namespace bcc
