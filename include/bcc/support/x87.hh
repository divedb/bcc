#pragma once

#include <bit>
#include <cfloat>
#include <cstdint>
#include <cstring>

namespace bcc {

/// Native x86 SysV extended precision. The trailing padding bytes are
/// unspecified and must never participate in constant identity or output.
struct X87Bits {
  uint64_t significand;
  uint16_t sign_exponent;

  static X87Bits FromValue(long double value) {
    static_assert(std::endian::native == std::endian::little &&
                      LDBL_MANT_DIG == 64 && LDBL_MAX_EXP == 16384,
                  "bcc requires native x87 extended precision");
    X87Bits bits;
    const auto* bytes = reinterpret_cast<const unsigned char*>(&value);
    std::memcpy(&bits.significand, bytes, 8);
    std::memcpy(&bits.sign_exponent, bytes + 8, 2);
    return bits;
  }

  long double ToValue() const {
    long double value = 0;
    auto* bytes = reinterpret_cast<unsigned char*>(&value);
    std::memcpy(bytes, &significand, 8);
    std::memcpy(bytes + 8, &sign_exponent, 2);
    return value;
  }
};

}  // namespace bcc
