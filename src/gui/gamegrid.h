// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QListView>

class GameTableModel;

class GameGrid : public QListView
{
public:
    explicit GameGrid(GameTableModel *model, QWidget *parent);

protected:
    void keyPressEvent(QKeyEvent *event) override;

private:
    void toggleGame(const QModelIndex &index);
};
