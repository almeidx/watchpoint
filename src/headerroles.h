#pragma once

#include <Qt>

namespace wp {

// Header roles through which a model states its columns' plain titles and defaults;
// HeaderView::applyDefaults() applies the defaults.
enum HeaderRole {
    // QString: a widest cell text (the section gets its width plus a margin); int: a width in
    // average characters. None: the section keeps its size.
    DefaultWidthRole = Qt::UserRole,
    DefaultHiddenRole, // bool
    DefaultSortRole,   // Qt::SortOrder, from the one section sorted by default
    TitleRole,         // QString: the column's name alone, without what DisplayRole adds (totals)
};

} // namespace wp
