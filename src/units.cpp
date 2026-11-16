#include "units.h"

#include <QLocale>

#include <algorithm>
#include <cmath>

namespace wp::units {

using namespace Qt::StringLiterals;

QString percent(double value)
{
    if (value < 0.05)
        return u"0%"_s;
    return QLocale().toString(value, 'f', 1) + u'%';
}

QString bytes(double value)
{
    if (value <= 0)
        return u"0 MiB"_s;
    const QLocale locale;
    if (value >= 1000 * kMiB)
        return locale.toString(value / kGiB, 'f', 2) + u" GiB"_s;
    if (value >= 1000 * kKiB)
        return locale.toString(value / kMiB, 'f', 1) + u" MiB"_s;
    return locale.toString(std::max(1.0, std::round(value / kKiB)), 'f', 0) + u" KiB"_s;
}

QString rate(double value)
{
    if (value <= 0)
        return u"0 MiB/s"_s;
    const QLocale locale;
    if (value >= 1000 * kMiB)
        return locale.toString(value / kGiB, 'f', 2) + u" GiB/s"_s;
    if (value >= 1000 * kKiB)
        return locale.toString(value / kMiB, 'f', 1) + u" MiB/s"_s;
    return locale.toString(value / kKiB, 'f', 1) + u" KiB/s"_s;
}

QString bitRate(double value)
{
    const double bits = value * 8;
    const QLocale locale;
    if (bits >= 1e9)
        return locale.toString(bits / 1e9, 'f', 2) + u" Gbps"_s;
    if (bits >= 1e6)
        return locale.toString(bits / 1e6, 'f', 1) + u" Mbps"_s;
    return locale.toString(std::max(0.0, bits / 1e3), 'f', 0) + u" Kbps"_s;
}

} // namespace wp::units
