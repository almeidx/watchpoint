#include "mainwindow.h"

#include "headerroles.h"
#include "headerview.h"
#include "itemdelegate.h"
#include "performanceview.h"
#include "processview.h"
#include "procfs.h"

#include <QAction>
#include <QActionGroup>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QFileInfo>
#include <QHeaderView>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QSettings>
#include <QShortcut>
#include <QStandardPaths>
#include <QTabWidget>
#include <QToolBar>
#include <QToolButton>
#include <QTreeView>
#include <QUrl>
#include <QWindow>

#include <fcntl.h>
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <string_view>

namespace wp {
namespace {

using namespace Qt::StringLiterals;

// Bumped when the columns or their defaults change, so that an older saved header layout is not
// restored.
constexpr int kHeaderVersion = 3;

constexpr int kDefaultIntervalMs = 1000;

enum class Delivery { Sent, Gone, Denied };

// Signals exactly the process the user saw: the pidfd pins a process, and checking the start time
// after opening it rules out a recycled pid.
Delivery signalProcess(int procDir, const ProcessModel::Target &target, int signal)
{
    procfs::Fd pidfd(static_cast<int>(::syscall(SYS_pidfd_open, target.pid, 0)));
    if (!pidfd)
        return Delivery::Gone;
    char text[1024];
    procfs::Stat stat;
    if (!procfs::readStat(procDir, target.pid, text, sizeof text, stat) || stat.startTime != target.startTime)
        return Delivery::Gone;
    if (::syscall(SYS_pidfd_send_signal, pidfd.get(), signal, nullptr, 0) == 0)
        return Delivery::Sent;
    return errno == EPERM ? Delivery::Denied : Delivery::Gone;
}

QString signalName(int signal)
{
    switch (signal) {
    case SIGKILL:
        return u"KILL"_s;
    case SIGSTOP:
        return u"STOP"_s;
    case SIGCONT:
        return u"CONT"_s;
    default:
        return u"TERM"_s;
    }
}

bool allStopped(const std::vector<ProcessModel::Target> &targets)
{
    return !targets.empty() && std::ranges::all_of(targets, &ProcessModel::Target::stopped);
}

} // namespace

MainWindow::MainWindow()
    : servicesModel_(new ServiceModel(this))
    , appsView_(new ProcessView(ProcessModel::Layout::Grouped, this))
    , processesView_(new ProcessView(ProcessModel::Layout::Flat, this))
    , servicesView_(new QTreeView(this))
    , performance_(new PerformanceView(this))
    , tabs_(new QTabWidget(this))
    , search_(new QLineEdit(this))
{
    createActions();
    createToolBar();
    servicesView_->setModel(servicesModel_);
    servicesView_->setRootIsDecorated(false);
    setUpView(appsView_);
    setUpView(processesView_);
    setUpView(servicesView_);
    tabs_->setDocumentMode(true);
    tabs_->addTab(appsView_, tr("Apps"));
    tabs_->addTab(processesView_, tr("Processes"));
    tabs_->addTab(performance_, tr("Performance"));
    tabs_->addTab(servicesView_, tr("Services"));
    setCentralWidget(tabs_);
    restoreSettings();

    servicesModel_->setInterval(interval());
    performance_->setInterval(interval());
    // Started with the interval rather than given it afterwards, which would wake its thread.
    sampler_ = std::make_unique<Sampler>(interval(), sampleOptions(),
                                         [this] { QMetaObject::invokeMethod(this, &MainWindow::onSnapshot, Qt::QueuedConnection); });

    connect(speed_, &QActionGroup::triggered, this, &MainWindow::applyInterval);
    connect(kernelThreads_, &QAction::toggled, this, [this] { sampler_->setOptions(sampleOptions()); });
    connect(groupByType_, &QAction::toggled, appsView_, &ProcessView::setGroupByType);
    for (ProcessView *view : {appsView_, processesView_})
        connect(search_, &QLineEdit::textChanged, view->processModel(), &ProcessModel::setFilter);
    connect(search_, &QLineEdit::textChanged, servicesModel_, &ServiceModel::setFilter);
    connect(servicesModel_, &ServiceModel::controlFailed, this, [this](const QString &unit, const QString &message) {
        QMessageBox::warning(this, tr("Service"), tr("Could not control %1:\n%2").arg(unit, message));
    });
    connect(tabs_, &QTabWidget::currentChanged, this, &MainWindow::onTabChanged);
    onTabChanged();
}

MainWindow::~MainWindow() = default;

void MainWindow::createActions()
{
    endTask_ = new QAction(QIcon::fromTheme(u"process-stop"_s), tr("End task"), this);
    endTask_->setShortcut(QKeySequence::Delete);
    endTask_->setToolTip(tr("Ask the selected app or process to quit"));
    connect(endTask_, &QAction::triggered, this, [this] { sendSignal(SIGTERM); });

    kill_ = new QAction(tr("Kill"), this);
    kill_->setShortcut(Qt::SHIFT | Qt::Key_Delete);
    connect(kill_, &QAction::triggered, this, [this] { sendSignal(SIGKILL); });

    suspend_ = new QAction(tr("Suspend"), this);
    connect(suspend_, &QAction::triggered, this, &MainWindow::toggleSuspend);

    openLocation_ = new QAction(QIcon::fromTheme(u"document-open-folder"_s), tr("Open file location"), this);
    connect(openLocation_, &QAction::triggered, this, &MainWindow::openFileLocation);

    startService_ = new QAction(QIcon::fromTheme(u"media-playback-start"_s), tr("Start"), this);
    connect(startService_, &QAction::triggered, this, [this] { controlService(ServiceModel::Action::Start); });
    stopService_ = new QAction(QIcon::fromTheme(u"media-playback-stop"_s), tr("Stop"), this);
    connect(stopService_, &QAction::triggered, this, [this] { controlService(ServiceModel::Action::Stop); });
    restartService_ = new QAction(QIcon::fromTheme(u"view-refresh"_s), tr("Restart"), this);
    connect(restartService_, &QAction::triggered, this, [this] { controlService(ServiceModel::Action::Restart); });

    refresh_ = new QAction(QIcon::fromTheme(u"view-refresh"_s), tr("Refresh now"), this);
    refresh_->setShortcut(QKeySequence::Refresh);
    connect(refresh_, &QAction::triggered, this, [this] {
        if (onServices())
            servicesModel_->refresh();
        else
            sampler_->refreshNow();
    });

    groupByType_ = new QAction(tr("Group by type"), this);
    groupByType_->setCheckable(true);
    kernelThreads_ = new QAction(tr("Show kernel threads"), this);
    kernelThreads_->setCheckable(true);

    speed_ = new QActionGroup(this);
    const std::pair<QString, int> speeds[] = {
        {tr("High (0.5 s)"), 500}, {tr("Normal (1 s)"), kDefaultIntervalMs}, {tr("Low (4 s)"), 4000}, {tr("Paused"), 0}};
    for (const auto &[label, ms] : speeds) {
        QAction *action = speed_->addAction(label);
        action->setCheckable(true);
        action->setData(ms);
    }

    // Window-wide shortcuts (the menus that hold these actions are not always open).
    addActions({endTask_, kill_, refresh_});
    new QShortcut(QKeySequence::Find, this, [this] {
        search_->setFocus(Qt::ShortcutFocusReason);
        search_->selectAll();
    });
    new QShortcut(QKeySequence(Qt::Key_Escape), search_, search_, &QLineEdit::clear, Qt::WidgetShortcut);
}

void MainWindow::createToolBar()
{
    QToolBar *toolbar = addToolBar(tr("Main Toolbar"));
    toolbar->setObjectName(u"mainToolBar"_s);
    toolbar->setMovable(false);
    toolbar->setFloatable(false);
    toolbar->setContextMenuPolicy(Qt::PreventContextMenu);
    toolbar->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);

    search_->setClearButtonEnabled(true);
    search_->addAction(QIcon::fromTheme(u"search"_s), QLineEdit::LeadingPosition);
    search_->setMinimumWidth(search_->fontMetrics().averageCharWidth() * 42);
    toolbar->addWidget(search_);

    auto *spacer = new QWidget(toolbar);
    spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    toolbar->addWidget(spacer);
    toolbar->addAction(endTask_);

    auto *menu = new QMenu(this);
    menu->addMenu(tr("Update speed"))->addActions(speed_->actions());
    menu->addAction(refresh_);
    menu->addSeparator();
    menu->addAction(groupByType_);
    menu->addAction(kernelThreads_);
    QMenu *columns = menu->addMenu(tr("Columns"));
    columns_ = columns->menuAction();
    connect(columns, &QMenu::aboutToShow, this, [this, columns] { populateColumnMenu(columns); });
    menu->addSeparator();
    menu->addAction(QIcon::fromTheme(u"help-about"_s), tr("About Watchpoint"), this, &MainWindow::showAbout);
    QAction *quit = menu->addAction(QIcon::fromTheme(u"application-exit"_s), tr("Quit"), QKeySequence::Quit, this, &QWidget::close);
    addAction(quit);

    auto *menuButton = new QToolButton(toolbar);
    menuButton->setIcon(QIcon::fromTheme(u"application-menu"_s));
    menuButton->setToolTip(tr("Menu"));
    menuButton->setPopupMode(QToolButton::InstantPopup);
    menuButton->setMenu(menu);
    toolbar->addWidget(menuButton);
}

void MainWindow::setUpView(QTreeView *view)
{
    view->setHeader(new HeaderView(view));
    view->setItemDelegate(new ItemDelegate(view));
    view->setCurrentIndex(QModelIndex()); // no row is current until the user picks one
    view->setUniformRowHeights(true);
    view->setAnimated(false);
    view->setAllColumnsShowFocus(true);
    view->setSelectionBehavior(QAbstractItemView::SelectRows);
    view->setSelectionMode(QAbstractItemView::SingleSelection);
    view->setFrameShape(QFrame::NoFrame);
    view->setContextMenuPolicy(Qt::CustomContextMenu);
    QHeaderView *header = view->header();
    header->setSectionsMovable(true);
    header->setStretchLastSection(false);
    header->setContextMenuPolicy(Qt::CustomContextMenu);

    connect(view->selectionModel(), &QItemSelectionModel::selectionChanged, this, &MainWindow::updateActions);
    connect(view, &QTreeView::customContextMenuRequested, this, &MainWindow::showContextMenu);
    connect(header, &QHeaderView::customContextMenuRequested, this, [this, header](const QPoint &pos) {
        QMenu menu(this);
        populateColumnMenu(&menu);
        menu.exec(header->mapToGlobal(pos));
    });
}

void MainWindow::restoreSettings()
{
    const QSettings settings;
    if (!restoreGeometry(settings.value("geometry").toByteArray()))
        resize(1000, 680);

    const bool layoutsCurrent = settings.value("headerVersion").toInt() == kHeaderVersion;
    const auto restoreHeader = [&](QTreeView *view, QAnyStringView key, int stretchColumn) {
        auto *header = static_cast<HeaderView *>(view->header());
        if (!layoutsCurrent || !header->restoreState(settings.value(key).toByteArray()))
            header->applyDefaults();
        header->setSectionResizeMode(stretchColumn, QHeaderView::Stretch);
        view->setSortingEnabled(true); // applies the header's sort indicator to the model
    };
    restoreHeader(appsView_, "header", ProcessModel::Name);
    restoreHeader(processesView_, "processesHeader", ProcessModel::Name);
    restoreHeader(servicesView_, "servicesHeader", ServiceModel::Description);
    for (ProcessView *view : {appsView_, processesView_}) {
        for (int column = 0; column < ProcessModel::ColumnCount; ++column) {
            if (!view->processModel()->hasColumn(column))
                view->setColumnHidden(column, true);
        }
    }

    const bool grouped = settings.value("groupByType", true).toBool();
    groupByType_->setChecked(grouped);
    appsView_->setGroupByType(grouped);
    kernelThreads_->setChecked(settings.value("kernelThreads", false).toBool());

    const QList<QAction *> speeds = speed_->actions();
    const auto speed = [&](int ms) { return std::ranges::find(speeds, ms, [](const QAction *action) { return action->data().toInt(); }); };
    auto checked = speed(settings.value("interval", kDefaultIntervalMs).toInt());
    if (checked == speeds.end())
        checked = speed(kDefaultIntervalMs);
    (*checked)->setChecked(true);
    tabs_->setCurrentIndex(settings.value("tab", 0).toInt());
}

void MainWindow::saveSettings() const
{
    QSettings settings;
    settings.setValue("geometry", saveGeometry());
    settings.setValue("headerVersion", kHeaderVersion);
    settings.setValue("header", appsView_->header()->saveState());
    settings.setValue("processesHeader", processesView_->header()->saveState());
    settings.setValue("servicesHeader", servicesView_->header()->saveState());
    settings.setValue("tab", tabs_->currentIndex());
    settings.setValue("groupByType", groupByType_->isChecked());
    settings.setValue("kernelThreads", kernelThreads_->isChecked());
    settings.setValue("interval", speed_->checkedAction()->data());
}

std::chrono::milliseconds MainWindow::interval() const
{
    return std::chrono::milliseconds(speed_->checkedAction()->data().toInt());
}

void MainWindow::applyInterval()
{
    const std::chrono::milliseconds interval = this->interval();
    sampler_->setInterval(interval);
    servicesModel_->setInterval(interval);
    performance_->setInterval(interval);
}

SampleOptions MainWindow::sampleOptions() const
{
    // GPU figures cost NVML (~20 MiB with libcuda) and fdinfo scans: only while shown, in a column
    // of either process tab (since NVML takes a while to load, switching between them should not
    // reload it) or on the Performance tab.
    const bool gpuMemory = columnShown(ProcessModel::GpuMemory);
    return {.kernelThreads = kernelThreads_->isChecked(),
            .gpu = gpuMemory || columnShown(ProcessModel::Gpu) || onPerformance(),
            .gpuMemory = gpuMemory,
            .cpuFrequency = onPerformance()};
}

void MainWindow::onSnapshot()
{
    std::unique_ptr<Snapshot> snapshot = sampler_->take();
    if (!snapshot)
        return;
    for (ProcessView *view : {appsView_, processesView_})
        view->processModel()->apply(*snapshot);
    performance_->apply(*snapshot);
    sampler_->recycle(std::move(snapshot));
    updateActions();
}

void MainWindow::onTabChanged()
{
    const QTreeView *view = currentView();
    // Only the shown tab's model keeps its layout (order, filter) up to date.
    for (ProcessView *processes : {appsView_, processesView_})
        processes->processModel()->setActive(view == processes);
    groupByType_->setEnabled(view == appsView_);
    columns_->setEnabled(view != nullptr);
    search_->setEnabled(view != nullptr);
    search_->setPlaceholderText(!view                   ? QString()
                                : view == servicesView_ ? tr("Search by name, PID or description")
                                                        : tr("Search by name, PID or command line"));
    sampler_->setOptions(sampleOptions());
    updateActivity();
    updateActions();
}

QTreeView *MainWindow::currentView() const
{
    return qobject_cast<QTreeView *>(tabs_->currentWidget());
}

ProcessModel *MainWindow::currentModel() const
{
    const QTreeView *view = currentView();
    return view == appsView_ ? appsView_->processModel() : view == processesView_ ? processesView_->processModel() : nullptr;
}

bool MainWindow::onServices() const
{
    return currentView() == servicesView_;
}

bool MainWindow::onPerformance() const
{
    return tabs_->currentWidget() == performance_;
}

bool MainWindow::columnShown(int column) const
{
    return !appsView_->isColumnHidden(column) || !processesView_->isColumnHidden(column);
}

std::vector<ProcessModel::Target> MainWindow::selectedTargets() const
{
    const ProcessModel *model = currentModel();
    if (!model)
        return {};
    const QModelIndexList rows = currentView()->selectionModel()->selectedRows();
    return rows.isEmpty() ? std::vector<ProcessModel::Target>() : model->targets(rows.front());
}

void MainWindow::updateActions()
{
    const std::vector<ProcessModel::Target> targets = selectedTargets();
    for (QAction *action : {endTask_, kill_, suspend_, openLocation_})
        action->setEnabled(!targets.empty());
    suspend_->setText(allStopped(targets) ? tr("Resume") : tr("Suspend"));

    // Service actions only show in the Services tab's context menu.
    QModelIndex service;
    if (onServices()) {
        const QModelIndexList rows = servicesView_->selectionModel()->selectedRows();
        service = rows.isEmpty() ? QModelIndex() : rows.front();
    }
    const bool running = servicesModel_->isRunning(service);
    startService_->setEnabled(service.isValid() && !running);
    stopService_->setEnabled(running);
    restartService_->setEnabled(service.isValid());
}

void MainWindow::controlService(ServiceModel::Action action)
{
    const QModelIndexList rows = servicesView_->selectionModel()->selectedRows();
    if (!rows.isEmpty())
        servicesModel_->control(rows.front(), action);
}

void MainWindow::sendSignal(int signal)
{
    const procfs::Fd proc(procfs::openDir(AT_FDCWD, "/proc"));
    QStringList denied;
    for (const ProcessModel::Target &target : selectedTargets()) {
        if (signalProcess(proc.get(), target, signal) == Delivery::Denied)
            denied << QString::number(target.pid);
    }
    if (!denied.isEmpty()) {
        // Not ours: let polkit ask for authentication.
        const QString pkexec = QStandardPaths::findExecutable(u"pkexec"_s);
        const QString kill = QStandardPaths::findExecutable(u"kill"_s);
        if (pkexec.isEmpty() || kill.isEmpty())
            QMessageBox::warning(this, tr("Permission denied"), tr("You are not allowed to signal these processes."));
        else
            QProcess::startDetached(pkexec, QStringList{kill, u"-s"_s, signalName(signal), u"--"_s} + denied);
    }
    sampler_->refreshNow();
}

void MainWindow::toggleSuspend()
{
    sendSignal(allStopped(selectedTargets()) ? SIGCONT : SIGSTOP);
}

void MainWindow::openFileLocation()
{
    const std::vector<ProcessModel::Target> targets = selectedTargets();
    if (targets.empty())
        return;
    const procfs::Fd proc(procfs::openDir(AT_FDCWD, "/proc"));
    char buf[PATH_MAX];
    const std::string_view path = procfs::exePath(proc.get(), targets.front().pid, buf);
    if (path.empty()) {
        QMessageBox::information(this, tr("Open file location"), tr("The location of this program is not accessible."));
        return;
    }
    const QString file = QString::fromLocal8Bit(path.data(), static_cast<qsizetype>(path.size()));
    QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(file).absolutePath()));
}

void MainWindow::showAbout()
{
    const QString url = u"https://github.com/almeidx/watchpoint"_s;
    QMessageBox::about(this, tr("About Watchpoint"),
                       tr("<h3>Watchpoint</h3><p>Version %1</p>").arg(QCoreApplication::applicationVersion())
                           + u"<p><a href=\"%1\">%1</a></p>"_s.arg(url));
}

void MainWindow::showContextMenu(const QPoint &pos)
{
    QTreeView *view = currentView();
    const QModelIndex index = view->indexAt(pos);
    const ProcessModel *model = currentModel();
    if (!index.isValid() || (model && model->isSection(index)))
        return;
    updateActions();
    QMenu menu(this);
    if (model) {
        menu.addActions({endTask_, kill_, suspend_});
        menu.addSeparator();
        menu.addAction(openLocation_);
    } else {
        menu.addActions({startService_, stopService_, restartService_});
    }
    menu.exec(view->viewport()->mapToGlobal(pos));
}

void MainWindow::populateColumnMenu(QMenu *menu)
{
    menu->clear();
    QTreeView *view = currentView();
    if (!view)
        return;
    const ProcessModel *processes = currentModel();
    const QAbstractItemModel *model = view->model();
    for (int column = 1; column < model->columnCount(); ++column) { // the name column always shows
        if (processes && !processes->hasColumn(column))
            continue;
        QAction *action = menu->addAction(model->headerData(column, Qt::Horizontal, TitleRole).toString());
        action->setCheckable(true);
        action->setChecked(!view->isColumnHidden(column));
        connect(action, &QAction::toggled, this, [this, view, column](bool on) { setColumnVisible(view, column, on); });
    }
}

void MainWindow::setColumnVisible(QTreeView *view, int column, bool visible)
{
    view->setColumnHidden(column, !visible);
    if (view != servicesView_)
        sampler_->setOptions(sampleOptions());
}

void MainWindow::updateActivity()
{
    if (!sampler_)
        return;
    const QWindow *window = windowHandle();
    const bool visible = isVisible() && !isMinimized() && (!window || window->isExposed());
    // The Services tab shows no process figures: sampling them would be wasted.
    sampler_->setVisible(visible && !onServices());
    servicesModel_->setActive(visible && onServices());
    performance_->setActive(visible && onPerformance());
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    saveSettings();
    QMainWindow::closeEvent(event);
}

void MainWindow::changeEvent(QEvent *event)
{
    if (event->type() == QEvent::WindowStateChange)
        updateActivity();
    QMainWindow::changeEvent(event);
}

void MainWindow::showEvent(QShowEvent *event)
{
    QMainWindow::showEvent(event);
    if (!watchingWindow_ && windowHandle()) {
        windowHandle()->installEventFilter(this);
        watchingWindow_ = true;
    }
    updateActivity();
}

void MainWindow::hideEvent(QHideEvent *event)
{
    QMainWindow::hideEvent(event);
    updateActivity();
}

bool MainWindow::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() == QEvent::Expose && watched == windowHandle())
        updateActivity();
    return QMainWindow::eventFilter(watched, event);
}

} // namespace wp
