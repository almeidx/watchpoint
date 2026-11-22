#pragma once

// Model of the process list, in one of two layouts. Grouped, for the Apps tab: sections (Apps /
// Background / System) > groups > processes. Flat, for the Processes tab: one row per process.
// Sorting and filtering happen inside the model; every snapshot is merged into persistent rows and
// the layout is rebuilt, emitting one layout change only when its shape or order actually changed.

#include "search.h"
#include "snapshot.h"

#include <QAbstractItemModel>
#include <QBrush>
#include <QFont>
#include <QIcon>
#include <QString>

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

class QPalette;

namespace wp {

class ProcessModel final : public QAbstractItemModel {
    Q_OBJECT

public:
    enum Column { Name, Pid, Status, User, Cpu, Memory, Disk, Gpu, GpuMemory, Description, CommandLine, ColumnCount };
    enum class Layout : uint8_t { Grouped, Flat };

    explicit ProcessModel(Layout layout, QObject *parent = nullptr);
    ~ProcessModel() override;

    void apply(const Snapshot &snapshot);
    // An inactive model (its tab is hidden) only merges snapshots; its layout, which its view keeps
    // until then, is rebuilt when it is activated.
    void setActive(bool active);
    void setGroupByType(bool on);
    void setFilter(const QString &text);
    bool filtering() const { return !search_.empty(); }
    void setPalette(const QPalette &palette, const QFont &font);
    // Whether the column applies to this layout: the grouped one lacks those that only describe
    // single processes.
    bool hasColumn(int column) const;

    struct Target {
        pid_t pid;
        uint64_t startTime;
        bool stopped; // suspended
    };
    // The processes behind a row: itself, or every member of a group.
    std::vector<Target> targets(const QModelIndex &index) const;
    bool isSection(const QModelIndex &index) const;
    // Group id of a group row, else 0.
    uint32_t groupId(const QModelIndex &index) const;
    void forEachGroupRow(const std::function<void(uint32_t id, const QModelIndex &index)> &f) const;
    void forEachSectionRow(const std::function<void(const QModelIndex &index)> &f) const;

    QModelIndex index(int row, int column, const QModelIndex &parent = {}) const override;
    QModelIndex parent(const QModelIndex &child) const override;
    int rowCount(const QModelIndex &parent = {}) const override;
    int columnCount(const QModelIndex &parent = {}) const override;
    bool hasChildren(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role) const override;
    void sort(int column, Qt::SortOrder order) override;
    Qt::ItemFlags flags(const QModelIndex &index) const override;

Q_SIGNALS:
    // Rows were added, removed or moved (views lose expansion state of re-added rows).
    void layoutRebuilt();

private:
    enum class Kind : uint8_t { Root, Section, Group, Process };

    struct Metrics {
        float cpu = 0;
        float gpu = 0;
        uint64_t memory = 0;
        uint64_t swap = 0; // the part of `memory` swapped out
        uint64_t gpuMemory = 0;
        double disk = 0; // bytes per second
        bool diskKnown = false;
    };

    struct Node {
        explicit Node(Kind k) : kind(k) {}
        Kind kind;
        int row = 0;
        Node *parent = nullptr;
        std::vector<Node *> children;
        // The layout under construction in rebuild().
        int nextRow = 0;
        Node *nextParent = nullptr;
        std::vector<Node *> nextChildren;
    };

    // A row with metrics: a group or a process.
    struct Entry : Node {
        using Node::Node;
        QString name;
        Metrics metrics;
        pid_t pid = 0;  // groups: lowest member pid
        char state = 0; // groups: 'T' when every member is stopped
    };

    struct ProcessRow : Entry {
        ProcessRow() : Entry(Kind::Process) {}
        uint64_t startTime = 0;
        uint32_t group = 0;
        uid_t uid = 0;
        Section section = Section::System;
        QString commandLine;
    };

    struct GroupRow : Entry {
        GroupRow() : Entry(Kind::Group) {}
        uint32_t id = 0;
        GroupKind groupKind = GroupKind::Service;
        Section section = Section::System;
        QString fixedName; // empty: named after the first member
        QString iconName;
        QString iconFallback;
        mutable std::optional<QIcon> icon;
        std::vector<ProcessRow *> members;
    };

    struct SectionRow : Node {
        SectionRow() : Node(Kind::Section) {}
        Section section = Section::Apps;
    };

    void rebuild();
    void layOutGroups();
    static void adopt(Node &parent);
    void retire(std::unique_ptr<ProcessRow> row);
    void sortChildren(std::vector<Node *> &children) const;
    int compare(const Entry *a, const Entry *b) const;
    bool matches(const ProcessRow &row) const;
    QModelIndex indexOf(const Node *node, int column = 0) const;
    const QIcon &groupIcon(const GroupRow &group) const;
    const GroupRow *groupOf(const ProcessRow &row) const;
    const QString &userName(uid_t uid) const;
    // The app or service the process belongs to.
    const QString &description(const ProcessRow &row) const;
    QVariant display(const Entry &entry, int column) const;
    const QBrush *heat(const Entry &entry, int column) const;

    const Layout layout_;
    Node root_{Kind::Root};
    std::array<SectionRow, kSectionCount> sections_;
    std::vector<std::unique_ptr<ProcessRow>> rows_; // ascending pid
    std::vector<std::unique_ptr<ProcessRow>> mergedRows_;
    std::vector<std::unique_ptr<ProcessRow>> dead_; // left the processes while in the layout
    std::vector<ProcessRow *> loose_;
    std::vector<std::unique_ptr<GroupRow>> groups_; // index: group id (0 unused); never shrinks
    // The groups the latest layOutGroups() gave members, ascending id: the only ones rebuild()
    // resets, so that a tick costs what is running rather than every group ever created.
    std::vector<GroupRow *> liveGroups_;
    std::vector<GroupRow *> shownGroups_;
    std::vector<GroupRow *> nextShownGroups_;
    std::unordered_map<uid_t, QString> users_;

    Totals totals_;
    bool helperActive_ = false;
    bool active_ = true;
    bool groupByType_ = true;
    Search search_;
    int sortColumn_ = Cpu;
    Qt::SortOrder sortOrder_ = Qt::DescendingOrder;

    static constexpr int kHeatLevels = 32;
    std::array<QBrush, kHeatLevels> heat_;
    QFont bold_;
    QBrush dimmed_;
    QIcon processIcon_;
    QString running_;      // Status of processes neither suspended nor zombies, in the flat layout
    QString kernelThread_; // Description of kernel threads
};

} // namespace wp
