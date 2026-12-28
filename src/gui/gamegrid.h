// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QListView>

class GameTableModel;

class GameGrid : public QListView
{
    Q_OBJECT
public:
    explicit GameGrid(GameTableModel *model, QWidget *parent);

signals:
    void reviewRequested(const QModelIndex &index);

protected:
    void startDrag(Qt::DropActions actions) override;
    void keyPressEvent(QKeyEvent *event) override;

private:
    void toggleGame(const QModelIndex &index);
};
