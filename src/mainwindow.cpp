#include "mainwindow.h"

#include "headerview.h"
#include "itemdelegate.h"
#include "procfs.h"

#include <QAction>
#include <QActionGroup>
#include <QCloseEvent>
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
#include <string>

namespace wp {
namespace {

using namespace Qt::StringLiterals;

// Bumped when the columns or their defaults change, so that an older saved header layout is not
// restored.
constexpr int kHeaderVersion = 3;

enum class Delivery { Sent, Gone, Denied };

// Signals exactly the process the user saw: the pidfd pins a process, and checking the start time
// after opening it rules out a recycled pid.
Delivery signalProcess(const ProcessModel::Target &target, int signal)
{
    procfs::Fd pidfd(static_cast<int>(::syscall(SYS_pidfd_open, target.pid, 0)));
    if (!pidfd)
        return Delivery::Gone;
    const std::string path = "/proc/" + std::to_string(target.pid) + "/stat";
    char text[1024];
    const ssize_t n = procfs::readFile(AT_FDCWD, path.c_str(), text, sizeof text);
    procfs::Stat stat;
    if (n <= 0 || !procfs::parseStat(std::string_view(text, static_cast<size_t>(n)), stat) || stat.startTime != target.startTime)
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

} // namespace

MainWindow::MainWindow()
    : appsModel_(new ProcessModel(ProcessModel::Layout::Grouped, this))
    , processesModel_(new ProcessModel(ProcessModel::Layout::Flat, this))
    , servicesModel_(new ServiceModel(this))
    , appsView_(new QTreeView(this))
    , processesView_(new QTreeView(this))
    , servicesView_(new QTreeView(this))
    , tabs_(new QTabWidget(this))
    , search_(new QLineEdit(this))
{
    createActions();
    createToolBar();
    setUpView(appsView_, appsModel_);
    setUpView(processesView_, processesModel_);
    setUpView(servicesView_, servicesModel_);
    appsModel_->setPalette(appsView_->palette(), appsView_->font());
    processesModel_->setPalette(processesView_->palette(), processesView_->font());
    processesView_->setRootIsDecorated(false);
    servicesView_->setRootIsDecorated(false);
    tabs_->setDocumentMode(true);
    tabs_->addTab(appsView_, tr("Apps"));
    tabs_->addTab(processesView_, tr("Processes"));
    tabs_->addTab(servicesView_, tr("Services"));
    setCentralWidget(tabs_);
    restoreSettings();
    servicesModel_->setInterval(std::chrono::milliseconds(speed_->checkedAction()->data().toInt()));

    const bool gpuMemory = columnShown(ProcessModel::GpuMemory);
    const Sampler::Settings settings{std::chrono::milliseconds(speed_->checkedAction()->data().toInt()), kernelThreads_->isChecked(),
                                     gpuMemory || columnShown(ProcessModel::Gpu), gpuMemory};
    sampler_ = std::make_unique<Sampler>(settings,
                                         [this] { QMetaObject::invokeMethod(this, &MainWindow::onSnapshot, Qt::QueuedConnection); });

    connect(speed_, &QActionGroup::triggered, this, [this](QAction *action) {
        const std::chrono::milliseconds interval(action->data().toInt());
        sampler_->setInterval(interval);
        servicesModel_->setInterval(interval);
    });
    connect(kernelThreads_, &QAction::toggled, this, [this](bool on) { sampler_->setKernelThreads(on); });
    connect(groupByType_, &QAction::toggled, this, [this](bool on) {
        appsView_->setRootIsDecorated(!on);
        appsModel_->setGroupByType(on);
    });
    for (ProcessModel *model : {appsModel_, processesModel_})
        connect(search_, &QLineEdit::textChanged, model, &ProcessModel::setFilter);
    connect(search_, &QLineEdit::textChanged, servicesModel_, &ServiceModel::setFilter);
    connect(servicesModel_, &ServiceModel::controlFailed, this, [this](const QString &unit, const QString &message) {
        QMessageBox::warning(this, tr("Service"), tr("Could not control %1:\n%2").arg(unit, message));
    });
    connect(appsModel_, &ProcessModel::layoutRebuilt, this, &MainWindow::restoreExpansion);
    connect(appsView_, &QTreeView::expanded, this, [this](const QModelIndex &index) {
        if (const uint32_t id = appsModel_->groupId(index); id && !restoringExpansion_)
            expandedGroups_.insert(id);
    });
    connect(appsView_, &QTreeView::collapsed, this, [this](const QModelIndex &index) {
        if (appsModel_->isSection(index)) {
            appsView_->expand(index); // sections stay open, as in Windows
            return;
        }
        if (const uint32_t id = appsModel_->groupId(index); id && !restoringExpansion_)
            expandedGroups_.remove(id);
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
        {tr("High (0.5 s)"), 500}, {tr("Normal (1 s)"), 1000}, {tr("Low (4 s)"), 4000}, {tr("Paused"), 0}};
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
    connect(columns, &QMenu::aboutToShow, this, [this, columns] { populateColumnMenu(columns); });
    menu->addSeparator();
    QAction *quit = menu->addAction(QIcon::fromTheme(u"application-exit"_s), tr("Quit"), QKeySequence::Quit, this, &QWidget::close);
    addAction(quit);

    auto *menuButton = new QToolButton(toolbar);
    menuButton->setIcon(QIcon::fromTheme(u"application-menu"_s));
    menuButton->setToolTip(tr("Menu"));
    menuButton->setPopupMode(QToolButton::InstantPopup);
    menuButton->setMenu(menu);
    toolbar->addWidget(menuButton);
}

void MainWindow::setUpView(QTreeView *view, QAbstractItemModel *model)
{
    view->setHeader(new HeaderView(view));
    view->setModel(model);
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
    const QFontMetrics metrics = appsView_->fontMetrics();
    const auto width = [&](const QString &sample) { return metrics.horizontalAdvance(sample) + 3 * metrics.averageCharWidth(); };
    for (QTreeView *view : {appsView_, processesView_}) {
        const bool flat = view == processesView_;
        QHeaderView *header = view->header();
        if (!layoutsCurrent || !header->restoreState(settings.value(flat ? "processesHeader" : "header").toByteArray())) {
            header->resizeSection(ProcessModel::Pid, width(u"4194304"_s));
            header->resizeSection(ProcessModel::Status, width(tr("Suspended")));
            header->resizeSection(ProcessModel::User, metrics.averageCharWidth() * 14);
            header->resizeSection(ProcessModel::Cpu, width(u"100.0%"_s));
            header->resizeSection(ProcessModel::Memory, width(u"999.9 MiB"_s));
            header->resizeSection(ProcessModel::Disk, width(u"999.9 KiB/s"_s));
            header->resizeSection(ProcessModel::Gpu, width(u"100.0%"_s));
            header->resizeSection(ProcessModel::GpuMemory, width(u"999.9 MiB"_s));
            header->resizeSection(ProcessModel::Description, metrics.averageCharWidth() * 30);
            header->resizeSection(ProcessModel::CommandLine, metrics.averageCharWidth() * 60);
            for (const int column : {ProcessModel::GpuMemory, ProcessModel::CommandLine})
                view->setColumnHidden(column, true);
            if (flat) { // like Windows' Details tab
                header->setSortIndicator(ProcessModel::Name, Qt::AscendingOrder);
            } else {
                view->setColumnHidden(ProcessModel::Pid, true);
                view->setColumnHidden(ProcessModel::Status, true);
                header->setSortIndicator(ProcessModel::Cpu, Qt::DescendingOrder);
            }
        }
        const auto *model = static_cast<const ProcessModel *>(view->model());
        for (int column = 0; column < ProcessModel::ColumnCount; ++column) {
            if (!model->hasColumn(column))
                view->setColumnHidden(column, true);
        }
        header->setSectionResizeMode(ProcessModel::Name, QHeaderView::Stretch);
        view->setSortingEnabled(true); // applies the header's sort indicator to the model
    }

    QHeaderView *services = servicesView_->header();
    if (!layoutsCurrent || !services->restoreState(settings.value("servicesHeader").toByteArray())) {
        services->resizeSection(ServiceModel::Name, metrics.averageCharWidth() * 32);
        services->resizeSection(ServiceModel::Pid, width(u"4194304"_s));
        services->resizeSection(ServiceModel::Status, width(tr("Reloading")));
        services->setSortIndicator(ServiceModel::Name, Qt::AscendingOrder);
    }
    services->setSectionResizeMode(ServiceModel::Description, QHeaderView::Stretch);
    servicesView_->setSortingEnabled(true);

    const bool grouped = settings.value("groupByType", true).toBool();
    groupByType_->setChecked(grouped);
    appsView_->setRootIsDecorated(!grouped);
    appsModel_->setGroupByType(grouped);
    kernelThreads_->setChecked(settings.value("kernelThreads", false).toBool());

    const int interval = settings.value("interval", 1000).toInt();
    const QList<QAction *> speeds = speed_->actions();
    const auto it = std::find_if(speeds.begin(), speeds.end(), [&](QAction *a) { return a->data().toInt() == interval; });
    (it != speeds.end() ? *it : speeds[1])->setChecked(true);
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

void MainWindow::onSnapshot()
{
    std::unique_ptr<Snapshot> snapshot = sampler_->take();
    if (!snapshot)
        return;
    appsModel_->apply(*snapshot);
    processesModel_->apply(*snapshot);
    sampler_->recycle(std::move(snapshot));
    updateActions();
}

void MainWindow::onTabChanged()
{
    const QTreeView *view = currentView();
    // Only the shown tab's model keeps its layout (order, filter) up to date.
    appsModel_->setActive(view == appsView_);
    processesModel_->setActive(view == processesView_);
    groupByType_->setEnabled(view == appsView_);
    search_->setPlaceholderText(view == servicesView_ ? tr("Search by name, PID or description")
                                                      : tr("Search by name, PID or command line"));
    updateActivity();
    updateActions();
}

void MainWindow::restoreExpansion()
{
    // Rows that left and re-entered the tree (or a new layout) lose their expansion in the view.
    restoringExpansion_ = true;
    appsModel_->forEachSectionRow([this](const QModelIndex &index) { appsView_->expand(index); });
    const bool filtering = !search_->text().trimmed().isEmpty();
    appsModel_->forEachGroupRow([&](uint32_t id, const QModelIndex &index) {
        const bool expand = filtering || expandedGroups_.contains(id);
        if (expand != appsView_->isExpanded(index))
            appsView_->setExpanded(index, expand);
    });
    restoringExpansion_ = false;
}

QTreeView *MainWindow::currentView() const
{
    return static_cast<QTreeView *>(tabs_->currentWidget());
}

ProcessModel *MainWindow::currentModel() const
{
    const QTreeView *view = currentView();
    return view == appsView_ ? appsModel_ : view == processesView_ ? processesModel_ : nullptr;
}

bool MainWindow::onServices() const
{
    return currentView() == servicesView_;
}

bool MainWindow::columnShown(int column) const
{
    return !appsView_->isColumnHidden(column) || !processesView_->isColumnHidden(column);
}

std::vector<ProcessModel::Target> MainWindow::selectedTargets() const
{
    const ProcessModel *model = currentModel();
    const QModelIndexList rows = currentView()->selectionModel()->selectedRows();
    return !model || rows.isEmpty() ? std::vector<ProcessModel::Target>() : model->targets(rows.front());
}

void MainWindow::updateActions()
{
    const std::vector<ProcessModel::Target> targets = selectedTargets();
    const bool any = !targets.empty();
    for (QAction *action : {endTask_, kill_, suspend_, openLocation_})
        action->setEnabled(any);
    const bool stopped = any && std::all_of(targets.begin(), targets.end(), [](const auto &t) { return t.state == 'T'; });
    suspend_->setText(stopped ? tr("Resume") : tr("Suspend"));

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
    QStringList denied;
    for (const ProcessModel::Target &target : selectedTargets()) {
        if (signalProcess(target, signal) == Delivery::Denied)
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
    const std::vector<ProcessModel::Target> targets = selectedTargets();
    const bool stopped = !targets.empty() && std::all_of(targets.begin(), targets.end(), [](const auto &t) { return t.state == 'T'; });
    sendSignal(stopped ? SIGCONT : SIGSTOP);
}

void MainWindow::openFileLocation()
{
    const std::vector<ProcessModel::Target> targets = selectedTargets();
    if (targets.empty())
        return;
    const std::string link = "/proc/" + std::to_string(targets.front().pid) + "/exe";
    char target[PATH_MAX];
    const ssize_t n = ::readlink(link.c_str(), target, sizeof target);
    if (n <= 0) {
        QMessageBox::information(this, tr("Open file location"), tr("The location of this program is not accessible."));
        return;
    }
    QString path = QString::fromLocal8Bit(target, n);
    if (path.endsWith(u" (deleted)"_s))
        path.chop(10);
    QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath()));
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
    const ProcessModel *processes = currentModel();
    const QAbstractItemModel *model = view->model();
    for (int column = 1; column < model->columnCount(); ++column) { // the name column always shows
        if (processes && !processes->hasColumn(column))
            continue;
        const QString label = model->headerData(column, Qt::Horizontal, Qt::DisplayRole).toString().section(u'\n', -1);
        QAction *action = menu->addAction(label);
        action->setCheckable(true);
        action->setChecked(!view->isColumnHidden(column));
        connect(action, &QAction::toggled, this, [this, view, column](bool on) { setColumnVisible(view, column, on); });
    }
}

void MainWindow::setColumnVisible(QTreeView *view, int column, bool visible)
{
    view->setColumnHidden(column, !visible);
    if (view != servicesView_ && (column == ProcessModel::Gpu || column == ProcessModel::GpuMemory)) {
        // GPU figures cost NVML (~20 MiB with libcuda) and fdinfo scans: only while shown, on either
        // tab, since NVML takes a while to load and switching tabs should not reload it.
        const bool gpuMemory = columnShown(ProcessModel::GpuMemory);
        sampler_->setGpu(gpuMemory || columnShown(ProcessModel::Gpu), gpuMemory);
    }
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
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    saveSettings();
    QMainWindow::closeEvent(event);
}

void MainWindow::changeEvent(QEvent *event)
{
    switch (event->type()) {
    case QEvent::WindowStateChange:
        updateActivity();
        break;
    case QEvent::PaletteChange:
    case QEvent::StyleChange:
    case QEvent::FontChange:
        for (const auto &[model, view] : {std::pair(appsModel_, appsView_), std::pair(processesModel_, processesView_)}) {
            model->setPalette(view->palette(), view->font());
            view->viewport()->update();
        }
        break;
    default:
        break;
    }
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
