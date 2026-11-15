#pragma once

// The tree of a process tab, owning its ProcessModel. In the grouped layout it keeps the groups the
// user opened open across snapshots and searches (by group id: rows that leave the tree lose their
// expansion), keeps sections open, and opens every group while searching. The model paints with the
// view's palette and font, which it follows.

#include "processmodel.h"

#include <QSet>
#include <QTreeView>

namespace wp {

class ProcessView final : public QTreeView {
public:
    explicit ProcessView(ProcessModel::Layout layout, QWidget *parent = nullptr);

    ProcessModel *processModel() const { return model_; }
    // Sections (Apps / Background / System) or one flat list of groups.
    void setGroupByType(bool on);

protected:
    void changeEvent(QEvent *event) override;

private:
    void restoreExpansion();

    ProcessModel *model_;
    QSet<uint32_t> expandedGroups_;
    bool restoringExpansion_ = false;
};

} // namespace wp
