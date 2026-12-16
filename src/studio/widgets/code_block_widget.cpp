#include "widgets/code_block_widget.hpp"

#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QClipboard>
#include <QEvent>
#include <QFontMetricsF>
#include <QHBoxLayout>
#include <QShowEvent>
#include <QTextBlock>
#include <QTextOption>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>

namespace ciel::studio {

CodeSyntaxHighlighter::CodeSyntaxHighlighter(const QString& language, ThemeManager* theme, QTextDocument* parent)
    : QSyntaxHighlighter(parent)
    , language_(language.trimmed().toLower())
    , theme_(theme) {
    rebuildRules();
}

void CodeSyntaxHighlighter::rebuildRules() {
    rules_.clear();
    const bool dark = theme_ ? theme_->isDark() : true;

    const QColor kw_col      = dark ? QColor(198, 120, 221) : QColor(147, 51, 234);
    const QColor type_col    = dark ? QColor(229, 192, 123) : QColor(180, 83, 9);
    const QColor str_col     = dark ? QColor(152, 195, 121) : QColor(21, 128, 61);
    const QColor num_col     = dark ? QColor(209, 154, 102) : QColor(194, 65, 12);
    const QColor fn_col      = dark ? QColor(97, 175, 239)  : QColor(3, 105, 161);
    const QColor prep_col    = dark ? QColor(86, 182, 194)  : QColor(15, 118, 110);
    const QColor comment_col = dark ? QColor(127, 132, 142) : QColor(100, 116, 139);

    QTextCharFormat kw_fmt;
    kw_fmt.setForeground(kw_col);
    kw_fmt.setFontWeight(QFont::DemiBold);

    QTextCharFormat type_fmt;
    type_fmt.setForeground(type_col);

    QTextCharFormat str_fmt;
    str_fmt.setForeground(str_col);

    QTextCharFormat num_fmt;
    num_fmt.setForeground(num_col);

    QTextCharFormat fn_fmt;
    fn_fmt.setForeground(fn_col);

    QTextCharFormat prep_fmt;
    prep_fmt.setForeground(prep_col);

    comment_format_.setForeground(comment_col);
    comment_format_.setFontItalic(true);

    // Language-aware keywords
    const bool is_py = (language_ == QStringLiteral("py") || language_ == QStringLiteral("python"));
    const bool is_sh = (language_ == QStringLiteral("sh") || language_ == QStringLiteral("bash") || language_ == QStringLiteral("zsh"));
    const bool is_json = (language_ == QStringLiteral("json"));

    supports_block_comments_ = !is_py && !is_sh && !is_json;
    block_comment_start_ = QRegularExpression(QStringLiteral(R"(/\*)"));
    block_comment_end_ = QRegularExpression(QStringLiteral(R"(\*/)"));

    if (!is_json) {
        const QStringList kws = is_py
            ? QStringList{
                QStringLiteral("and"), QStringLiteral("as"), QStringLiteral("assert"), QStringLiteral("async"),
                QStringLiteral("await"), QStringLiteral("break"), QStringLiteral("class"), QStringLiteral("continue"),
                QStringLiteral("def"), QStringLiteral("del"), QStringLiteral("elif"), QStringLiteral("else"),
                QStringLiteral("except"), QStringLiteral("finally"), QStringLiteral("for"), QStringLiteral("from"),
                QStringLiteral("global"), QStringLiteral("if"), QStringLiteral("import"), QStringLiteral("in"),
                QStringLiteral("is"), QStringLiteral("lambda"), QStringLiteral("nonlocal"), QStringLiteral("not"),
                QStringLiteral("or"), QStringLiteral("pass"), QStringLiteral("raise"), QStringLiteral("return"),
                QStringLiteral("try"), QStringLiteral("while"), QStringLiteral("with"), QStringLiteral("yield"),
                QStringLiteral("True"), QStringLiteral("False"), QStringLiteral("None")
            }
            : (is_sh
                ? QStringList{
                    QStringLiteral("if"), QStringLiteral("then"), QStringLiteral("else"), QStringLiteral("elif"),
                    QStringLiteral("fi"), QStringLiteral("for"), QStringLiteral("while"), QStringLiteral("do"),
                    QStringLiteral("done"), QStringLiteral("case"), QStringLiteral("esac"), QStringLiteral("in"),
                    QStringLiteral("function"), QStringLiteral("return"), QStringLiteral("export"), QStringLiteral("local"),
                    QStringLiteral("true"), QStringLiteral("false")
                }
                : QStringList{
                    QStringLiteral("auto"), QStringLiteral("break"), QStringLiteral("case"), QStringLiteral("catch"),
                    QStringLiteral("class"), QStringLiteral("const"), QStringLiteral("constexpr"), QStringLiteral("continue"),
                    QStringLiteral("default"), QStringLiteral("delete"), QStringLiteral("do"), QStringLiteral("else"),
                    QStringLiteral("enum"), QStringLiteral("explicit"), QStringLiteral("export"), QStringLiteral("extern"),
                    QStringLiteral("false"), QStringLiteral("final"), QStringLiteral("fn"), QStringLiteral("for"),
                    QStringLiteral("func"), QStringLiteral("function"), QStringLiteral("if"), QStringLiteral("import"),
                    QStringLiteral("inline"), QStringLiteral("let"), QStringLiteral("namespace"), QStringLiteral("new"),
                    QStringLiteral("noexcept"), QStringLiteral("null"), QStringLiteral("nullptr"), QStringLiteral("override"),
                    QStringLiteral("private"), QStringLiteral("protected"), QStringLiteral("public"), QStringLiteral("return"),
                    QStringLiteral("static"), QStringLiteral("struct"), QStringLiteral("switch"), QStringLiteral("template"),
                    QStringLiteral("this"), QStringLiteral("throw"), QStringLiteral("true"), QStringLiteral("try"),
                    QStringLiteral("typedef"), QStringLiteral("typename"), QStringLiteral("using"), QStringLiteral("var"),
                    QStringLiteral("virtual"), QStringLiteral("void"), QStringLiteral("while")
                });

        for (const QString& kw : kws) {
            rules_.push_back({QRegularExpression(QStringLiteral(R"(\b%1\b)").arg(kw)), kw_fmt});
        }
    }

    // Types / PascalCase identifiers
    rules_.push_back({QRegularExpression(QStringLiteral(R"(\b[A-Z][A-Za-z0-9_]*\b)")), type_fmt});
    if (!is_py && !is_sh && !is_json) {
        for (const QString& t : {
                QStringLiteral("int"), QStringLiteral("long"), QStringLiteral("short"), QStringLiteral("char"),
                QStringLiteral("bool"), QStringLiteral("double"), QStringLiteral("float"), QStringLiteral("size_t"),
                QStringLiteral("uint8_t"), QStringLiteral("uint16_t"), QStringLiteral("uint32_t"), QStringLiteral("uint64_t"),
                QStringLiteral("int32_t"), QStringLiteral("int64_t"), QStringLiteral("string")
            }) {
            rules_.push_back({QRegularExpression(QStringLiteral(R"(\b%1\b)").arg(t)), type_fmt});
        }
    }

    // Function calls
    rules_.push_back({QRegularExpression(QStringLiteral(R"(\b[A-Za-z_][A-Za-z0-9_]*(?=\s*\())")), fn_fmt});

    // Preprocessor / decorators
    rules_.push_back({QRegularExpression(QStringLiteral(R"(^\s*#\s*[a-zA-Z_]+)")), prep_fmt});
    rules_.push_back({QRegularExpression(QStringLiteral(R"(^\s*@[A-Za-z0-9_.]+)")), prep_fmt});

    // Numbers
    rules_.push_back({QRegularExpression(QStringLiteral(R"(\b(?:0x[0-9a-fA-F]+|\d+(?:\.\d+)?)\b)")), num_fmt});

    // Strings (double, single, backtick)
    rules_.push_back({QRegularExpression(QStringLiteral(R"("([^"\\]|\\.)*")")), str_fmt});
    rules_.push_back({QRegularExpression(QStringLiteral(R"('([^'\\]|\\.)*')")), str_fmt});

    // Single-line comments (# for Python/Shell/CMake, // for C-family/JS)
    if (is_py || is_sh || language_ == QStringLiteral("cmake") || language_ == QStringLiteral("yaml") || language_ == QStringLiteral("toml")) {
        rules_.push_back({QRegularExpression(QStringLiteral(R"(#[^\n]*)")), comment_format_});
    } else if (!is_json) {
        rules_.push_back({QRegularExpression(QStringLiteral(R"(//[^\n]*)")), comment_format_});
    }
}

void CodeSyntaxHighlighter::highlightBlock(const QString& text) {
    for (const Rule& rule : rules_) {
        QRegularExpressionMatchIterator it = rule.pattern.globalMatch(text);
        while (it.hasNext()) {
            const QRegularExpressionMatch m = it.next();
            setFormat(static_cast<int>(m.capturedStart()), static_cast<int>(m.capturedLength()), rule.format);
        }
    }

    if (!supports_block_comments_) {
        setCurrentBlockState(0);
        return;
    }

    setCurrentBlockState(0);
    int start_idx = 0;
    if (previousBlockState() != 1) {
        start_idx = static_cast<int>(text.indexOf(block_comment_start_));
    }

    while (start_idx >= 0) {
        const QRegularExpressionMatch end_m = block_comment_end_.match(text, start_idx);
        const int end_idx = static_cast<int>(end_m.capturedStart());
        int comment_len = 0;
        if (end_idx == -1) {
            setCurrentBlockState(1);
            comment_len = static_cast<int>(text.length()) - start_idx;
        } else {
            comment_len = end_idx - start_idx + static_cast<int>(end_m.capturedLength());
        }
        setFormat(start_idx, comment_len, comment_format_);
        start_idx = static_cast<int>(text.indexOf(block_comment_start_, start_idx + comment_len));
    }
}

// ============================================================================
// CodeBlockWidget
// ============================================================================
CodeBlockWidget::CodeBlockWidget(const QString& language, const QString& code, ThemeManager* theme, QWidget* parent)
    : QFrame(parent)
    , theme_(theme)
    , language_(language.trimmed())
    , code_(code) {
    setObjectName(QStringLiteral("codeBlockCard"));
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    header_ = new QWidget(this);
    header_->setFixedHeight(30);
    auto* hdr = new QHBoxLayout(header_);
    hdr->setContentsMargins(12, 0, 8, 0);

    lang_label_ = new QLabel(language_.isEmpty() ? QStringLiteral("code") : language_.toLower(), header_);
    copy_btn_ = new QPushButton(QStringLiteral("Copy"), header_);
    copy_btn_->setCursor(Qt::PointingHandCursor);
    copy_btn_->setFixedHeight(22);
    connect(copy_btn_, &QPushButton::clicked, this, &CodeBlockWidget::copyCode);

    hdr->addWidget(lang_label_);
    hdr->addStretch(1);
    hdr->addWidget(copy_btn_);
    root->addWidget(header_);

    editor_ = new QPlainTextEdit(this);
    editor_->setReadOnly(true);
    editor_->setFrameShape(QFrame::NoFrame);
    editor_->setPlainText(code_);
    // Wrap long lines inside the chat card width so logs/commit messages/long tokens
    // never clip mid-word at the right edge or require a tiny horizontal scrollbar.
    editor_->setLineWrapMode(QPlainTextEdit::WidgetWidth);
    editor_->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    editor_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    editor_->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    editor_->installEventFilter(this);

    if (auto* doc_layout = editor_->document()->documentLayout()) {
        connect(doc_layout, &QAbstractTextDocumentLayout::documentSizeChanged,
                this, [this](const QSizeF&) { syncHeight(); });
    }

    highlighter_ = new CodeSyntaxHighlighter(language_, theme_, editor_->document());

    root->addWidget(editor_);

    connect(theme_, &ThemeManager::themeChanged, this, &CodeBlockWidget::applyTheme);
    applyTheme();
    syncHeight();
}

void CodeBlockWidget::copyCode() {
    if (QClipboard* cb = QApplication::clipboard()) {
        cb->setText(code_);
    }
    copy_btn_->setText(QStringLiteral("Copied ✓"));
    QTimer::singleShot(1400, this, [this]() {
        copy_btn_->setText(QStringLiteral("Copy"));
    });
}

void CodeBlockWidget::scheduleSyncHeight() {
    if (height_sync_queued_) {
        return;
    }
    height_sync_queued_ = true;
    QTimer::singleShot(0, this, [this]() {
        height_sync_queued_ = false;
        syncHeight();
    });
}

void CodeBlockWidget::syncHeight() {
    if (syncing_height_ || !editor_ || !editor_->document()) {
        return;
    }
    if (editor_->width() <= 32) {
        scheduleSyncHeight();
        return;
    }
    auto* doc_layout = editor_->document()->documentLayout();
    if (!doc_layout) {
        return;
    }

    syncing_height_ = true;

    constexpr int kMinEditorHeight = 40;
    constexpr int kMaxEditorHeight = 420;

    // Derive height directly from laid-out document block pixel rects (post-wrap),
    // stopping once past kMaxEditorHeight so large blocks stay O(visible lines).
    qreal blocks_px = 0.0;
    for (QTextBlock block = editor_->document()->firstBlock(); block.isValid(); block = block.next()) {
        blocks_px += doc_layout->blockBoundingRect(block).height();
        if (blocks_px >= kMaxEditorHeight) {
            break;
        }
    }
    if (blocks_px <= 0.0) {
        blocks_px = std::ceil(QFontMetricsF(editor_->font()).lineSpacing());
    }

    const QMargins margins = editor_->contentsMargins();
    const int top_doc_margin = static_cast<int>(std::ceil(editor_->document()->documentMargin()));
    const int content_px = static_cast<int>(std::ceil(blocks_px))
        + top_doc_margin + margins.top() + margins.bottom() + 2;
    const int target_h = std::clamp(content_px, kMinEditorHeight, kMaxEditorHeight);

    if (editor_->height() != target_h ||
        editor_->minimumHeight() != target_h ||
        editor_->maximumHeight() != target_h) {
        editor_->setFixedHeight(target_h);
        updateGeometry();
    }

    syncing_height_ = false;
}

bool CodeBlockWidget::eventFilter(QObject* watched, QEvent* event) {
    if (watched == editor_) {
        switch (event->type()) {
        case QEvent::Polish:
        case QEvent::StyleChange:
        case QEvent::FontChange:
            scheduleSyncHeight();
            break;
        case QEvent::Resize:
            syncHeight();
            break;
        default:
            break;
        }
    }
    return QFrame::eventFilter(watched, event);
}

void CodeBlockWidget::showEvent(QShowEvent* event) {
    QFrame::showEvent(event);
    scheduleSyncHeight();
}

void CodeBlockWidget::resizeEvent(QResizeEvent* event) {
    QFrame::resizeEvent(event);
    scheduleSyncHeight();
}

void CodeBlockWidget::applyTheme() {
    const auto& pal = theme_->palette();

    setStyleSheet(QStringLiteral(R"(
        #codeBlockCard {
            background-color: %1;
            border: 1px solid %2;
            border-radius: 10px;
        }
    )").arg(pal.surfaceBg.name(), pal.borderSubtle.name()));

    header_->setStyleSheet(QStringLiteral(
        "background-color: %1; border-top-left-radius: 10px; border-top-right-radius: 10px; "
        "border-bottom: 1px solid %2;"
    ).arg(pal.elevatedBg.name(), pal.borderSubtle.name()));

    lang_label_->setStyleSheet(QStringLiteral(
        "background: transparent; border: none; font-family: monospace; font-size: 11px; font-weight: 600; color: %1;"
    ).arg(pal.textMuted.name()));

    copy_btn_->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            background: transparent;
            color: %1;
            border: none;
            border-radius: 6px;
            padding: 0 8px;
            font-size: 11px;
            font-weight: 500;
        }
        QPushButton:hover {
            background-color: %2;
            color: %3;
        }
    )").arg(pal.textSecondary.name(), pal.hoverBg.name(), pal.textPrimary.name()));

    editor_->setStyleSheet(QStringLiteral(R"(
        QPlainTextEdit {
            background-color: transparent;
            color: %1;
            padding: 8px 10px;
            font-family: "JetBrains Mono", "Fira Code", monospace;
            font-size: 13px;
            selection-background-color: %2;
        }
    )").arg(pal.textPrimary.name(), ThemeManager::withAlpha(pal.accent, 0.35).name(QColor::HexArgb)));

    if (highlighter_) {
        highlighter_->rebuildRules();
        highlighter_->rehighlight();
    }
    scheduleSyncHeight();
}

} // namespace ciel::studio
