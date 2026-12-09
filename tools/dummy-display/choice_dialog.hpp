// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// The F10/F12 choice dialogs (#348 item 3). Return and keypad Enter confirm
// the highlighted choice wherever focus is inside the dialog; Escape cancels.

#include <QApplication>
#include <QDialog>
#include <QEvent>
#include <QInputDialog>
#include <QKeyEvent>
#include <QStringList>
#include <QWidget>

#include <memory>

namespace aa::display {

// Application-wide while the dialog lives, so a child that consumes Return
// itself (a list view, a combo box) cannot keep the dialog open. It is a child
// of the dialog, and Qt drops a deleted filter from the application's list.
class ConfirmKeysFilter final : public QObject {
public:
    explicit ConfirmKeysFilter(QDialog& dialog) : QObject(&dialog), dialog_(dialog) {
        QCoreApplication::instance()->installEventFilter(this);
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        if (event->type() != QEvent::KeyPress && event->type() != QEvent::ShortcutOverride) return false;
        const auto key = static_cast<QKeyEvent*>(event)->key();
        if ((key != Qt::Key_Return && key != Qt::Key_Enter) || !dialog_.isVisible() || !watched->isWidgetType()) {
            return false;
        }
        auto* const widget = static_cast<QWidget*>(watched);
        if (widget != &dialog_ && !dialog_.isAncestorOf(widget)) return false;
        if (event->type() == QEvent::ShortcutOverride) {
            // Claim the key so no shortcut elsewhere takes it first.
            event->accept();
            return true;
        }
        dialog_.accept();
        return true;
    }

private:
    QDialog& dialog_;
};

// A list of choices with `selected` highlighted. Read the choice with
// textValue() after exec() returns QDialog::Accepted.
inline std::unique_ptr<QInputDialog> make_choice_dialog(QWidget* parent, const QString& title,
                                                        const QString& prompt, const QStringList& labels,
                                                        int selected) {
    auto dialog = std::make_unique<QInputDialog>(parent);
    dialog->setWindowTitle(title);
    dialog->setLabelText(prompt);
    // A list instead of a combo box: no popup window to hold the keys.
    dialog->setOption(QInputDialog::UseListViewForComboBoxItems);
    dialog->setComboBoxEditable(false);
    dialog->setComboBoxItems(labels);
    if (selected >= 0 && selected < labels.size()) dialog->setTextValue(labels[selected]);
    new ConfirmKeysFilter(*dialog);
    return dialog;
}

} // namespace aa::display
