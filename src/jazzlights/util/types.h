#ifndef JL_UTIL_TYPES_H
#define JL_UTIL_TYPES_H

#include <cstdint>
#include <limits>

#include "jazzlights/util/config.h"

namespace jazzlights {

// We would normally define our int types using fixed-width types such as as int32_t, but then some compilers would
// require us to use PRId32 as a printf format, so we define them as older types so we can use %u or %d instead.

#define JL_ASSERT_INT_TYPES_EQUAL(_a, _b)                                                                       \
  static_assert(sizeof(_a) == sizeof(_b) && std::numeric_limits<_a>::min() == std::numeric_limits<_b>::min() && \
                    std::numeric_limits<_a>::max() == std::numeric_limits<_b>::max(),                           \
                "bad int type")

#define JL_DEFINE_INT_TYPE(_new_type, _base_type, _expected_type) \
  using _new_type = _base_type;                                   \
  JL_ASSERT_INT_TYPES_EQUAL(_new_type, _expected_type)

JL_DEFINE_INT_TYPE(PatternBits, unsigned int, uint32_t);
using Precedence = uint16_t;
using NumHops = uint8_t;
using BusId = uint8_t;

using OrrerySceneId = uint8_t;

// bitNum is [1-32] starting from the highest bit.
constexpr bool PatternBit(PatternBits pattern, uint8_t bitNum) {
  return (pattern & (1 << (sizeof(PatternBits) * 8 - bitNum))) != 0;
}

PatternBits RandomizePatternBits(PatternBits pattern);

inline constexpr Precedence kCreatureOverridePrecedence = 10000;
inline constexpr Precedence kDefaultOverridePrecedence = 36000;

// The clouds and the Xmas tree drop to this precedence while they play their default pattern (clouds and warm
// respectively), so that no one follows them. They use their base precedence while they play other patterns.
inline constexpr Precedence kDefaultPatternPrecedence = 1;
inline constexpr Precedence kCloudsBasePrecedence = 6000;
inline constexpr Precedence kCloudsDevBasePrecedence = 5800;
inline constexpr Precedence kXmasTreeBasePrecedence = 5000;
// The Xmas tree ignores originators below this while it plays its default pattern or has had recent user input. It's
// above every other device's precedence, such as the gauntlet's 5000 with its gain, so that only the clouds and a Core2
// in override mode control it.
inline constexpr Precedence kXmasTreeAdminPrecedence = 5500;
// The clouds ignore originators below this while they play their default pattern or have had recent user input, so
// that a Core2 in override mode controls them.
inline constexpr Precedence kCloudsAdminPrecedence = kDefaultOverridePrecedence;
// This keeps the Xmas tree in sync with the clouds whenever the clouds play patterns.
static_assert(kCloudsBasePrecedence >= kXmasTreeAdminPrecedence && kCloudsDevBasePrecedence >= kXmasTreeAdminPrecedence,
              "The Xmas tree needs to follow the clouds");
// This lets a Core2 in override mode control both the clouds and the Xmas tree.
static_assert(kDefaultOverridePrecedence >= kCloudsAdminPrecedence &&
                  kDefaultOverridePrecedence >= kXmasTreeAdminPrecedence,
              "A Core2 in override mode needs to control the clouds and the Xmas tree");

constexpr Precedence OverridePrecedence() {
#if JL_IS_CONFIG(CREATURE)
  return kCreatureOverridePrecedence;
#else   // CREATURE
  return kDefaultOverridePrecedence;
#endif  // CREATURE
}

}  // namespace jazzlights

#endif  // JL_UTIL_TYPES_H
