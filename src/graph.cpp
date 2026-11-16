#include "graph.h"

#include "history.h"

#include <QPainter>

#include <algorithm>

namespace wp {
namespace {

constexpr int kGridRows = 10;
constexpr int kSamplesPerColumn = 6;

// Points of `series`, newest at the right edge; returns their count. `points` holds kCapacity + 2.
int plot(const History &series, const QRectF &rect, double maximum, QPointF *points)
{
    const double step = rect.width() / (History::kCapacity - 1);
    const int n = series.size();
    for (int i = 0; i < n; ++i) {
        const double share = maximum > 0 ? std::clamp(static_cast<double>(series.at(i)) / maximum, 0.0, 1.0) : 0.0;
        points[i] = {rect.right() - (n - 1 - i) * step, rect.bottom() - share * rect.height()};
    }
    return n;
}

} // namespace

void paintGraph(QPainter &painter, const QRectF &rect, const QColor &color, const History &fill, const History *line, double maximum,
                bool grid)
{
    painter.save();
    if (grid) {
        QColor gridColor = color;
        gridColor.setAlpha(50);
        painter.setPen(gridColor);
        for (int row = 1; row < kGridRows; ++row) {
            const double y = rect.top() + rect.height() * row / kGridRows;
            painter.drawLine(QPointF(rect.left(), y), QPointF(rect.right(), y));
        }
        const double step = rect.width() / (History::kCapacity - 1);
        for (auto k = static_cast<double>(fill.pushed() % kSamplesPerColumn);; k += kSamplesPerColumn) {
            const double x = rect.right() - k * step;
            if (x <= rect.left())
                break;
            painter.drawLine(QPointF(x, rect.top()), QPointF(x, rect.bottom()));
        }
    }

    painter.setRenderHint(QPainter::Antialiasing);
    QPointF points[History::kCapacity + 2];
    if (const int n = plot(fill, rect, maximum, points); n > 0) {
        points[n] = {rect.right(), rect.bottom()};
        points[n + 1] = {points[0].x(), rect.bottom()};
        QColor area = color;
        area.setAlpha(70);
        painter.setPen(Qt::NoPen);
        painter.setBrush(area);
        painter.drawPolygon(points, n + 2);
        painter.setPen(QPen(color, 1.5));
        painter.setBrush(Qt::NoBrush);
        painter.drawPolyline(points, n);
    }
    if (line) {
        if (const int n = plot(*line, rect, maximum, points); n > 0) {
            painter.setPen(QPen(color, 1.5, Qt::DashLine));
            painter.drawPolyline(points, n);
        }
    }

    painter.setRenderHint(QPainter::Antialiasing, false);
    painter.setPen(color);
    painter.setBrush(Qt::NoBrush);
    painter.drawRect(rect.adjusted(0, 0, -1, -1));
    painter.restore();
}

Graph::Graph(const QColor &color, QWidget *parent) : QWidget(parent), color_(color)
{
    setAttribute(Qt::WA_OpaquePaintEvent);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
}

void Graph::setSeries(const History *fill, const History *line)
{
    fill_ = fill;
    line_ = line;
    update();
}

void Graph::setMaximum(double maximum)
{
    if (maximum != maximum_) {
        maximum_ = maximum;
        update();
    }
}

QSize Graph::sizeHint() const
{
    return {fontMetrics().averageCharWidth() * 60, fontMetrics().height() * 12};
}

QSize Graph::minimumSizeHint() const
{
    return {fontMetrics().averageCharWidth() * 20, fontMetrics().height() * 4};
}

void Graph::paintEvent(QPaintEvent *)
{
    QPainter painter(this);
    painter.fillRect(rect(), palette().base());
    if (fill_)
        paintGraph(painter, rect(), color_, *fill_, line_, maximum_, true);
}

} // namespace wp
