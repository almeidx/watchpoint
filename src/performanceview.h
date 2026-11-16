#pragma once

// The Performance tab: a list of the machine's resources (CPU, memory, disks, network adapters,
// GPUs) with a small graph each, and a page of graphs and figures for the selected one.

#include "snapshot.h"

#include <QWidget>

#include <chrono>
#include <memory>
#include <string_view>
#include <vector>

class QStackedWidget;
class QVBoxLayout;

namespace wp {

class PerformanceView final : public QWidget {
    Q_OBJECT

public:
    explicit PerformanceView(QWidget *parent = nullptr);
    ~PerformanceView() override;

    // Records every snapshot (graphs keep their history while hidden); texts and graphs are only
    // updated while active.
    void apply(const Snapshot &snapshot);
    void setInterval(std::chrono::milliseconds interval);
    void setActive(bool active);

private:
    enum class Kind : uint8_t { Cpu, Memory, Disk, Network, Gpu };
    struct Resource;

    Resource &obtain(Kind kind, std::string_view id);
    void build(Resource &r);
    void removeUnseen(Kind kind);
    void loadInfo(Resource &r);
    void select(Resource *r);
    void refresh();
    void refreshTile(Resource &r, int ordinal);
    void refreshPage(Resource &r, int ordinal);
    QString title(const Resource &r, int ordinal) const;

    QVBoxLayout *tiles_;
    QStackedWidget *pages_;
    std::vector<std::unique_ptr<Resource>> resources_; // by kind, then in order of appearance
    Resource *current_ = nullptr;
    Totals totals_;
    System system_;
    QString span_;
    bool active_ = false;
};

} // namespace wp
