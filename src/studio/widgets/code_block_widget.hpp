#pragma once

#include "ui/theme_manager.hpp"

#include <QFrame>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QSyntaxHighlighter>
#include <QTextCharFormat>
#include <QVector>

namespace ciel::studio {

class CodeSyntaxHighlighter final : public QSyntaxHighlighter {
    Q_OBJECT

public:
    CodeSyntaxHighlighter(const QString& language, ThemeManager* theme, QTextDocument* parent = nullptr);

    void rebuildRules();

protected:
    void highlightBlock(const QString& text) override;

private:
    struct Rule {
        QRegularExpression pattern;
        QTextCharFormat format;
    };

    QString language_;
    ThemeManager* theme_ = nullptr;
    QVector<Rule> rules_;
    QTextCharFormat comment_format_;
    QRegularExpression block_comment_start_;
    QRegularExpression block_comment_end_;
    bool supports_block_comments_ = false;
};

class CodeBlockWidget final : public QFrame {
    Q_OBJECT

public:
    CodeBlockWidget(const QString& language, const QString& code, ThemeManager* theme, QWidget* parent = nullptr);
    void syncHeight();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;

private slots:
    void copyCode();
    void applyTheme();

private:
    void scheduleSyncHeight();

    ThemeManager* theme_ = nullptr;
    QString language_;
    QString code_;

    QWidget* header_ = nullptr;
    QLabel* lang_label_ = nullptr;
    QPushButton* copy_btn_ = nullptr;
    QPlainTextEdit* editor_ = nullptr;
    CodeSyntaxHighlighter* highlighter_ = nullptr;
    bool last_is_dark_ = true;
    bool highlighter_initialized_ = false;
    bool syncing_height_ = false;
    bool height_sync_queued_ = false;
};

} // namespace ciel::studio
