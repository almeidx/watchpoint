#pragma once

// Figures as the UI shows them.

#include <QString>

namespace wp::units {

inline constexpr double kKiB = 1024.0;
inline constexpr double kMiB = kKiB * 1024.0;
inline constexpr double kGiB = kMiB * 1024.0;

QString percent(double value);
// Binary units, switching at 1000 so that values stay within five significant characters.
QString bytes(double value);
QString rate(double value); // bytes per second
QString bitRate(double value); // bytes per second, shown in decimal bits per second like link speeds

} // namespace wp::units
