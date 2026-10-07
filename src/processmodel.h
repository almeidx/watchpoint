#pragma once

// Tree model of the process list: sections (Apps / Background / System) > groups > processes.
// Sorting and filtering happen inside the model; every snapshot is merged into persistent rows and
// the tree is rebuilt, emitting one layout change only when its shape or order actually changed.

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
#include <vector>

class QPalette;

namespace wp {

class ProcessModel final : public QAbstractItemModel {
    Q_OBJECT

public:
    enum Column { Name, Pid, Status, Cpu, Memory, Disk, Gpu, GpuMemory, CommandLine, ColumnCount };

    explicit ProcessModel(QObject *parent = nullptr);
    ~ProcessModel() override;

    void apply(const Snapshot &snapshot);
    void setGroupByType(bool on);
    void setFilter(const QString &text);
    void setPalette(const QPalette &palette, const QFont &font);

    struct Target {
        pid_t pid;
        uint64_t startTime;
        char state;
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
    void sortChildren(std::vector<Node *> &children) const;
    int compare(const Entry *a, const Entry *b) const;
    bool matches(const QString &text) const;
    bool matches(const ProcessRow &row) const;
    QModelIndex indexOf(const Node *node, int column = 0) const;
    const QIcon &groupIcon(const GroupRow &group) const;
    const GroupRow *groupOf(const ProcessRow &row) const;
    QVariant display(const Entry &entry, int column) const;
    const QBrush *heat(const Entry &entry, int column) const;

    Node root_{Kind::Root};
    std::array<SectionRow, kSectionCount> sections_;
    std::vector<std::unique_ptr<ProcessRow>> rows_; // ascending pid
    std::vector<std::unique_ptr<ProcessRow>> mergedRows_;
    std::vector<std::unique_ptr<ProcessRow>> dead_;
    std::vector<ProcessRow *> loose_;
    std::vector<std::unique_ptr<GroupRow>> groups_; // index: group id (0 unused)
    std::vector<GroupRow *> shownGroups_;
    std::vector<GroupRow *> nextShownGroups_;

    Totals totals_;
    bool helperActive_ = false;
    bool groupByType_ = true;
    QString filter_;
    std::optional<pid_t> filterPid_;
    int sortColumn_ = Cpu;
    Qt::SortOrder sortOrder_ = Qt::DescendingOrder;

    static constexpr int kHeatLevels = 32;
    std::array<QBrush, kHeatLevels> heat_;
    QFont bold_;
    QBrush dimmed_;
    QIcon processIcon_;
};

} // namespace wp
