#pragma once

// History graphs of the Performance tab.

#include <QColor>
#include <QWidget>

class QPainter;

namespace wp {

class History;

// Draws `fill` as a filled area and `line` (optional) as a dashed line over it, newest sample at
// the right edge, scaled so that `maximum` reaches the top. `grid`: draws the background grid,
// which moves along with the samples.
void paintGraph(QPainter &painter, const QRectF &rect, const QColor &color, const History &fill, const History *line, double maximum,
                bool grid);

class Graph final : public QWidget {
public:
    explicit Graph(const QColor &color, QWidget *parent = nullptr);

    void setSeries(const History *fill, const History *line = nullptr);
    void setMaximum(double maximum);

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    QColor color_;
    const History *fill_ = nullptr;
    const History *line_ = nullptr;
    double maximum_ = 100;
};

} // namespace wp
