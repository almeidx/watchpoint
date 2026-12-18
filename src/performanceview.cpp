#include "performanceview.h"

#include "graph.h"
#include "history.h"
#include "sysinfo.h"
#include "units.h"

#include <QAbstractButton>
#include <QGridLayout>
#include <QLabel>
#include <QLocale>
#include <QPainter>
#include <QScrollArea>
#include <QStackedWidget>
#include <QVBoxLayout>

#include <time.h>

#include <algorithm>
#include <cmath>

namespace wp {
namespace {

using namespace Qt::StringLiterals;
using namespace std::chrono_literals;

QFont scaled(QFont font, double factor)
{
    if (font.pointSizeF() > 0)
        font.setPointSizeF(font.pointSizeF() * factor);
    else
        font.setPixelSize(static_cast<int>(std::lround(font.pixelSize() * factor)));
    return font;
}

QColor muted(const QPalette &palette)
{
    QColor color = palette.color(QPalette::WindowText);
    color.setAlphaF(0.7f);
    return color;
}

QString wholePercent(double value)
{
    return QString::number(std::lround(std::clamp(value, 0.0, 100.0))) + u'%';
}

QString gigahertz(double mhz)
{
    return QLocale().toString(mhz / 1000.0, 'f', 2) + u" GHz"_s;
}

QString upTime()
{
    timespec now{};
    ::clock_gettime(CLOCK_BOOTTIME, &now);
    const long long s = now.tv_sec;
    // A QChar, not u'0': before Qt 6.9 a char16_t fill character makes the call ambiguous.
    const QChar zero = u'0';
    return u"%1:%2:%3:%4"_s.arg(s / 86400).arg(s / 3600 % 24, 2, 10, zero).arg(s / 60 % 60, 2, 10, zero).arg(s % 60, 2, 10, zero);
}

// The smallest 1, 2 or 5 × 10^k (k ≥ 0) at or above `value`.
double niceCeil(double value)
{
    value = std::min(value, 1e12);
    for (double decade = 1;; decade *= 10) {
        for (const double m : {1.0, 2.0, 5.0}) {
            if (value <= m * decade)
                return m * decade;
        }
    }
}

struct Scale {
    double maximum; // in bytes per second
    QString label;
};

// The top of a disk transfer graph, in binary units.
Scale diskScale(double peak)
{
    peak = std::max(peak, 100 * units::kKiB);
    const auto [unit, name] = peak >= 1000 * units::kMiB ? std::pair(units::kGiB, u" GiB/s"_s)
                            : peak >= 1000 * units::kKiB ? std::pair(units::kMiB, u" MiB/s"_s)
                                                         : std::pair(units::kKiB, u" KiB/s"_s);
    const double n = niceCeil(peak / unit);
    return {n * unit, QLocale().toString(n, 'f', 0) + name};
}

// The top of a network throughput graph, in decimal bits like link speeds.
Scale networkScale(double peakBytes)
{
    const double peak = std::max(peakBytes * 8, 100e3);
    const auto [unit, name] = peak >= 1e9 ? std::pair(1e9, u" Gbps"_s)
                            : peak >= 1e6 ? std::pair(1e6, u" Mbps"_s)
                                          : std::pair(1e3, u" Kbps"_s);
    const double n = niceCeil(peak / unit);
    return {n * unit / 8, QLocale().toString(n, 'f', 0) + name};
}

// One entry of the resource list: a small graph and a few lines of text.
class Tile final : public QAbstractButton {
public:
    explicit Tile(const QColor &color) : color_(color)
    {
        setCheckable(true);
        setAutoExclusive(true);
        setFocusPolicy(Qt::StrongFocus);
        setAttribute(Qt::WA_Hover);
        setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    }

    void setGraph(const History *fill, const History *line, double maximum)
    {
        fill_ = fill;
        line_ = line;
        maximum_ = maximum;
        update();
    }

    void setTexts(const QString &title, const QString &first, const QString &second)
    {
        if (title == title_ && first == first_ && second == second_)
            return;
        title_ = title;
        first_ = first;
        second_ = second;
        update();
    }

    QSize sizeHint() const override
    {
        const QFontMetrics metrics = fontMetrics();
        const int pad = metrics.height() / 2;
        const QSize graph = graphSize();
        const int text = QFontMetrics(scaled(font(), 1.2)).height() + 2 * metrics.height();
        return {graph.width() + 3 * pad + metrics.averageCharWidth() * 18, std::max(graph.height(), text) + 2 * pad};
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        const QPalette &palette = this->palette();
        const QRectF frame = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        painter.setRenderHint(QPainter::Antialiasing);
        if (isChecked() || underMouse()) {
            QColor background = palette.color(QPalette::Highlight);
            background.setAlpha(isChecked() ? 70 : 30);
            painter.setPen(Qt::NoPen);
            painter.setBrush(background);
            painter.drawRoundedRect(frame, 4, 4);
        }
        if (hasFocus()) {
            painter.setPen(palette.color(QPalette::Highlight));
            painter.setBrush(Qt::NoBrush);
            painter.drawRoundedRect(frame, 4, 4);
        }
        painter.setRenderHint(QPainter::Antialiasing, false);

        const QFontMetrics metrics = fontMetrics();
        const int pad = metrics.height() / 2;
        const QSize size = graphSize();
        const QRect graph(QPoint(pad, (height() - size.height()) / 2), size);
        painter.fillRect(graph, palette.base());
        if (fill_)
            paintGraph(painter, graph, color_, *fill_, line_, maximum_, false);

        const QFont titleFont = scaled(font(), 1.2);
        const QFontMetrics titleMetrics(titleFont);
        const int x = graph.right() + 1 + pad;
        const int width = this->width() - x - pad;
        const int lines = second_.isEmpty() ? 1 : 2;
        int y = (height() - titleMetrics.height() - lines * metrics.height()) / 2;
        painter.setFont(titleFont);
        painter.setPen(palette.color(QPalette::WindowText));
        painter.drawText(QRect(x, y, width, titleMetrics.height()), Qt::AlignLeft | Qt::AlignVCenter,
                         titleMetrics.elidedText(title_, Qt::ElideRight, width));
        y += titleMetrics.height();
        painter.setFont(font());
        painter.setPen(muted(palette));
        for (const QString *line : {&first_, &second_}) {
            painter.drawText(QRect(x, y, width, metrics.height()), Qt::AlignLeft | Qt::AlignVCenter,
                             metrics.elidedText(*line, Qt::ElideRight, width));
            y += metrics.height();
        }
    }

private:
    QSize graphSize() const
    {
        const int h = fontMetrics().height();
        return {h * 4, h * 3};
    }

    QColor color_;
    const History *fill_ = nullptr;
    const History *line_ = nullptr;
    double maximum_ = 100;
    QString title_;
    QString first_;
    QString second_;
};

// Details of one resource: its graphs, and its figures below them.
class Page final : public QWidget {
public:
    explicit Page(QWidget *parent) : QWidget(parent), title_(new QLabel(this)), subtitle_(new QLabel(this))
    {
        const int em = fontMetrics().height();
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(em / 2, 0, 0, 0);

        auto *header = new QHBoxLayout;
        title_->setFont(scaled(font(), 2.0));
        subtitle_->setFont(scaled(font(), 1.25));
        subtitle_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        subtitle_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        subtitle_->setTextInteractionFlags(Qt::TextSelectableByMouse);
        header->addWidget(title_);
        header->addWidget(subtitle_, 1);
        layout->addLayout(header);

        graphs_ = new QVBoxLayout;
        graphs_->setSpacing(em / 4);
        layout->addLayout(graphs_, 1);

        auto *figures = new QHBoxLayout;
        values_ = new QGridLayout;
        values_->setHorizontalSpacing(em * 2);
        values_->setVerticalSpacing(em / 2);
        info_ = new QGridLayout;
        info_->setHorizontalSpacing(em);
        info_->setVerticalSpacing(em / 6);
        figures->addLayout(values_);
        figures->addSpacing(em * 3);
        figures->addLayout(info_);
        figures->addStretch();
        layout->addSpacing(em / 2);
        layout->addLayout(figures);
    }

    void setTitle(const QString &title, const QString &subtitle)
    {
        title_->setText(title);
        subtitle_->setText(subtitle);
    }

    Graph *addGraph(const QColor &color, const QString &caption)
    {
        auto *top = new QHBoxLayout;
        QLabel *scale = mutedLabel({});
        top->addWidget(mutedLabel(caption));
        top->addStretch();
        top->addWidget(scale);
        auto *graph = new Graph(color, this);
        auto *bottom = new QHBoxLayout;
        QLabel *span = mutedLabel({});
        bottom->addWidget(span);
        bottom->addStretch();
        bottom->addWidget(mutedLabel(u"0"_s));
        if (!rows_.empty())
            graphs_->addSpacing(fontMetrics().height() / 2);
        graphs_->addLayout(top);
        graphs_->addWidget(graph, 1);
        graphs_->addLayout(bottom);
        rows_.push_back({graph, scale, span});
        return graph;
    }

    size_t graphCount() const { return rows_.size(); }
    Graph *graph(size_t i) const { return rows_[i].graph; }
    void setScale(size_t i, const QString &label) { rows_[i].scale->setText(label); }
    void setSpan(const QString &span)
    {
        for (const Row &row : rows_)
            row.span->setText(span);
    }

    // A figure in large print under its caption.
    QLabel *addValue(const QString &caption, int row, int column)
    {
        auto *box = new QVBoxLayout;
        box->setSpacing(0);
        box->addWidget(mutedLabel(caption));
        auto *value = new QLabel(this);
        value->setFont(scaled(font(), 1.6));
        box->addWidget(value);
        values_->addLayout(box, row, column, Qt::AlignLeft | Qt::AlignTop);
        return value;
    }

    // A "key: value" line.
    QLabel *addInfo(const QString &key, const QString &value = {})
    {
        info_->addWidget(mutedLabel(key + u':'), infoRows_, 0);
        auto *label = new QLabel(value, this);
        label->setTextInteractionFlags(Qt::TextSelectableByMouse);
        info_->addWidget(label, infoRows_++, 1);
        return label;
    }

private:
    struct Row {
        Graph *graph;
        QLabel *scale;
        QLabel *span;
    };

    QLabel *mutedLabel(const QString &text)
    {
        auto *label = new QLabel(text, this);
        QPalette palette = label->palette();
        palette.setColor(QPalette::WindowText, muted(palette));
        label->setPalette(palette);
        return label;
    }

    QLabel *title_;
    QLabel *subtitle_;
    QVBoxLayout *graphs_;
    QGridLayout *values_;
    QGridLayout *info_;
    int infoRows_ = 0;
    std::vector<Row> rows_;
};

} // namespace

struct PerformanceView::Resource {
    Kind kind = Kind::Cpu;
    std::string id; // kernel name of a disk or interface, bus address of a GPU
    Tile *tile = nullptr;
    Page *page = nullptr;
    // CPU: utilization. Memory: percent in use. Disk: active time, read and write rates. Network:
    // receive and send rates. GPU: utilization, percent of dedicated memory in use.
    History series[3];
    std::vector<QLabel *> values; // figures that change, in the order build() adds them
    std::vector<QLabel *> state;  // network: link speed, IPv4, IPv6
    uint64_t memoryUsed = 0;      // GPU
    uint64_t memoryTotal = 0;
    bool seen = false; // in the latest snapshot

    // Static descriptions, read by loadInfo().
    bool hidden = false; // a disk slot without a medium
    QString subtitle;
    QString detail;
    bool wireless = false;
};

PerformanceView::PerformanceView(QWidget *parent) : QWidget(parent), tiles_(new QVBoxLayout), pages_(new QStackedWidget(this))
{
    auto *list = new QWidget;
    list->setLayout(tiles_);
    tiles_->setContentsMargins(0, 0, 0, 0);
    tiles_->setSpacing(2);
    tiles_->addStretch();
    auto *scroll = new QScrollArea(this);
    scroll->setWidget(list);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setFixedWidth(fontMetrics().averageCharWidth() * 38);

    auto *layout = new QHBoxLayout(this);
    layout->addWidget(scroll);
    layout->addWidget(pages_, 1);

    setInterval(1s);
    select(&obtain(Kind::Cpu, {}));
    obtain(Kind::Memory, {});
}

PerformanceView::~PerformanceView() = default;

PerformanceView::Resource &PerformanceView::obtain(Kind kind, std::string_view id)
{
    const auto found = std::find_if(resources_.begin(), resources_.end(), [&](const auto &r) { return r->kind == kind && r->id == id; });
    if (found != resources_.end())
        return **found;
    // Devices in name (or bus) order: the kernel lists them in probe order.
    const auto position = std::find_if(resources_.begin(), resources_.end(),
                                       [&](const auto &r) { return r->kind > kind || (r->kind == kind && r->id > id); });
    Resource &r = **resources_.insert(position, std::make_unique<Resource>());
    r.kind = kind;
    r.id = id;
    return r;
}

// The tile and page of a resource, made when first shown.
void PerformanceView::build(Resource &r)
{
    // Windows' Task Manager colours, distinct per kind and legible on light and dark themes.
    static const QColor kColors[] = {{17, 125, 187}, {139, 18, 174}, {77, 166, 12}, {167, 79, 1}, {172, 57, 49}};
    const QColor color = kColors[static_cast<int>(r.kind)];
    r.tile = new Tile(color);
    if (&r == current_)
        r.tile->setChecked(true);
    connect(r.tile, &QAbstractButton::toggled, this, [this, &r](bool on) {
        if (on)
            select(&r);
    });
    r.page = new Page(pages_);
    Page &page = *r.page;
    switch (r.kind) {
    case Kind::Cpu:
        page.addGraph(color, tr("% Utilization"))->setSeries(&r.series[0]);
        page.setScale(0, u"100%"_s);
        r.tile->setGraph(&r.series[0], nullptr, 100);
        r.values = {page.addValue(tr("Utilization"), 0, 0), page.addValue(tr("Speed"), 0, 1), page.addValue(tr("Processes"), 1, 0),
                    page.addValue(tr("Threads"), 1, 1), page.addValue(tr("Up time"), 2, 0)};
        break;
    case Kind::Memory:
        page.addGraph(color, tr("Memory usage"))->setSeries(&r.series[0]);
        r.tile->setGraph(&r.series[0], nullptr, 100);
        r.values = {page.addValue(tr("In use"), 0, 0), page.addValue(tr("Available"), 0, 1), page.addValue(tr("Committed"), 1, 0),
                    page.addValue(tr("Cached"), 1, 1), page.addValue(tr("Swap"), 2, 0),      page.addValue(tr("Compressed"), 2, 1)};
        r.values[2]->setToolTip(tr("Memory promised to processes, and the kernel's commit limit. Linux overcommits: the first may "
                                   "exceed the second unless vm.overcommit_memory is 2."));
        r.values[5]->setToolTip(tr("RAM holding compressed swap (zram and zswap). It is part of the memory in use."));
        break;
    case Kind::Disk:
        page.addGraph(color, tr("Active time"))->setSeries(&r.series[0]);
        page.setScale(0, u"100%"_s);
        page.addGraph(color, tr("Transfer rate: read, write (dashed)"))->setSeries(&r.series[1], &r.series[2]);
        r.tile->setGraph(&r.series[0], nullptr, 100);
        r.values = {page.addValue(tr("Active time"), 0, 0), page.addValue(tr("Read speed"), 0, 1), page.addValue(tr("Write speed"), 0, 2)};
        break;
    case Kind::Network:
        page.addGraph(color, tr("Throughput: receive, send (dashed)"))->setSeries(&r.series[0], &r.series[1]);
        r.tile->setGraph(&r.series[0], &r.series[1], 1);
        r.values = {page.addValue(tr("Send"), 0, 0), page.addValue(tr("Receive"), 0, 1)};
        break;
    case Kind::Gpu:
        page.addGraph(color, tr("Utilization (busiest engine)"))->setSeries(&r.series[0]);
        page.setScale(0, u"100%"_s);
        r.tile->setGraph(&r.series[0], nullptr, 100);
        r.values = {page.addValue(tr("Utilization"), 0, 0)};
        if (r.memoryTotal > 0) {
            page.addGraph(color, tr("Dedicated memory usage"))->setSeries(&r.series[1]);
            r.values.push_back(page.addValue(tr("Dedicated memory"), 0, 1));
        }
        break;
    }
    page.setSpan(span_);

    int index = 0; // among the tiles made so far
    for (const auto &other : resources_) {
        if (other.get() == &r)
            break;
        index += other->tile != nullptr;
    }
    tiles_->insertWidget(index, r.tile);
    pages_->addWidget(r.page);
    if (&r == current_)
        pages_->setCurrentWidget(r.page);
    loadInfo(r);
}

void PerformanceView::loadInfo(Resource &r)
{
    Page &page = *r.page;
    const QLocale locale;
    switch (r.kind) {
    case Kind::Cpu: {
        const sysinfo::Cpu cpu = sysinfo::cpu();
        r.subtitle = cpu.model;
        if (cpu.baseMHz > 0)
            page.addInfo(tr("Base speed"), gigahertz(cpu.baseMHz));
        if (cpu.maxMHz > 0)
            page.addInfo(tr("Maximum speed"), gigahertz(cpu.maxMHz));
        page.addInfo(tr("Sockets"), locale.toString(cpu.sockets));
        page.addInfo(tr("Cores"), locale.toString(cpu.cores));
        page.addInfo(tr("Logical processors"), locale.toString(cpu.logical));
        using V = sysinfo::Cpu::Virtualization;
        if (cpu.virtualization != V::Unknown) {
            page.addInfo(tr("Virtualization"), cpu.virtualization == V::Enabled     ? tr("Enabled")
                                               : cpu.virtualization == V::Supported ? tr("Supported (no /dev/kvm)")
                                                                                    : tr("Not supported"));
        }
        for (int level = 0; level < 3; ++level) {
            if (cpu.cache[level])
                page.addInfo(tr("L%1 cache").arg(level + 1), units::bytes(static_cast<double>(cpu.cache[level])));
        }
        break;
    }
    case Kind::Memory:
        break;
    case Kind::Disk: {
        const sysinfo::Disk disk = sysinfo::disk(r.id);
        using K = sysinfo::Disk::Kind;
        r.subtitle = disk.model;
        r.detail = disk.kind == K::Nvme ? tr("NVMe SSD")
                 : disk.kind == K::Ssd  ? tr("SSD")
                 : disk.kind == K::Hdd  ? tr("HDD")
                                        : tr("Removable");
        r.hidden = disk.capacity == 0;
        r.tile->setVisible(!r.hidden);
        page.addInfo(tr("Capacity"), units::bytes(static_cast<double>(disk.capacity)));
        page.addInfo(tr("Type"), r.detail);
        if (!disk.mounts.isEmpty()) {
            constexpr qsizetype kShown = 4;
            QString mounts = disk.mounts.mid(0, kShown).join(u", "_s);
            if (disk.mounts.size() > kShown)
                mounts += u", …"_s;
            page.addInfo(tr("Mounted at"), mounts)->setToolTip(disk.mounts.join(u'\n'));
        }
        break;
    }
    case Kind::Network: {
        const sysinfo::Network network = sysinfo::network(r.id);
        r.wireless = network.wireless;
        r.subtitle = network.adapter.isEmpty() ? QString::fromStdString(r.id) : network.adapter;
        page.addInfo(tr("Interface"), QString::fromStdString(r.id));
        if (!network.driver.isEmpty())
            page.addInfo(tr("Driver"), network.driver);
        r.state = {page.addInfo(tr("Link speed")), page.addInfo(tr("IPv4 address")), page.addInfo(tr("IPv6 address"))};
        break;
    }
    case Kind::Gpu: {
        const sysinfo::Gpu gpu = sysinfo::gpu(r.id);
        r.subtitle = gpu.name;
        if (!gpu.driver.isEmpty())
            page.addInfo(tr("Driver"), gpu.driver);
        page.addInfo(tr("Location"), QString::fromStdString(r.id));
        break;
    }
    }
}

void PerformanceView::removeUnseen(Kind kind)
{
    for (auto it = resources_.begin(); it != resources_.end();) {
        Resource &r = **it;
        if (r.kind != kind || r.seen) {
            ++it;
            continue;
        }
        if (current_ == &r)
            select(resources_.front().get()); // the CPU
        delete r.tile;
        delete r.page;
        it = resources_.erase(it);
    }
}

void PerformanceView::apply(const Snapshot &snapshot)
{
    if (snapshot.baseline)
        return; // no rates yet
    totals_ = snapshot.totals;
    system_ = snapshot.system;
    for (const auto &r : resources_)
        r->seen = false;

    // The CPU and memory come first (made by the constructor, sorted by kind).
    resources_[0]->series[0].push(totals_.cpu);
    resources_[1]->series[0].push(totals_.memory);
    for (const DiskSample &disk : system_.disks) {
        Resource &r = obtain(Kind::Disk, disk.name);
        r.seen = true;
        r.series[0].push(disk.active);
        r.series[1].push(static_cast<float>(disk.readRate));
        r.series[2].push(static_cast<float>(disk.writeRate));
    }
    removeUnseen(Kind::Disk);
    for (const NetworkSample &network : system_.networks) {
        Resource &r = obtain(Kind::Network, network.name);
        r.seen = true;
        r.series[0].push(static_cast<float>(network.receiveRate));
        r.series[1].push(static_cast<float>(network.sendRate));
    }
    removeUnseen(Kind::Network);
    if (system_.gpusSampled) { // otherwise GPUs keep their tiles, without new samples
        for (const GpuSample &gpu : system_.gpus) {
            Resource &r = obtain(Kind::Gpu, gpu.slot);
            r.seen = true;
            r.memoryUsed = gpu.memoryUsed;
            r.memoryTotal = gpu.memoryTotal;
            r.series[0].push(gpu.busy);
            r.series[1].push(gpu.memoryTotal
                                 ? static_cast<float>(static_cast<double>(gpu.memoryUsed) * 100.0 / static_cast<double>(gpu.memoryTotal))
                                 : 0.0f);
        }
        removeUnseen(Kind::Gpu);
    }
    if (active_)
        refresh();
}

void PerformanceView::setInterval(std::chrono::milliseconds interval)
{
    if (interval <= 0ms)
        return; // paused: the graphs keep their time scale
    const auto seconds = static_cast<int>(std::lround(static_cast<double>(interval.count()) * (History::kCapacity - 1) / 1000.0));
    span_ = seconds >= 120 && seconds % 60 == 0 ? tr("%n minutes", nullptr, seconds / 60) : tr("%n seconds", nullptr, seconds);
    for (const auto &r : resources_) {
        if (r->page)
            r->page->setSpan(span_);
    }
}

void PerformanceView::setActive(bool active)
{
    if (active == active_)
        return;
    active_ = active;
    if (active)
        refresh();
}

void PerformanceView::select(Resource *r)
{
    current_ = r;
    if (r->tile) {
        r->tile->setChecked(true);
        pages_->setCurrentWidget(r->page);
    }
    if (active_)
        refresh();
}

void PerformanceView::refresh()
{
    int ordinals[5] = {};
    for (const auto &r : resources_) {
        if (!r->tile)
            build(*r);
        if (r->hidden)
            continue;
        const int ordinal = ordinals[static_cast<int>(r->kind)]++;
        refreshTile(*r, ordinal);
        if (r.get() == current_)
            refreshPage(*r, ordinal);
    }
}

QString PerformanceView::title(const Resource &r, int ordinal) const
{
    switch (r.kind) {
    case Kind::Cpu:
        return tr("CPU");
    case Kind::Memory:
        return tr("Memory");
    case Kind::Disk:
        return tr("Disk %1 (%2)").arg(ordinal).arg(QString::fromStdString(r.id));
    case Kind::Network:
        return r.wireless ? tr("Wi-Fi") : tr("Ethernet");
    case Kind::Gpu:
        return tr("GPU %1").arg(ordinal);
    }
    return {};
}

void PerformanceView::refreshTile(Resource &r, int ordinal)
{
    const QLocale locale;
    QString first, second;
    switch (r.kind) {
    case Kind::Cpu:
        first = wholePercent(totals_.cpu);
        if (system_.cpuFrequency > 0)
            first += u"  "_s + gigahertz(system_.cpuFrequency);
        break;
    case Kind::Memory: {
        const auto total = static_cast<double>(totals_.memoryTotal);
        const double used = total - static_cast<double>(system_.memoryAvailable);
        first = u"%1/%2 GiB (%3)"_s.arg(locale.toString(used / units::kGiB, 'f', 1), locale.toString(total / units::kGiB, 'f', 1),
                                        wholePercent(totals_.memory));
        break;
    }
    case Kind::Disk:
        first = r.detail;
        second = wholePercent(r.series[0].last());
        break;
    case Kind::Network: {
        first = QString::fromStdString(r.id);
        second = tr("S: %1  R: %2").arg(units::bitRate(r.series[1].last()), units::bitRate(r.series[0].last()));
        const Scale scale = networkScale(std::max(r.series[0].max(), r.series[1].max()));
        r.tile->setGraph(&r.series[0], &r.series[1], scale.maximum);
        break;
    }
    case Kind::Gpu:
        first = r.subtitle;
        second = wholePercent(r.series[0].last());
        break;
    }
    r.tile->setTexts(title(r, ordinal), first, second);
    r.tile->update(); // a new sample
}

void PerformanceView::refreshPage(Resource &r, int ordinal)
{
    Page &page = *r.page;
    const QLocale locale;
    QString subtitle = r.subtitle;
    switch (r.kind) {
    case Kind::Cpu:
        r.values[0]->setText(wholePercent(totals_.cpu));
        r.values[1]->setText(system_.cpuFrequency > 0 ? gigahertz(system_.cpuFrequency) : u"—"_s);
        r.values[2]->setText(locale.toString(system_.processes));
        r.values[3]->setText(locale.toString(system_.threads));
        r.values[4]->setText(upTime());
        break;
    case Kind::Memory: {
        const auto total = static_cast<double>(totals_.memoryTotal);
        subtitle = units::bytes(total);
        page.setScale(0, subtitle);
        r.values[0]->setText(units::bytes(total - static_cast<double>(system_.memoryAvailable)));
        r.values[1]->setText(units::bytes(static_cast<double>(system_.memoryAvailable)));
        r.values[2]->setText(
            u"%1 / %2"_s.arg(units::bytes(static_cast<double>(system_.committed)), units::bytes(static_cast<double>(system_.commitLimit))));
        r.values[3]->setText(units::bytes(static_cast<double>(system_.memoryCached)));
        r.values[4]->setText(system_.swapTotal == 0
                                 ? tr("None")
                                 : u"%1 / %2"_s.arg(units::bytes(static_cast<double>(system_.swapTotal - system_.swapFree)),
                                                    units::bytes(static_cast<double>(system_.swapTotal))));
        r.values[5]->setText(units::bytes(static_cast<double>(system_.zswap + system_.zram)));
        break;
    }
    case Kind::Disk: {
        const Scale scale = diskScale(std::max(r.series[1].max(), r.series[2].max()));
        page.graph(1)->setMaximum(scale.maximum);
        page.setScale(1, scale.label);
        r.values[0]->setText(wholePercent(r.series[0].last()));
        r.values[1]->setText(units::rate(r.series[1].last()));
        r.values[2]->setText(units::rate(r.series[2].last()));
        break;
    }
    case Kind::Network: {
        const Scale scale = networkScale(std::max(r.series[0].max(), r.series[1].max()));
        page.graph(0)->setMaximum(scale.maximum);
        page.setScale(0, scale.label);
        r.values[0]->setText(units::bitRate(r.series[1].last()));
        r.values[1]->setText(units::bitRate(r.series[0].last()));
        // Addresses and link speed change rarely, but cheaply read: only for the page on screen.
        const sysinfo::NetworkState state = sysinfo::networkState(r.id);
        r.state[0]->setText(state.linkMbps >= 1000 ? locale.toString(state.linkMbps / 1000.0, 'g', 3) + u" Gbps"_s
                            : state.linkMbps > 0   ? locale.toString(state.linkMbps) + u" Mbps"_s
                                                   : u"—"_s);
        r.state[1]->setText(state.ipv4.isEmpty() ? u"—"_s : state.ipv4);
        r.state[2]->setText(state.ipv6.isEmpty() ? u"—"_s : state.ipv6);
        break;
    }
    case Kind::Gpu:
        r.values[0]->setText(wholePercent(r.series[0].last()));
        if (r.values.size() > 1 && r.memoryTotal) {
            const auto total = static_cast<double>(r.memoryTotal);
            page.setScale(1, units::bytes(total));
            r.values[1]->setText(u"%1 / %2"_s.arg(units::bytes(static_cast<double>(r.memoryUsed)), units::bytes(total)));
        }
        break;
    }
    page.setTitle(title(r, ordinal), subtitle);
    for (size_t i = 0; i < page.graphCount(); ++i) // a new sample
        page.graph(i)->update();
}

} // namespace wp
