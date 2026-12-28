#pragma once

#include <QWidget>

class QLabel;
class QLineEdit;
class QTabWidget;
class QTextEdit;

namespace yagf::ui {
class RecognizedPageView;

class TextSearchBar final : public QWidget {
    Q_OBJECT
public:
    TextSearchBar(QTabWidget *tabs, RecognizedPageView *page, QTextEdit *editor, QWidget *parent);
    void openSearch();

private:
    enum class Direction { Incremental, Next, Previous };
    QTextEdit *activeEditor() const;
    void search(Direction direction);
    QTabWidget *tabs;
    RecognizedPageView *page;
    QTextEdit *editor;
    QLineEdit *query;
    QLabel *status;
};
}
