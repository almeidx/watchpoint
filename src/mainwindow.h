#pragma once

#include "processmodel.h"
#include "sampler.h"

#include <QMainWindow>
#include <QSet>

#include <memory>
#include <vector>

class QAction;
class QActionGroup;
class QLineEdit;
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
    void restoreSettings();
    void saveSettings() const;

    void onSnapshot();
    void restoreExpansion();
    void updateActions();
    void updateActivity();

    std::vector<ProcessModel::Target> selectedTargets() const;
    void sendSignal(int signal);
    void toggleSuspend();
    void openFileLocation();
    void showContextMenu(const QPoint &pos);
    void populateColumnMenu(QMenu *menu);
    void setColumnVisible(int column, bool visible);

    ProcessModel *model_;
    QTreeView *view_;
    QLineEdit *search_;
    QAction *endTask_ = nullptr;
    QAction *kill_ = nullptr;
    QAction *suspend_ = nullptr;
    QAction *openLocation_ = nullptr;
    QAction *refresh_ = nullptr;
    QAction *groupByType_ = nullptr;
    QAction *kernelThreads_ = nullptr;
    QActionGroup *speed_ = nullptr;
    QSet<uint32_t> expandedGroups_;
    bool restoringExpansion_ = false;
    bool watchingWindow_ = false;
    std::unique_ptr<Sampler> sampler_; // last: its thread stops before anything else goes away
};

} // namespace wp
