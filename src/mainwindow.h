#pragma once

#include "processmodel.h"
#include "sampler.h"
#include "servicemodel.h"

#include <QMainWindow>

#include <chrono>
#include <memory>
#include <vector>

class QAction;
class QActionGroup;
class QLineEdit;
class QTabWidget;
class QTreeView;

namespace wp {

class PerformanceView;
class ProcessView;

class MainWindow final : public QMainWindow {
    Q_OBJECT

public:
    MainWindow();
    ~MainWindow() override;

protected:
    void closeEvent(QCloseEvent *event) override;
    void changeEvent(QEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void createActions();
    void createToolBar();
    void setUpView(QTreeView *view);
    void restoreSettings();
    void saveSettings() const;

    void onSnapshot();
    void onTabChanged();
    void updateActions();
    void updateActivity();

    std::chrono::milliseconds interval() const; // of the checked speed
    void applyInterval();
    SampleOptions sampleOptions() const;

    QTreeView *currentView() const;     // null on the Performance tab
    ProcessModel *currentModel() const; // null outside the process tabs
    bool onServices() const;
    bool onPerformance() const;
    bool columnShown(int column) const; // on either process tab
    std::vector<ProcessModel::Target> selectedTargets() const;
    void sendSignal(int signal);
    void toggleSuspend();
    void openFileLocation();
    void showAbout();
    void controlService(ServiceModel::Action action);
    void showContextMenu(const QPoint &pos);
    void populateColumnMenu(QMenu *menu);
    void setColumnVisible(QTreeView *view, int column, bool visible);

    ServiceModel *servicesModel_;
    ProcessView *appsView_;      // grouped
    ProcessView *processesView_; // flat
    QTreeView *servicesView_;
    PerformanceView *performance_;
    QTabWidget *tabs_;
    QLineEdit *search_;
    QAction *columns_ = nullptr; // the Columns menu
    QAction *endTask_ = nullptr;
    QAction *kill_ = nullptr;
    QAction *suspend_ = nullptr;
    QAction *openLocation_ = nullptr;
    QAction *startService_ = nullptr;
    QAction *stopService_ = nullptr;
    QAction *restartService_ = nullptr;
    QAction *refresh_ = nullptr;
    QAction *groupByType_ = nullptr;
    QAction *kernelThreads_ = nullptr;
    QActionGroup *speed_ = nullptr;
    bool watchingWindow_ = false;
    std::unique_ptr<Sampler> sampler_; // last: its thread stops before anything else goes away
};

} // namespace wp
