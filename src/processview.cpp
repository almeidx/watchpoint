#include "processview.h"

#include <QEvent>

namespace wp {

ProcessView::ProcessView(ProcessModel::Layout layout, QWidget *parent) : QTreeView(parent), model_(new ProcessModel(layout, this))
{
    setModel(model_);
    // Top-level rows are processes, or sections, which stay open: neither needs a branch indicator.
    setRootIsDecorated(false);
    model_->setPalette(palette(), font());
    if (layout == ProcessModel::Layout::Flat)
        return;

    connect(model_, &ProcessModel::layoutRebuilt, this, &ProcessView::restoreExpansion);
    connect(this, &QTreeView::expanded, this, [this](const QModelIndex &index) {
        if (const uint32_t id = model_->groupId(index); id && !restoringExpansion_)
            expandedGroups_.insert(id);
    });
    connect(this, &QTreeView::collapsed, this, [this](const QModelIndex &index) {
        if (model_->isSection(index)) {
            expand(index); // sections stay open, as in Windows
            return;
        }
        if (const uint32_t id = model_->groupId(index); id && !restoringExpansion_)
            expandedGroups_.remove(id);
    });
}

void ProcessView::setGroupByType(bool on)
{
    setRootIsDecorated(!on);
    model_->setGroupByType(on);
}

void ProcessView::restoreExpansion()
{
    // Rows that left and re-entered the tree (or a new layout) lose their expansion in the view.
    restoringExpansion_ = true;
    model_->forEachSectionRow([this](const QModelIndex &index) { expand(index); });
    const bool filtering = model_->filtering();
    model_->forEachGroupRow([&](uint32_t id, const QModelIndex &index) {
        const bool open = filtering || expandedGroups_.contains(id);
        if (open != isExpanded(index))
            setExpanded(index, open);
    });
    restoringExpansion_ = false;
}

void ProcessView::changeEvent(QEvent *event)
{
    switch (event->type()) {
    case QEvent::PaletteChange:
    case QEvent::StyleChange:
    case QEvent::FontChange:
        model_->setPalette(palette(), font());
        viewport()->update();
        break;
    default:
        break;
    }
    QTreeView::changeEvent(event);
}

} // namespace wp
