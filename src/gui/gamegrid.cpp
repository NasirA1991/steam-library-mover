// SPDX-License-Identifier: GPL-3.0-or-later
#include "gamegrid.h"
#include "dragsupport.h"
#include "gamemodel.h"

#include <QApplication>
#include <QKeyEvent>
#include <QPainter>
#include <QStyledItemDelegate>

namespace {
class TileDelegate final : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &) const override
    {
        const int line = option.fontMetrics.height();
        return QSize(qMax(166, line * 10), qMax(144, line * 9) + line * 3 + 32);
    }

    void paint(QPainter *p, const QStyleOptionViewItem &o, const QModelIndex &idx) const override
    {
        const bool checked = idx.siblingAtColumn(GameTableModel::CheckColumn)
                                 .data(Qt::CheckStateRole).toInt() == Qt::Checked;
        const QRect card = o.rect.adjusted(4, 4, -4, -4);
        const int line = o.fontMetrics.height();
        const QRect art = card.adjusted(8, 8, -8, -3 * line - 12);
        p->save();
        p->setRenderHint(QPainter::Antialiasing);
        p->setPen(o.palette.color(o.state & QStyle::State_HasFocus ? QPalette::Link : QPalette::Mid));
        QColor bg = o.palette.color(QPalette::Highlight);
        bg.setAlpha(checked ? 55 : (o.state & QStyle::State_MouseOver ? 25 : 0));
        p->setBrush(bg);
        p->drawRoundedRect(card, 5, 5);
        idx.data(Qt::DecorationRole).value<QIcon>().paint(p, art, Qt::AlignCenter);

        QStyleOptionButton box;
        box.palette = o.palette;
        box.rect = QRect(art.topLeft(), QSize(18, 18));
        p->fillRect(box.rect.adjusted(-2, -2, 2, 2), o.palette.base());
        box.state = QStyle::State_Enabled | (checked ? QStyle::State_On : QStyle::State_Off);
        QApplication::style()->drawPrimitive(QStyle::PE_IndicatorCheckBox, &box, p, o.widget);

        QRect text(art.left(), art.bottom() + 5, art.width(), line);
        auto draw = [&](const QString &value, const QColor &color) {
            p->setPen(color);
            p->drawText(text, Qt::AlignLeft | Qt::AlignVCenter,
                        p->fontMetrics().elidedText(value, Qt::ElideRight, text.width()));
            text.translate(0, line);
        };
        const QColor normal = o.palette.color(QPalette::Text);
        QFont title = o.font;
        title.setWeight(QFont::DemiBold);
        p->setFont(title);
        draw(idx.data().toString(), normal);
        p->setFont(o.font);
        const auto status = idx.siblingAtColumn(GameTableModel::StatusColumn);
        const auto size = idx.siblingAtColumn(GameTableModel::SizeColumn);
        draw(size.data().toString(), normal);
        if (status.data().toString().isEmpty())
            draw(idx.siblingAtColumn(GameTableModel::DriveColumn).data().toString(), normal);
        else
            draw(status.data().toString(), status.data(Qt::ForegroundRole).value<QColor>());
        p->restore();
    }
};
} // namespace

GameGrid::GameGrid(GameTableModel *games, QWidget *parent)
    : QListView(parent)
{
    setObjectName(QStringLiteral("gameGrid"));
    setAccessibleName(QStringLiteral("Game grid"));
    setAccessibleDescription(QStringLiteral("Click or press Space to toggle a game. Press Enter to review."));
    setViewMode(QListView::IconMode);
    setMovement(QListView::Static);
    setResizeMode(QListView::Adjust);
    setUniformItemSizes(true);
    setSelectionMode(QAbstractItemView::SingleSelection);
    setDragDropMode(QAbstractItemView::DragOnly);
    setDragEnabled(true);
    setEditTriggers(QAbstractItemView::NoEditTriggers);
    setMouseTracking(true);
    setFrameShape(QFrame::NoFrame);
    setModel(games);
    setModelColumn(GameTableModel::NameColumn);
    setItemDelegate(new TileDelegate(this));
    connect(this, &QListView::doubleClicked, this, &GameGrid::reviewRequested);
    connect(this, &QListView::clicked, this, &GameGrid::toggleGame);
}

void GameGrid::toggleGame(const QModelIndex &index)
{
    if (!index.isValid())
        return;
    const auto check = index.siblingAtColumn(GameTableModel::CheckColumn);
    const bool on = check.data(Qt::CheckStateRole).toInt() == Qt::Checked;
    model()->setData(check, on ? Qt::Unchecked : Qt::Checked, Qt::CheckStateRole);
}

void GameGrid::startDrag(Qt::DropActions)
{
    startGameDrag(this, {currentIndex()});
}

void GameGrid::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
        if (!event->isAutoRepeat())
            emit reviewRequested(currentIndex());
        return;
    }
    if (event->key() == Qt::Key_Space) {
        if (!event->isAutoRepeat())
            toggleGame(currentIndex());
        return;
    }
    QListView::keyPressEvent(event);
}
