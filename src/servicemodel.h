#pragma once

// Model of the Services tab: the system's systemd services, like the Services tab of Windows' Task
// Manager. Units come from systemd over D-Bus (ListUnitsByPatterns), polled only while the tab is
// shown; a service's main PID costs one property read, made only when it can have changed.

#include <QAbstractTableModel>
#include <QString>
#include <QTimer>

#include <sys/types.h>

#include <chrono>
#include <memory>
#include <vector>

class QDBusMessage;

namespace wp {

class ServiceModel final : public QAbstractTableModel {
    Q_OBJECT

public:
    enum Column { Name, Pid, Description, Status, ColumnCount };
    enum class Action : uint8_t { Start, Stop, Restart };

    explicit ServiceModel(QObject *parent = nullptr);
    ~ServiceModel() override;

    // Polls while active (the tab is shown and the window visible); activation refreshes at once.
    void setActive(bool active);
    void setInterval(std::chrono::milliseconds interval); // zero pauses
    void refresh();
    void setFilter(const QString &text);

    // Whether the service is up or starting.
    bool isRunning(const QModelIndex &index) const;
    // Asks systemd to start, stop or restart the row's unit; polkit asks for authentication if needed.
    void control(const QModelIndex &index, Action action);

    QModelIndex index(int row, int column, const QModelIndex &parent = {}) const override;
    int rowCount(const QModelIndex &parent = {}) const override;
    int columnCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role) const override;
    void sort(int column, Qt::SortOrder order) override;

Q_SIGNALS:
    void controlFailed(const QString &unit, const QString &message);

private:
    // Sort order of the Status column.
    enum class State : uint8_t { Active, Reloading, Activating, Deactivating, Failed, Inactive, Other };

    struct Row {
        QString unit;
        QString name; // unit without ".service"
        QString description;
        QString path; // D-Bus object path
        QString activeState;
        QString subState;
        State state = State::Other;
        pid_t pid = 0;
        bool pidKnown = false; // read (or being read) since the unit last changed state
        bool seen = false;     // in the reply being merged
        int row = -1; // in shown_, or -1
    };

    void onUnits(const QDBusMessage &reply);
    void fetchPid(Row &row);
    void rebuild();
    Row *find(const QString &unit) const;
    bool matches(const Row &row) const;
    int compare(const Row &a, const Row &b) const;
    QString status(const Row &row) const;
    void updateTimer();

    std::vector<std::unique_ptr<Row>> rows_; // ascending unit name
    std::vector<std::unique_ptr<Row>> dead_; // left systemd's list while shown
    std::vector<Row *> shown_;
    QTimer timer_;
    bool active_ = false;
    bool listing_ = false; // a ListUnitsByPatterns call is in flight
    bool failed_ = false;  // systemd is unreachable (warned once)
    int pendingPids_ = 0;
    QString filter_;
    pid_t filterPid_ = -1;
    int sortColumn_ = Name;
    Qt::SortOrder sortOrder_ = Qt::AscendingOrder;
};

} // namespace wp
