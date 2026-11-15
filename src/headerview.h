#pragma once

#include <QHeaderView>

namespace wp {

// Draws the sort indicator along the top of the sorted section, as Windows Task Manager does: in
// the top-left corner when the label is right-aligned, centred otherwise. Styles instead put it
// beside the label and narrow the label to make room, so a right-aligned label moved sideways
// whenever its column became the sort column. Labels are expected to be bottom-aligned, leaving
// the top of each section to the indicator.
class HeaderView final : public QHeaderView {
public:
    explicit HeaderView(QWidget *parent = nullptr);

    // Sizes, hides and sorts the sections as the model's default roles say.
    void applyDefaults();

    QSize sizeHint() const override;

protected:
    void paintSection(QPainter *painter, const QRect &rect, int logicalIndex) const override;
    void initStyleOptionForIndex(QStyleOptionHeader *option, int logicalIndex) const override;
};

} // namespace wp
