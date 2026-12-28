#include "textsearchbar.h"
#include "recognizedpageview.h"

#include <QApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QShortcut>
#include <QStyle>
#include <QTabWidget>
#include <QToolButton>

namespace yagf::ui {
TextSearchBar::TextSearchBar(QTabWidget *tabs, RecognizedPageView *page, QTextEdit *editor, QWidget *parent)
    : QWidget(parent), tabs(tabs), page(page), editor(editor), query(new QLineEdit(this)), status(new QLabel(this))
{
    auto *row = new QHBoxLayout(this);
    row->setContentsMargins(0, 0, 0, 0);
    query->setObjectName("textSearchQuery");
    query->setAccessibleName(tr("Search recognized text"));
    query->setClearButtonEnabled(true);
    row->addWidget(query, 1);
    row->addWidget(status);
    const auto button = [this, row](QStyle::StandardPixmap icon, const QString &label) {
        auto *tool = new QToolButton(this);
        tool->setIcon(style()->standardIcon(icon));
        tool->setAccessibleName(label);
        tool->setToolTip(label);
        row->addWidget(tool);
        return tool;
    };
    auto *previous = button(QStyle::SP_ArrowUp, tr("Previous match (Shift+Enter)"));
    auto *next = button(QStyle::SP_ArrowDown, tr("Next match (Enter)"));
    auto *dismiss = button(QStyle::SP_DialogCloseButton, tr("Close search (Esc)"));
    connect(previous, &QToolButton::clicked, this, [this] { search(Direction::Previous); });
    connect(next, &QToolButton::clicked, this, [this] { search(Direction::Next); });
    connect(query, &QLineEdit::returnPressed, this, [this] {
        search(QApplication::keyboardModifiers().testFlag(Qt::ShiftModifier) ? Direction::Previous : Direction::Next);
    });
    connect(query, &QLineEdit::textEdited, this, [this] { search(Direction::Incremental); });
    auto *escape = new QShortcut(Qt::Key_Escape, this);
    escape->setContext(Qt::WidgetWithChildrenShortcut);
    connect(escape, &QShortcut::activated, dismiss, &QToolButton::click);
    connect(dismiss, &QToolButton::clicked, this, [this] {
        hide();
        activeEditor()->setFocus();
    });
    const auto updateScope = [this] {
        status->clear();
        query->setPlaceholderText(activeEditor() == this->page ? tr("Search this page") : tr("Search the text editor"));
    };
    updateScope();
    connect(tabs, &QTabWidget::currentChanged, this, updateScope);
    connect(page, &QTextEdit::textChanged, status, &QLabel::clear);
    connect(editor, &QTextEdit::textChanged, status, &QLabel::clear);
    hide();
}

QTextEdit *TextSearchBar::activeEditor() const
{
    return tabs->currentWidget() == page ? page : editor;
}

void TextSearchBar::openSearch()
{
    const auto selected = activeEditor()->textCursor().selectedText();
    if (!selected.isEmpty() && !selected.contains(QChar::ParagraphSeparator) &&
        !selected.contains(QChar::ObjectReplacementCharacter)) query->setText(selected);
    status->clear();
    show();
    query->setFocus(Qt::ShortcutFocusReason);
    query->selectAll();
}

void TextSearchBar::search(Direction direction)
{
    status->clear();
    const auto text = query->text();
    if (text.isEmpty()) return;
    auto *target = activeEditor();
    const auto cursor = target->textCursor();
    const bool backwards = direction == Direction::Previous;
    const auto flags = backwards ? QTextDocument::FindBackward : QTextDocument::FindFlags{};
    const auto find = [&](int from) {
        return target == page ? page->findText(text, from, flags) : target->document()->find(text, from, flags);
    };
    const int from = direction == Direction::Next ? cursor.selectionEnd() : cursor.selectionStart();
    auto match = find(from);
    if (match.isNull()) match = find(backwards ? target->document()->characterCount() - 1 : 0);
    if (match.isNull()) {
        status->setText(tr("No matches"));
        return;
    }
    target->setTextCursor(match);
    target->ensureCursorVisible();
}
}
