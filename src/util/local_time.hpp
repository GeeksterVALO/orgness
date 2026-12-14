#pragma once
#include <ctime>

namespace orgness::util {
inline std::tm* LocalTime(const std::time_t* time, std::tm* result) {
#ifdef _WIN32
  return ::localtime_s(result, time) == 0 ? result : nullptr;
#else
  return ::localtime_r(time, result);
#endif
}
}  // namespace orgness::util
