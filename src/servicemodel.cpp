#include "servicemodel.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusVariant>

#include <signal.h>

#include <algorithm>
#include <cerrno>

namespace wp {
namespace {

using namespace Qt::StringLiterals;

const QString kService = u"org.freedesktop.systemd1"_s;
const QString kManagerPath = u"/org/freedesktop/systemd1"_s;
const QString kManager = u"org.freedesktop.systemd1.Manager"_s;

// Polkit may keep a start or stop waiting on the user's password.
constexpr int kControlTimeoutMs = 5 * 60 * 1000;

template<typename F>
void callAsync(QObject *context, const QDBusMessage &message, F &&onReply, int timeout = -1)
{
    auto *watcher = new QDBusPendingCallWatcher(QDBusConnection::systemBus().asyncCall(message, timeout), context);
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, context,
                     [onReply = std::forward<F>(onReply)](QDBusPendingCallWatcher *w) {
                         w->deleteLater();
                         onReply(w->reply());
                     });
}

bool alive(pid_t pid)
{
    return ::kill(pid, 0) == 0 || errno == EPERM;
}

} // namespace

ServiceModel::ServiceModel(QObject *parent) : QAbstractTableModel(parent)
{
    timer_.setInterval(1000);
    connect(&timer_, &QTimer::timeout, this, &ServiceModel::refresh);
}

ServiceModel::~ServiceModel() = default;

void ServiceModel::setActive(bool active)
{
    if (active == active_)
        return;
    active_ = active;
    updateTimer();
    if (active_)
        refresh();
}

void ServiceModel::setInterval(std::chrono::milliseconds interval)
{
    timer_.setInterval(interval);
    updateTimer();
}

void ServiceModel::updateTimer()
{
    if (active_ && timer_.interval() > 0)
        timer_.start();
    else
        timer_.stop();
}

void ServiceModel::refresh()
{
    if (listing_)
        return;
    listing_ = true;
    QDBusMessage message = QDBusMessage::createMethodCall(kService, kManagerPath, kManager, u"ListUnitsByPatterns"_s);
    message << QStringList() << QStringList{u"*.service"_s};
    callAsync(this, message, [this](const QDBusMessage &reply) { onUnits(reply); });
}

void ServiceModel::onUnits(const QDBusMessage &reply)
{
    listing_ = false;
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) {
        if (!failed_)
            qWarning("Cannot list systemd services: %s", qUtf8Printable(reply.errorMessage()));
        failed_ = true;
        return;
    }
    failed_ = false;

    // a(ssssssouso): name, description, load state, active state, sub state, following, unit path,
    // job id, job type, job path.
    static const std::pair<QStringView, State> states[] = {
        {u"active", State::Active},         {u"reloading", State::Reloading},
        {u"activating", State::Activating}, {u"deactivating", State::Deactivating},
        {u"failed", State::Failed},         {u"inactive", State::Inactive},
    };
    // Only the name order survives a changed state or description, unfiltered.
    const bool ordered = sortColumn_ != Name || !filter_.isEmpty();
    bool relayout = false;
    std::vector<std::unique_ptr<Row>> added;
    QString unit, description, load, activeState, subState, following, jobType;
    QDBusObjectPath path, jobPath;
    uint jobId = 0;
    const auto units = reply.arguments().constFirst().value<QDBusArgument>();
    units.beginArray();
    while (!units.atEnd()) {
        units.beginStructure();
        units >> unit >> description >> load >> activeState >> subState >> following >> path >> jobId >> jobType >> jobPath;
        units.endStructure();
        // Units that are only referenced (not-found) or broken are not services one can run.
        if (load != u"loaded")
            continue;
        Row *row = find(unit);
        if (row) {
            row->seen = true;
        } else {
            auto fresh = std::make_unique<Row>();
            fresh->unit = unit;
            fresh->name = unit.endsWith(u".service") ? unit.chopped(8) : unit;
            fresh->path = path.path();
            row = fresh.get();
            added.push_back(std::move(fresh));
        }
        const bool stateChanged = row->activeState != activeState || row->subState != subState;
        if (!stateChanged && row->description == description)
            continue;
        if (stateChanged) {
            row->activeState = activeState;
            row->subState = subState;
            const auto *state = std::find_if(std::begin(states), std::end(states), [&](const auto &s) { return s.first == activeState; });
            row->state = state != std::end(states) ? state->second : State::Other;
            row->pidKnown = false;
        }
        row->description = description;
        if (row->row >= 0)
            Q_EMIT dataChanged(index(row->row, 0), index(row->row, ColumnCount - 1));
        relayout |= ordered;
    }
    units.endArray();

    // Drop the units systemd no longer lists; shown ones stay alive until rebuild() has remapped.
    auto kept = rows_.begin();
    for (std::unique_ptr<Row> &row : rows_) {
        if (std::exchange(row->seen, false))
            *kept++ = std::move(row);
        else if (row->row >= 0)
            dead_.push_back(std::move(row));
    }
    relayout |= kept != rows_.end() || !added.empty();
    rows_.erase(kept, rows_.end());
    if (!added.empty()) {
        std::move(added.begin(), added.end(), std::back_inserter(rows_));
        std::sort(rows_.begin(), rows_.end(), [](const auto &a, const auto &b) { return a->unit < b->unit; });
    }

    for (const std::unique_ptr<Row> &row : rows_) {
        if (row->state == State::Inactive || row->state == State::Failed) {
            if (row->pid != 0) {
                row->pid = 0;
                if (row->row >= 0)
                    Q_EMIT dataChanged(index(row->row, Pid), index(row->row, Pid));
                relayout |= ordered;
            }
            row->pidKnown = true;
        } else if (!row->pidKnown || (row->pid > 0 && !alive(row->pid))) {
            // Restarted between two polls: the main process changed without a visible state change.
            fetchPid(*row);
        }
    }
    if (relayout)
        rebuild();
}

void ServiceModel::fetchPid(Row &row)
{
    row.pidKnown = true; // until the unit changes state again
    ++pendingPids_;
    QDBusMessage message = QDBusMessage::createMethodCall(kService, row.path, u"org.freedesktop.DBus.Properties"_s, u"Get"_s);
    message << u"org.freedesktop.systemd1.Service"_s << u"MainPID"_s;
    callAsync(this, message, [this, unit = row.unit](const QDBusMessage &reply) {
        --pendingPids_;
        if (Row *row = find(unit)) {
            const auto pid = reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty()
                               ? static_cast<pid_t>(reply.arguments().constFirst().value<QDBusVariant>().variant().toUInt())
                               : 0;
            if (pid != row->pid) {
                row->pid = pid;
                if (row->row >= 0)
                    Q_EMIT dataChanged(index(row->row, Pid), index(row->row, Pid));
            }
        }
        // The PID column orders and filters rows: lay them out again once every PID is in.
        if (pendingPids_ == 0 && (sortColumn_ == Pid || filterPid_ >= 0))
            rebuild();
    });
}

ServiceModel::Row *ServiceModel::find(const QString &unit) const
{
    const auto it = std::lower_bound(rows_.begin(), rows_.end(), unit, [](const auto &row, const QString &u) { return row->unit < u; });
    return it != rows_.end() && (*it)->unit == unit ? it->get() : nullptr;
}

void ServiceModel::control(const QModelIndex &index, Action action)
{
    if (!index.isValid())
        return;
    const QString unit = static_cast<const Row *>(index.internalPointer())->unit;
    const QString method = action == Action::Start ? u"StartUnit"_s : action == Action::Stop ? u"StopUnit"_s : u"RestartUnit"_s;
    QDBusMessage message = QDBusMessage::createMethodCall(kService, kManagerPath, kManager, method);
    message << unit << u"replace"_s;
    message.setInteractiveAuthorizationAllowed(true);
    callAsync(
        this, message,
        [this, unit](const QDBusMessage &reply) {
            if (reply.type() == QDBusMessage::ErrorMessage)
                Q_EMIT controlFailed(unit, reply.errorMessage());
            refresh(); // the job is queued: its state shows from now on
        },
        kControlTimeoutMs);
}

void ServiceModel::setFilter(const QString &text)
{
    const QString filter = text.trimmed();
    if (filter == filter_)
        return;
    filter_ = filter;
    bool ok = false;
    const int pid = filter_.toInt(&ok);
    filterPid_ = ok && pid > 0 ? pid : -1;
    rebuild();
}

bool ServiceModel::matches(const Row &row) const
{
    return filter_.isEmpty() || (filterPid_ > 0 && row.pid == filterPid_) || row.name.contains(filter_, Qt::CaseInsensitive)
        || row.description.contains(filter_, Qt::CaseInsensitive);
}

int ServiceModel::compare(const Row &a, const Row &b) const
{
    const auto order = [](auto x, auto y) { return x < y ? -1 : y < x ? 1 : 0; };
    switch (sortColumn_) {
    case Name:
        return a.name.compare(b.name, Qt::CaseInsensitive);
    case Pid:
        return order(a.pid, b.pid);
    case Description:
        return a.description.compare(b.description, Qt::CaseInsensitive);
    case Status:
        return order(a.state, b.state);
    }
    return 0;
}

void ServiceModel::rebuild()
{
    std::vector<Row *> next;
    next.reserve(rows_.size());
    for (const std::unique_ptr<Row> &row : rows_) {
        if (matches(*row))
            next.push_back(row.get());
    }
    const bool descending = sortOrder_ == Qt::DescendingOrder;
    std::sort(next.begin(), next.end(), [&](const Row *a, const Row *b) {
        if (const int c = compare(*a, *b); c != 0)
            return descending ? c > 0 : c < 0;
        return a->name.compare(b->name, Qt::CaseInsensitive) < 0;
    });

    if (next == shown_)
        return; // dead_ is empty: any row it held was shown

    Q_EMIT layoutAboutToBeChanged({}, QAbstractItemModel::NoLayoutChangeHint);
    const QModelIndexList before = persistentIndexList();
    for (Row *row : shown_)
        row->row = -1;
    for (size_t i = 0; i < next.size(); ++i)
        next[i]->row = static_cast<int>(i);
    shown_ = std::move(next);
    QModelIndexList after;
    after.reserve(before.size());
    for (const QModelIndex &index : before) {
        auto *row = static_cast<Row *>(index.internalPointer());
        after << (row->row >= 0 ? createIndex(row->row, index.column(), row) : QModelIndex());
    }
    changePersistentIndexList(before, after);
    Q_EMIT layoutChanged({}, QAbstractItemModel::NoLayoutChangeHint);
    dead_.clear();
}

bool ServiceModel::isRunning(const QModelIndex &index) const
{
    if (!index.isValid())
        return false;
    const State state = static_cast<const Row *>(index.internalPointer())->state;
    return state == State::Active || state == State::Reloading || state == State::Activating;
}

QString ServiceModel::status(const Row &row) const
{
    switch (row.state) {
    case State::Active:
        return row.subState == u"running" ? tr("Running") : tr("Active");
    case State::Reloading:
        return tr("Reloading");
    case State::Activating:
        return tr("Starting");
    case State::Deactivating:
        return tr("Stopping");
    case State::Failed:
        return tr("Failed");
    case State::Inactive:
        return tr("Stopped");
    case State::Other:
        break;
    }
    return row.activeState;
}

QModelIndex ServiceModel::index(int row, int column, const QModelIndex &parent) const
{
    if (parent.isValid() || row < 0 || static_cast<size_t>(row) >= shown_.size() || column < 0 || column >= ColumnCount)
        return {};
    return createIndex(row, column, shown_[static_cast<size_t>(row)]);
}

int ServiceModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(shown_.size());
}

int ServiceModel::columnCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : ColumnCount;
}

QVariant ServiceModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid())
        return {};
    const auto &row = *static_cast<const Row *>(index.internalPointer());
    switch (role) {
    case Qt::DisplayRole:
        switch (index.column()) {
        case Name:
            return row.name;
        case Pid:
            return row.pid > 0 ? QVariant(row.pid) : QVariant();
        case Description:
            return row.description;
        case Status:
            return status(row);
        }
        return {};
    case Qt::TextAlignmentRole:
        return index.column() == Pid ? QVariant(Qt::AlignRight | Qt::AlignVCenter) : QVariant();
    case Qt::ToolTipRole:
        if (index.column() == Status)
            return u"%1 (%2)"_s.arg(row.activeState, row.subState);
        if (index.column() == Name)
            return row.unit;
        return {};
    }
    return {};
}

QVariant ServiceModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation != Qt::Horizontal)
        return {};
    switch (role) {
    case Qt::DisplayRole:
        switch (section) {
        case Name:
            return tr("Name");
        case Pid:
            return tr("PID");
        case Description:
            return tr("Description");
        case Status:
            return tr("Status");
        }
        return {};
    case Qt::TextAlignmentRole:
        return QVariant((section == Pid ? Qt::AlignRight : Qt::AlignLeft) | Qt::AlignBottom);
    case Qt::ToolTipRole:
        return section == Pid ? tr("Main process of the service") : QVariant();
    }
    return {};
}

void ServiceModel::sort(int column, Qt::SortOrder order)
{
    if (column == sortColumn_ && order == sortOrder_)
        return;
    sortColumn_ = column;
    sortOrder_ = order;
    rebuild();
}

} // namespace wp
