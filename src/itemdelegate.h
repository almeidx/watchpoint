#pragma once

#include <QStyledItemDelegate>

namespace wp {

// Paints cells like QCommonStyle's CE_ItemViewItem: background, selection and hover come from the
// style, icons use the same modes. The single-line text is drawn with QPainter::drawText rather
// than through a QTextLayout per cell, which makes a full repaint of the list about 25% cheaper.
class ItemDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override;
};

} // namespace wp
