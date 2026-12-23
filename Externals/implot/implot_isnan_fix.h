#pragma once

#include <cmath>

using std::isnan;

#if defined(__3DS__)
#include <ctime>
// newlib (devkitARM) has no timegm(). ImPlot only uses it to format date/time axes.
inline time_t timegm(struct tm* t)
{
  // Days from civil, valid for the proleptic Gregorian calendar (Howard Hinnant's algorithm).
  long long y = t->tm_year + 1900LL;
  const unsigned m = static_cast<unsigned>(t->tm_mon) + 1;
  y -= m <= 2;
  const long long era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + static_cast<unsigned>(t->tm_mday) - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  const long long days = era * 146097 + static_cast<long long>(doe) - 719468;
  return static_cast<time_t>(days * 86400 + t->tm_hour * 3600 + t->tm_min * 60 + t->tm_sec);
}
#endif
