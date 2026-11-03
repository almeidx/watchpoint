#pragma once

#include "processmodel.h"
#include "sampler.h"
#include "servicemodel.h"

#include <QMainWindow>
#include <QSet>

#include <memory>
#include <vector>

class QAction;
class QActionGroup;
class QLineEdit;
class QTabWidget;
class QTreeView;

namespace wp {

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
    void setUpView(QTreeView *view, QAbstractItemModel *model);
    void restoreSettings();
    void saveSettings() const;

    void onSnapshot();
    void onTabChanged();
    void restoreExpansion();
    void updateActions();
    void updateActivity();

    QTreeView *currentView() const;
    ProcessModel *currentModel() const; // null on the Services tab
    bool onServices() const;
    bool columnShown(int column) const; // on either tab
    std::vector<ProcessModel::Target> selectedTargets() const;
    void sendSignal(int signal);
    void toggleSuspend();
    void openFileLocation();
    void controlService(ServiceModel::Action action);
    void showContextMenu(const QPoint &pos);
    void populateColumnMenu(QMenu *menu);
    void setColumnVisible(QTreeView *view, int column, bool visible);

    ProcessModel *appsModel_;      // grouped
    ProcessModel *processesModel_; // flat
    ServiceModel *servicesModel_;
    QTreeView *appsView_;
    QTreeView *processesView_;
    QTreeView *servicesView_;
    QTabWidget *tabs_;
    QLineEdit *search_;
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
    QSet<uint32_t> expandedGroups_; // Apps tab
    bool restoringExpansion_ = false;
    bool watchingWindow_ = false;
    std::unique_ptr<Sampler> sampler_; // last: its thread stops before anything else goes away
};

} // namespace wp
