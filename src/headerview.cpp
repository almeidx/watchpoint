#include "headerview.h"

#include "headerroles.h"

#include <QStyle>
#include <QStyleOptionHeader>

#include <algorithm>

namespace wp {

using namespace Qt::StringLiterals;

HeaderView::HeaderView(QWidget *parent) : QHeaderView(Qt::Horizontal, parent) {}

void HeaderView::applyDefaults()
{
    // Width samples are cell texts, drawn in the view's font.
    const QFontMetrics metrics = parentWidget() ? parentWidget()->fontMetrics() : fontMetrics();
    const int charWidth = metrics.averageCharWidth();
    const QAbstractItemModel *model = this->model();
    for (int section = 0; section < count(); ++section) {
        const QVariant width = model->headerData(section, orientation(), DefaultWidthRole);
        if (width.typeId() == QMetaType::QString)
            resizeSection(section, metrics.horizontalAdvance(width.toString()) + 3 * charWidth);
        else if (width.isValid())
            resizeSection(section, width.toInt() * charWidth);
        setSectionHidden(section, model->headerData(section, orientation(), DefaultHiddenRole).toBool());
        if (const QVariant order = model->headerData(section, orientation(), DefaultSortRole); order.isValid())
            setSortIndicator(section, static_cast<Qt::SortOrder>(order.toInt()));
    }
}

QSize HeaderView::sizeHint() const
{
    QSize hint = QHeaderView::sizeHint();

    // The style sizes sections for their labels alone. Measures the room it leaves above a
    // bottom-aligned label (its margins do not depend on the text), and grows the header when the
    // indicator does not fit there.
    QStyleOptionHeader opt;
    initStyleOption(&opt);
    opt.text = u"0"_s;
    const QStyle *style = this->style();
    opt.rect = QRect(QPoint(), style->sizeFromContents(QStyle::CT_HeaderSection, &opt, QSize(), this));
    const QRect label = style->subElementRect(QStyle::SE_HeaderLabel, &opt, this);
    const int above = style->itemTextRect(opt.fontMetrics, label, Qt::AlignBottom, true, opt.text).top();
    hint.rheight() += std::max(0, style->pixelMetric(QStyle::PM_HeaderMarkSize, &opt, this) - above);
    return hint;
}

void HeaderView::paintSection(QPainter *painter, const QRect &rect, int logicalIndex) const
{
    QHeaderView::paintSection(painter, rect, logicalIndex);
    if (!isSortIndicatorShown() || logicalIndex != sortIndicatorSection())
        return;

    QStyleOptionHeader opt;
    initStyleOption(&opt);
    opt.section = logicalIndex;
    // QHeaderView's mapping, so that the style draws (or inverts) the arrow as in any other header.
    opt.sortIndicator = sortIndicatorOrder() == Qt::AscendingOrder ? QStyleOptionHeader::SortDown : QStyleOptionHeader::SortUp;
    const int size = style()->pixelMetric(QStyle::PM_HeaderMarkSize, &opt, this);
    QRect area = rect;
    Qt::Alignment alignment = Qt::AlignTop | Qt::AlignHCenter;
    const QVariant labelAlignment = model()->headerData(logicalIndex, orientation(), Qt::TextAlignmentRole);
    if ((labelAlignment.isValid() ? labelAlignment.value<Qt::Alignment>() : defaultAlignment()) & Qt::AlignRight) {
        const int margin = style()->pixelMetric(QStyle::PM_HeaderMargin, &opt, this); // where a left-aligned label starts
        area.adjust(margin, 0, -margin, 0);
        alignment = Qt::AlignTop | Qt::AlignLeft;
    }
    if (area.width() < size)
        return; // it would spill onto the neighbouring sections
    opt.rect = QStyle::alignedRect(layoutDirection(), alignment, QSize(size, size), area);
    style()->drawPrimitive(QStyle::PE_IndicatorHeaderArrow, &opt, painter, this);
}

void HeaderView::initStyleOptionForIndex(QStyleOptionHeader *option, int logicalIndex) const
{
    QHeaderView::initStyleOptionForIndex(option, logicalIndex);
    // paintSection() draws the indicator; without one, the style lays the label out over the full width.
    option->sortIndicator = QStyleOptionHeader::None;
}

} // namespace wp
