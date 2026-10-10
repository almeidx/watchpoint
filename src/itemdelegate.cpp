#include "itemdelegate.h"

#include <QApplication>
#include <QPainter>

namespace wp {

void ItemDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    QStyleOptionViewItem opt = option;
    initStyleOption(&opt, index);
    const QWidget *widget = opt.widget;
    const QStyle *style = widget ? widget->style() : QApplication::style();
    style->drawPrimitive(QStyle::PE_PanelItemViewItem, &opt, painter, widget);

    const bool enabled = opt.state & QStyle::State_Enabled;
    const bool selected = opt.state & QStyle::State_Selected;
    if (opt.features & QStyleOptionViewItem::HasDecoration) {
        const QIcon::Mode mode = !enabled ? QIcon::Disabled : selected ? QIcon::Selected : QIcon::Normal;
        opt.icon.paint(painter, style->subElementRect(QStyle::SE_ItemViewItemDecoration, &opt, widget), opt.decorationAlignment, mode,
                       QIcon::Off);
    }
    if (opt.text.isEmpty())
        return;

    const int margin = style->pixelMetric(QStyle::PM_FocusFrameHMargin, nullptr, widget) + 1;
    const QRect rect = style->subElementRect(QStyle::SE_ItemViewItemText, &opt, widget).adjusted(margin, 0, -margin, 0);
    const QPalette::ColorGroup group = !enabled                           ? QPalette::Disabled
                                     : (opt.state & QStyle::State_Active) ? QPalette::Normal
                                                                          : QPalette::Inactive;
    painter->setPen(opt.palette.color(group, selected ? QPalette::HighlightedText : QPalette::Text));
    painter->setFont(opt.font);

    // Command lines can be kilobytes long. Visible glyphs are at least a pixel wide, so no more than
    // rect.width() characters can show: shaping the rest would be wasted work.
    const QFontMetrics &metrics = opt.fontMetrics;
    const QString text = opt.text.size() > rect.width() ? opt.text.left(rect.width() + 1) : opt.text;
    painter->drawText(rect, static_cast<int>(opt.displayAlignment) | Qt::TextSingleLine,
                      metrics.horizontalAdvance(text) <= rect.width() ? text : metrics.elidedText(text, opt.textElideMode, rect.width()));
}

} // namespace wp
