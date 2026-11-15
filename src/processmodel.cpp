#include "processmodel.h"

#include "headerroles.h"

#include <QFileInfo>
#include <QLocale>
#include <QPalette>

#include <algorithm>
#include <cmath>

namespace wp {
namespace {

using namespace Qt::StringLiterals;

constexpr double kKiB = 1024.0;
constexpr double kMiB = kKiB * 1024.0;
constexpr double kGiB = kMiB * 1024.0;

QString percent(double value)
{
    if (value < 0.05)
        return u"0%"_s;
    return QLocale().toString(value, 'f', 1) + u'%';
}

// Binary units, switching at 1000 so that values stay within five significant characters.
QString bytes(double value)
{
    if (value <= 0)
        return u"0 MiB"_s;
    const QLocale locale;
    if (value >= 1000 * kMiB)
        return locale.toString(value / kGiB, 'f', 2) + u" GiB"_s;
    if (value >= 1000 * kKiB)
        return locale.toString(value / kMiB, 'f', 1) + u" MiB"_s;
    return locale.toString(std::max(1.0, std::round(value / kKiB)), 'f', 0) + u" KiB"_s;
}

QString rate(double value)
{
    if (value <= 0)
        return u"0 MiB/s"_s;
    const QLocale locale;
    if (value >= 1000 * kMiB)
        return locale.toString(value / kGiB, 'f', 2) + u" GiB/s"_s;
    if (value >= 1000 * kKiB)
        return locale.toString(value / kMiB, 'f', 1) + u" MiB/s"_s;
    return locale.toString(value / kKiB, 'f', 1) + u" KiB/s"_s;
}

QString headerWithTotal(float total, const QString &label)
{
    return u"%1%\n%2"_s.arg(std::lround(total)).arg(label);
}

bool stopped(char state)
{
    return state == 'T';
}

// Suspended and zombie processes are dimmed and sort apart; the optional Status column spells it out.
bool inactive(char state)
{
    return stopped(state) || state == 'Z';
}

struct ColumnInfo {
    struct Defaults {
        bool hidden = false;
        bool sorted = false; // the column sorted by default, in its initial order
    };

    const char *title;
    const char *toolTip = nullptr;
    bool numeric = false;           // right-aligned
    bool metric = false;            // a usage figure: sorted busiest first
    float Totals::*total = nullptr; // shown above the title; negative: not measured
    bool needsHelper = false;       // not readable for every process without watchpoint-helper
    bool processOnly = false;       // describes single processes: not in the grouped layout
    int widthChars = 0;
    QString (*widthSample)() = nullptr;
    Defaults grouped = {};
    Defaults flat = {};
};

// Like Windows' Task Manager: the Apps tab by CPU, the Processes tab (its Details tab) by name.
// Changing a column or a default (width, hidden, sort): bump kHeaderVersion in mainwindow.cpp, or
// saved layouts keep the old ones.
constexpr ColumnInfo kColumns[] = {
    {.title = QT_TRANSLATE_NOOP("wp::ProcessModel", "Name"), .flat = {.sorted = true}},
    {.title = QT_TRANSLATE_NOOP("wp::ProcessModel", "PID"),
     .numeric = true,
     .widthSample = [] { return u"4194304"_s; }, // the kernel's PID_MAX_LIMIT
     .grouped = {.hidden = true}},
    {.title = QT_TRANSLATE_NOOP("wp::ProcessModel", "Status"),
     .widthSample = [] { return ProcessModel::tr("Suspended"); },
     .grouped = {.hidden = true}},
    {.title = QT_TRANSLATE_NOOP("wp::ProcessModel", "User name"),
     .toolTip = QT_TRANSLATE_NOOP("wp::ProcessModel", "Owner of the process (its real user ID)"),
     .processOnly = true,
     .widthChars = 14},
    {.title = QT_TRANSLATE_NOOP("wp::ProcessModel", "CPU"),
     .toolTip = QT_TRANSLATE_NOOP("wp::ProcessModel", "Share of total processor time"),
     .numeric = true,
     .metric = true,
     .total = &Totals::cpu,
     .widthSample = [] { return percent(100.0); },
     .grouped = {.sorted = true}},
    {.title = QT_TRANSLATE_NOOP("wp::ProcessModel", "Memory"),
     .toolTip = QT_TRANSLATE_NOOP("wp::ProcessModel", "Private resident memory (header: memory in use)"),
     .numeric = true,
     .metric = true,
     .total = &Totals::memory,
     .widthSample = [] { return bytes(999.9 * kMiB); }},
    {.title = QT_TRANSLATE_NOOP("wp::ProcessModel", "Disk"),
     .toolTip = QT_TRANSLATE_NOOP("wp::ProcessModel", "Disk throughput (header: busiest disk's active time)"),
     .numeric = true,
     .metric = true,
     .total = &Totals::disk,
     .needsHelper = true,
     .widthSample = [] { return rate(999.9 * kKiB); }},
    {.title = QT_TRANSLATE_NOOP("wp::ProcessModel", "GPU"),
     .toolTip = QT_TRANSLATE_NOOP("wp::ProcessModel", "Busiest GPU engine"),
     .numeric = true,
     .metric = true,
     .total = &Totals::gpu,
     .widthSample = [] { return percent(100.0); }},
    {.title = QT_TRANSLATE_NOOP("wp::ProcessModel", "GPU memory"),
     .toolTip = QT_TRANSLATE_NOOP("wp::ProcessModel", "Dedicated GPU memory"),
     .numeric = true,
     .metric = true,
     .widthSample = [] { return bytes(999.9 * kMiB); },
     .grouped = {.hidden = true},
     .flat = {.hidden = true}},
    {.title = QT_TRANSLATE_NOOP("wp::ProcessModel", "Description"),
     .toolTip = QT_TRANSLATE_NOOP("wp::ProcessModel", "App or service the process belongs to"),
     .processOnly = true,
     .widthChars = 30},
    {.title = QT_TRANSLATE_NOOP("wp::ProcessModel", "Command line"),
     .widthChars = 60,
     .grouped = {.hidden = true},
     .flat = {.hidden = true}},
};
static_assert(std::size(kColumns) == ProcessModel::ColumnCount);

// The sections whose header shows a total, which every snapshot changes.
constexpr std::pair<int, int> kTotalColumns = [] {
    int first = -1, last = -1;
    for (int i = 0; i < static_cast<int>(std::size(kColumns)); ++i) {
        if (kColumns[i].total) {
            first = first < 0 ? i : first;
            last = i;
        }
    }
    return std::pair(first, last);
}();

} // namespace

ProcessModel::ProcessModel(Layout layout, QObject *parent)
    : QAbstractItemModel(parent)
    , layout_(layout)
    , groups_(1)
    , processIcon_(QIcon::fromTheme(u"system-run"_s, QIcon::fromTheme(u"application-x-executable"_s)))
    , running_(tr("Running"))
    , kernelThread_(tr("Kernel thread"))
{
    for (int i = 0; i < kSectionCount; ++i)
        sections_[static_cast<size_t>(i)].section = static_cast<Section>(i);
}

ProcessModel::~ProcessModel() = default;

void ProcessModel::apply(const Snapshot &snapshot)
{
    for (const GroupInfo &info : snapshot.groups) {
        if (info.id >= groups_.size())
            groups_.resize(info.id + 1);
        auto &group = groups_[info.id];
        if (!group)
            group = std::make_unique<GroupRow>();
        group->id = info.id;
        group->groupKind = info.kind;
        group->section = info.section;
        group->fixedName = QString::fromStdString(info.name);
        group->iconName = QString::fromStdString(info.icon);
        group->iconFallback = QString::fromStdString(info.iconFallback);
        group->icon.reset();
    }
    for (const UserInfo &user : snapshot.users)
        users_[user.uid] = QString::fromStdString(user.name);

    mergedRows_.clear();
    size_t i = 0;
    for (const ProcessSample &sample : snapshot.processes) {
        while (i < rows_.size() && rows_[i]->pid < sample.pid)
            retire(std::move(rows_[i++]));
        std::unique_ptr<ProcessRow> row;
        if (i < rows_.size() && rows_[i]->pid == sample.pid) {
            if (rows_[i]->startTime == sample.startTime)
                row = std::move(rows_[i]);
            else
                retire(std::move(rows_[i])); // the pid was reused
            ++i;
        }
        if (!row) {
            row = std::make_unique<ProcessRow>();
            row->pid = sample.pid;
            row->startTime = sample.startTime;
        }
        row->group = sample.group;
        row->uid = sample.uid;
        row->section = sample.section;
        row->state = sample.state;
        row->metrics = {sample.cpu, sample.gpu, sample.memory, sample.gpuMemory, std::max(sample.diskRate, 0.0), sample.diskRate >= 0};
        if (sample.info >= 0) {
            const ProcessInfo &info = snapshot.infos[static_cast<size_t>(sample.info)];
            row->name = QString::fromStdString(info.name);
            row->commandLine = QString::fromStdString(info.commandLine);
        }
        if (row->name.isEmpty())
            row->name = QString::number(row->pid);
        mergedRows_.push_back(std::move(row));
    }
    while (i < rows_.size())
        retire(std::move(rows_[i++]));
    rows_.swap(mergedRows_);

    totals_ = snapshot.totals;
    helperActive_ = snapshot.helperActive;
    rebuild();
    if (active_)
        Q_EMIT headerDataChanged(Qt::Horizontal, kTotalColumns.first, kTotalColumns.second);
}

void ProcessModel::setActive(bool active)
{
    if (active == active_)
        return;
    active_ = active;
    if (!active) {
        // Until the next rebuild(), rows outside the layout are deleted as soon as their process
        // exits (see retire()): group membership, which includes them, must not outlive the layout.
        // liveGroups_ stays: the next rebuild() still has to reset these groups' layout state.
        for (GroupRow *group : liveGroups_)
            group->members.clear();
        return;
    }
    rebuild();
    Q_EMIT headerDataChanged(Qt::Horizontal, kTotalColumns.first, kTotalColumns.second);
}

void ProcessModel::setGroupByType(bool on)
{
    if (groupByType_ == on)
        return;
    groupByType_ = on;
    rebuild();
}

void ProcessModel::setFilter(const QString &text)
{
    Search search = Search::parse(text);
    if (search == search_)
        return;
    search_ = std::move(search);
    rebuild();
}

void ProcessModel::setPalette(const QPalette &palette, const QFont &font)
{
    // Windows-style heat map: amber blended into the view's base colour, stronger with usage.
    const QColor base = palette.color(QPalette::Base);
    const QColor hot(255, 152, 0);
    const bool dark = base.lightnessF() < 0.5;
    const float low = dark ? 0.10f : 0.12f;
    const float high = dark ? 0.55f : 0.72f;
    for (int i = 0; i < kHeatLevels; ++i) {
        const float a = low + (high - low) * static_cast<float>(i) / (kHeatLevels - 1);
        const auto mix = [a](float from, float to) { return from + (to - from) * a; };
        heat_[static_cast<size_t>(i)] = QBrush(
            QColor::fromRgbF(mix(base.redF(), hot.redF()), mix(base.greenF(), hot.greenF()), mix(base.blueF(), hot.blueF())));
    }
    bold_ = font;
    bold_.setBold(true);
    dimmed_ = palette.brush(QPalette::Disabled, QPalette::Text);
}

bool ProcessModel::hasColumn(int column) const
{
    return layout_ == Layout::Flat || !kColumns[column].processOnly;
}

std::vector<ProcessModel::Target> ProcessModel::targets(const QModelIndex &index) const
{
    std::vector<Target> out;
    if (!index.isValid())
        return out;
    const auto *node = static_cast<const Node *>(index.internalPointer());
    if (node->kind == Kind::Process) {
        const auto *row = static_cast<const ProcessRow *>(node);
        out.push_back({row->pid, row->startTime, stopped(row->state)});
    } else if (node->kind == Kind::Group) {
        for (const ProcessRow *row : static_cast<const GroupRow *>(node)->members)
            out.push_back({row->pid, row->startTime, stopped(row->state)});
    }
    return out;
}

bool ProcessModel::isSection(const QModelIndex &index) const
{
    return index.isValid() && static_cast<const Node *>(index.internalPointer())->kind == Kind::Section;
}

uint32_t ProcessModel::groupId(const QModelIndex &index) const
{
    if (!index.isValid())
        return 0;
    const auto *node = static_cast<const Node *>(index.internalPointer());
    return node->kind == Kind::Group ? static_cast<const GroupRow *>(node)->id : 0;
}

void ProcessModel::forEachGroupRow(const std::function<void(uint32_t, const QModelIndex &)> &f) const
{
    for (const GroupRow *group : shownGroups_)
        f(group->id, indexOf(group));
}

void ProcessModel::forEachSectionRow(const std::function<void(const QModelIndex &)> &f) const
{
    for (const SectionRow &section : sections_) {
        if (section.parent)
            f(indexOf(&section));
    }
}

void ProcessModel::rebuild()
{
    if (!active_)
        return;
    // Every group outside liveGroups_ has empty members and nextChildren and a null nextParent, so
    // resetting the previous build's live groups resets them all.
    for (GroupRow *group : liveGroups_) {
        group->members.clear();
        group->nextChildren.clear();
        group->nextParent = nullptr;
    }
    for (SectionRow &section : sections_) {
        section.nextChildren.clear();
        section.nextParent = nullptr;
    }
    root_.nextChildren.clear();
    nextShownGroups_.clear();
    for (const auto &row : rows_)
        row->nextParent = nullptr;

    if (layout_ == Layout::Flat) {
        for (const auto &row : rows_) {
            if (search_.empty() || matches(*row))
                root_.nextChildren.push_back(row.get());
        }
        sortChildren(root_.nextChildren);
    } else {
        layOutGroups();
    }
    adopt(root_);
    for (GroupRow *group : nextShownGroups_) {
        sortChildren(group->nextChildren);
        adopt(*group);
    }

    bool moved = root_.nextChildren != root_.children || nextShownGroups_ != shownGroups_;
    for (const SectionRow &section : sections_)
        moved = moved || section.nextChildren != section.children;
    for (const GroupRow *group : nextShownGroups_)
        moved = moved || group->nextChildren != group->children;

    if (!moved) {
        // Same shape and order, so no row in the layout died (dead_ is empty): only values changed.
        const auto changed = [this](const Node &parent) {
            if (parent.children.empty())
                return;
            const QModelIndex p = indexOf(&parent);
            Q_EMIT dataChanged(index(0, 0, p), index(static_cast<int>(parent.children.size()) - 1, ColumnCount - 1, p));
        };
        changed(root_);
        for (const SectionRow &section : sections_) {
            if (section.parent)
                changed(section);
        }
        for (const GroupRow *group : shownGroups_)
            changed(*group);
        return;
    }

    Q_EMIT layoutAboutToBeChanged({}, QAbstractItemModel::NoLayoutChangeHint);
    const QModelIndexList before = persistentIndexList();
    const auto commit = [](Node &node) {
        node.parent = node.nextParent;
        node.row = node.nextRow;
        node.children.swap(node.nextChildren);
    };
    commit(root_);
    for (SectionRow &section : sections_)
        commit(section);
    // Each group is committed once: commit() swaps, so a second one would undo the first.
    for (GroupRow *group : nextShownGroups_)
        commit(*group);
    for (GroupRow *group : shownGroups_) {
        if (group->nextParent)
            continue;
        // Leaving the layout: not swapped, which would park its old children (rows possibly freed
        // below) in nextChildren. A group without members is not in liveGroups_, so nothing would
        // clear them, and its next appearance would lay out freed rows again.
        group->parent = nullptr;
        group->children.clear();
    }
    for (const auto &row : rows_) {
        row->parent = row->nextParent;
        row->row = row->nextRow;
    }
    for (const auto &row : dead_)
        row->parent = nullptr;
    shownGroups_.swap(nextShownGroups_);

    QModelIndexList after;
    after.reserve(before.size());
    for (const QModelIndex &index : before) {
        const auto *node = static_cast<const Node *>(index.internalPointer());
        after.append(node->parent ? createIndex(node->row, index.column(), node) : QModelIndex());
    }
    changePersistentIndexList(before, after);
    Q_EMIT layoutChanged({}, QAbstractItemModel::NoLayoutChangeHint);
    dead_.clear();
    Q_EMIT layoutRebuilt();
}

void ProcessModel::layOutGroups()
{
    loose_.clear();
    liveGroups_.clear();
    for (const auto &row : rows_) {
        GroupRow *group = row->group < groups_.size() ? groups_[row->group].get() : nullptr;
        if (group && group->members.empty())
            liveGroups_.push_back(group);
        (group ? group->members : loose_).push_back(row.get());
    }
    // In id order, as nextShownGroups_ then is: an unchanged layout compares equal to the last.
    std::ranges::sort(liveGroups_, {}, &GroupRow::id);

    const bool filtering = !search_.empty();
    const auto parentFor = [this](Section section) -> Node & {
        return groupByType_ ? static_cast<Node &>(sections_[static_cast<size_t>(section)]) : root_;
    };
    for (GroupRow *group : liveGroups_) {
        Metrics sum;
        bool allStopped = true;
        for (const ProcessRow *member : group->members) {
            sum.cpu += member->metrics.cpu;
            sum.gpu += member->metrics.gpu;
            sum.memory += member->metrics.memory;
            sum.gpuMemory += member->metrics.gpuMemory;
            if (member->metrics.diskKnown) {
                sum.disk += member->metrics.disk;
                sum.diskKnown = true;
            }
            allStopped = allStopped && stopped(member->state);
        }
        sum.gpu = std::min(sum.gpu, 100.0f);
        group->metrics = sum;
        group->pid = group->members.front()->pid;
        group->state = allStopped ? 'T' : 0;
        group->name = !group->fixedName.isEmpty()           ? group->fixedName
                    : group->groupKind == GroupKind::Kernel ? tr("Kernel threads")
                                                            : group->members.front()->name;

        const bool groupMatches = !filtering || search_.matches(group->name);
        // Applications always form a group; services only when they run several processes.
        if (group->groupKind == GroupKind::Service && group->members.size() == 1) {
            ProcessRow *row = group->members.front();
            if (groupMatches || matches(*row))
                parentFor(row->section).nextChildren.push_back(row);
            continue;
        }
        for (ProcessRow *row : group->members) {
            if (groupMatches || matches(*row))
                group->nextChildren.push_back(row);
        }
        if (group->nextChildren.empty())
            continue;
        parentFor(group->section).nextChildren.push_back(group);
        nextShownGroups_.push_back(group);
    }
    for (ProcessRow *row : loose_) {
        if (!filtering || matches(*row))
            parentFor(row->section).nextChildren.push_back(row);
    }

    if (groupByType_) {
        for (SectionRow &section : sections_) {
            if (section.nextChildren.empty())
                continue;
            sortChildren(section.nextChildren);
            adopt(section);
            root_.nextChildren.push_back(&section);
        }
    } else {
        sortChildren(root_.nextChildren);
    }
}

void ProcessModel::adopt(Node &parent)
{
    for (size_t i = 0; i < parent.nextChildren.size(); ++i) {
        parent.nextChildren[i]->nextParent = &parent;
        parent.nextChildren[i]->nextRow = static_cast<int>(i);
    }
}

void ProcessModel::retire(std::unique_ptr<ProcessRow> row)
{
    // A row in the layout may be referenced by indexes until the next layout change; any other
    // goes at once.
    if (row->parent)
        dead_.push_back(std::move(row));
}

void ProcessModel::sortChildren(std::vector<Node *> &children) const
{
    const bool descending = sortOrder_ == Qt::DescendingOrder;
    std::sort(children.begin(), children.end(), [&](const Node *x, const Node *y) {
        const auto *a = static_cast<const Entry *>(x);
        const auto *b = static_cast<const Entry *>(y);
        if (const int c = compare(a, b); c != 0)
            return descending ? c > 0 : c < 0;
        if (const int c = a->name.compare(b->name, Qt::CaseInsensitive); c != 0)
            return c < 0;
        return a->pid < b->pid;
    });
}

int ProcessModel::compare(const Entry *a, const Entry *b) const
{
    const auto order = [](auto x, auto y) { return x < y ? -1 : y < x ? 1 : 0; };
    const Metrics &m = a->metrics;
    const Metrics &n = b->metrics;
    switch (sortColumn_) {
    case Pid:
        return order(a->pid, b->pid);
    case Status:
        return order(inactive(a->state), inactive(b->state));
    case Cpu:
        return order(m.cpu, n.cpu);
    case Memory:
        return order(m.memory, n.memory);
    case Disk:
        return order(m.diskKnown ? m.disk : -1.0, n.diskKnown ? n.disk : -1.0);
    case Gpu:
        return order(m.gpu, n.gpu);
    case GpuMemory:
        return order(m.gpuMemory, n.gpuMemory);
    case User:
    case Description:
    case CommandLine: {
        static const QString none;
        const auto text = [this](const Entry *entry) -> const QString & {
            if (entry->kind != Kind::Process)
                return none;
            const auto &row = *static_cast<const ProcessRow *>(entry);
            return sortColumn_ == User ? userName(row.uid) : sortColumn_ == Description ? description(row) : row.commandLine;
        };
        return text(a).compare(text(b), Qt::CaseInsensitive);
    }
    default:
        return a->name.compare(b->name, Qt::CaseInsensitive);
    }
}

bool ProcessModel::matches(const ProcessRow &row) const
{
    if (search_.matchesPid(row.pid) || search_.matches(row.name) || search_.matches(row.commandLine))
        return true;
    // The flat layout has no group rows, whose names match in the grouped one: it matches their
    // stand-in, the description, and the user.
    return layout_ == Layout::Flat && (search_.matches(description(row)) || search_.matches(userName(row.uid)));
}

QModelIndex ProcessModel::indexOf(const Node *node, int column) const
{
    return node->parent ? createIndex(node->row, column, node) : QModelIndex();
}

const ProcessModel::GroupRow *ProcessModel::groupOf(const ProcessRow &row) const
{
    return row.group < groups_.size() ? groups_[row.group].get() : nullptr;
}

const QString &ProcessModel::userName(uid_t uid) const
{
    static const QString unknown;
    const auto it = users_.find(uid);
    return it != users_.end() ? it->second : unknown;
}

const QString &ProcessModel::description(const ProcessRow &row) const
{
    static const QString none;
    const GroupRow *group = groupOf(row);
    if (!group)
        return none;
    return group->groupKind == GroupKind::Kernel ? kernelThread_ : group->fixedName;
}

const QIcon &ProcessModel::groupIcon(const GroupRow &group) const
{
    if (!group.icon) {
        QIcon icon;
        if (group.groupKind == GroupKind::App) {
            for (const QString &name : {group.iconName, group.iconFallback}) {
                if (name.isEmpty())
                    continue;
                if (name.startsWith(u'/'))
                    icon = QFileInfo::exists(name) ? QIcon(name) : QIcon();
                else
                    icon = QIcon::fromTheme(name);
                if (!icon.isNull())
                    break;
            }
        }
        group.icon = icon.isNull() ? processIcon_ : icon;
    }
    return *group.icon;
}

QModelIndex ProcessModel::index(int row, int column, const QModelIndex &parent) const
{
    if (row < 0 || column < 0 || column >= ColumnCount || (parent.isValid() && parent.column() != 0))
        return {};
    const Node *node = parent.isValid() ? static_cast<const Node *>(parent.internalPointer()) : &root_;
    if (static_cast<size_t>(row) >= node->children.size())
        return {};
    return createIndex(row, column, node->children[static_cast<size_t>(row)]);
}

QModelIndex ProcessModel::parent(const QModelIndex &child) const
{
    if (!child.isValid())
        return {};
    const Node *parent = static_cast<const Node *>(child.internalPointer())->parent;
    return parent && parent != &root_ ? createIndex(parent->row, 0, parent) : QModelIndex();
}

int ProcessModel::rowCount(const QModelIndex &parent) const
{
    if (parent.column() > 0)
        return 0;
    const Node *node = parent.isValid() ? static_cast<const Node *>(parent.internalPointer()) : &root_;
    return static_cast<int>(node->children.size());
}

int ProcessModel::columnCount(const QModelIndex &) const
{
    return ColumnCount;
}

bool ProcessModel::hasChildren(const QModelIndex &parent) const
{
    return rowCount(parent) > 0;
}

QVariant ProcessModel::display(const Entry &entry, int column) const
{
    const bool process = entry.kind == Kind::Process;
    const Metrics &m = entry.metrics;
    switch (column) {
    case Name:
        if (!process) {
            const size_t members = static_cast<const GroupRow &>(entry).members.size();
            if (members > 1)
                return u"%1 (%2)"_s.arg(entry.name).arg(members);
        }
        return entry.name;
    case Pid:
        return process ? QVariant(entry.pid) : QVariant();
    case Status:
        if (stopped(entry.state))
            return tr("Suspended");
        if (entry.state == 'Z')
            return tr("Zombie");
        return layout_ == Layout::Flat ? QVariant(running_) : QVariant(); // as on Windows' Details tab
    case User:
        return process ? QVariant(userName(static_cast<const ProcessRow &>(entry).uid)) : QVariant();
    case Cpu:
        return percent(m.cpu);
    case Memory:
        return bytes(static_cast<double>(m.memory));
    case Disk:
        return m.diskKnown ? rate(m.disk) : u"—"_s;
    case Gpu:
        return totals_.gpu < 0 ? QVariant() : percent(m.gpu);
    case GpuMemory:
        return totals_.gpu < 0 ? QVariant() : bytes(static_cast<double>(m.gpuMemory));
    case Description:
        return process ? QVariant(description(static_cast<const ProcessRow &>(entry))) : QVariant();
    case CommandLine:
        return process ? static_cast<const ProcessRow &>(entry).commandLine : QString();
    }
    return {};
}

const QBrush *ProcessModel::heat(const Entry &entry, int column) const
{
    const Metrics &m = entry.metrics;
    double level = 0;
    switch (column) {
    case Cpu:
        level = std::sqrt(m.cpu / 100.0);
        break;
    case Memory:
        level = totals_.memoryTotal ? std::sqrt(static_cast<double>(m.memory) / static_cast<double>(totals_.memoryTotal)) : 0.0;
        break;
    case Disk:
        if (!m.diskKnown)
            return nullptr;
        level = std::log10(1.0 + m.disk / kMiB) / std::log10(1.0 + 1024.0); // 1 GiB/s is the top
        break;
    case Gpu:
        if (totals_.gpu < 0)
            return nullptr;
        level = std::sqrt(m.gpu / 100.0);
        break;
    case GpuMemory:
        if (totals_.gpu < 0)
            return nullptr;
        level = std::sqrt(static_cast<double>(m.gpuMemory) / (8.0 * kGiB));
        break;
    default:
        return nullptr;
    }
    const long i = std::lround(std::clamp(level, 0.0, 1.0) * (kHeatLevels - 1));
    return &heat_[static_cast<size_t>(i)];
}

QVariant ProcessModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid())
        return {};
    const auto *node = static_cast<const Node *>(index.internalPointer());
    const int column = index.column();

    if (node->kind == Kind::Section) {
        if (column != Name)
            return {};
        if (role == Qt::DisplayRole) {
            const auto section = static_cast<const SectionRow *>(node)->section;
            const QString title = section == Section::Apps       ? tr("Apps")
                                : section == Section::Background ? tr("Background processes")
                                                                 : tr("System processes");
            return u"%1 (%2)"_s.arg(title).arg(node->children.size());
        }
        if (role == Qt::FontRole)
            return bold_;
        return {};
    }

    const auto &entry = *static_cast<const Entry *>(node);
    switch (role) {
    case Qt::DisplayRole:
        return display(entry, column);
    case Qt::DecorationRole:
        if (column != Name)
            return {};
        if (entry.kind == Kind::Group)
            return groupIcon(static_cast<const GroupRow &>(entry));
        if (const GroupRow *group = groupOf(static_cast<const ProcessRow &>(entry)); group && group->groupKind == GroupKind::App)
            return groupIcon(*group);
        return processIcon_;
    case Qt::BackgroundRole:
        if (const QBrush *brush = heat(entry, column))
            return *brush;
        return {};
    case Qt::ForegroundRole:
        return inactive(entry.state) ? QVariant(dimmed_) : QVariant();
    case Qt::TextAlignmentRole:
        return kColumns[column].numeric ? QVariant(Qt::AlignRight | Qt::AlignVCenter) : QVariant();
    case Qt::ToolTipRole: {
        if (column == Disk && !entry.metrics.diskKnown)
            return tr("Not readable without watchpoint-helper");
        if (column != Name)
            return {};
        QString text = entry.name;
        if (entry.kind == Kind::Process) {
            const auto &row = static_cast<const ProcessRow &>(entry);
            text = tr("%1\nPID %2").arg(row.commandLine.isEmpty() ? row.name : row.commandLine.left(1000)).arg(row.pid);
        } else if (entry.state == 0) {
            return {};
        }
        if (stopped(entry.state))
            text += u'\n' + tr("Suspended");
        else if (entry.state == 'Z')
            text += u'\n' + tr("Zombie: exited, not yet collected by its parent");
        return text;
    }
    }
    return {};
}

QVariant ProcessModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation != Qt::Horizontal || section < 0 || section >= ColumnCount)
        return {};
    const ColumnInfo &column = kColumns[section];
    const ColumnInfo::Defaults &defaults = layout_ == Layout::Flat ? column.flat : column.grouped;
    const Qt::SortOrder initialOrder = column.metric ? Qt::DescendingOrder : Qt::AscendingOrder;
    switch (role) {
    case Qt::DisplayRole:
        if (column.total && totals_.*column.total >= 0)
            return headerWithTotal(totals_.*column.total, tr(column.title));
        return tr(column.title);
    case TitleRole:
        return tr(column.title);
    case Qt::TextAlignmentRole:
        return QVariant((column.numeric ? Qt::AlignRight : Qt::AlignLeft) | Qt::AlignBottom);
    case Qt::InitialSortOrderRole:
        return initialOrder;
    case Qt::ToolTipRole:
        if (!column.toolTip)
            return {};
        if (column.needsHelper && !helperActive_)
            return QString(tr(column.toolTip) + u'\n'
                           + tr("Processes of other users, and some of your own such as kwin_wayland, "
                                "need watchpoint-helper installed with its capabilities."));
        return tr(column.toolTip);
    case DefaultWidthRole:
        if (column.widthSample)
            return column.widthSample();
        return column.widthChars ? QVariant(column.widthChars) : QVariant();
    case DefaultHiddenRole:
        return defaults.hidden;
    case DefaultSortRole:
        return defaults.sorted ? QVariant(initialOrder) : QVariant();
    }
    return {};
}

Qt::ItemFlags ProcessModel::flags(const QModelIndex &index) const
{
    // Section headers ("Apps (16)") are labels: they can be current but never selected.
    if (isSection(index))
        return Qt::ItemIsEnabled;
    return QAbstractItemModel::flags(index);
}

void ProcessModel::sort(int column, Qt::SortOrder order)
{
    if (column == sortColumn_ && order == sortOrder_)
        return;
    sortColumn_ = column;
    sortOrder_ = order;
    rebuild();
}

} // namespace wp
