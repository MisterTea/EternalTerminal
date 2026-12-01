#ifndef __ET_TIME_PARSER__
#define __ET_TIME_PARSER__

#include <charconv>
#include <cstdint>
#include <limits>
#include <string_view>

namespace et {

// Parse a time string as a sequence of the form time[qualifier] where time is a
// non-negative integer value and qualifier is one of the following:
//   <none> : seconds
//   s | S  : seconds
//   m | M  : minutes
//   h | H  : hours
//   d | D  : days
//   w | W  : weeks
inline long parseTimeString(std::string_view in, long invalid) {
  if (in.empty()) {
    return invalid;
  }

  uint64_t time = 0;
  constexpr uint64_t kMaxTime =
      static_cast<uint64_t>(std::numeric_limits<long>::max());

  while (!in.empty()) {
    uint64_t t = 0;
    auto [ptr, ec] = std::from_chars(in.data(), in.data() + in.size(), t);

    if (ec != std::errc{}) {
      return invalid;
    }

    in.remove_prefix(static_cast<size_t>(ptr - in.data()));

    uint64_t mult = 1;
    if (!in.empty()) {
      switch (in[0]) {
        case 's':
        case 'S':
          break;
        case 'm':
        case 'M':
          mult = 60;
          break;
        case 'h':
        case 'H':
          mult = 3600;
          break;
        case 'd':
        case 'D':
          mult = 86400;
          break;
        case 'w':
        case 'W':
          mult = 604800;
          break;
        default:
          return invalid;
      }
      in.remove_prefix(1);
    }
    if (t > (kMaxTime - time) / mult) {
      return invalid;
    }
    time += t * mult;
  }

  return static_cast<long>(time);
}

}  // namespace et

#endif  // __ET_TIME_PARSER__
