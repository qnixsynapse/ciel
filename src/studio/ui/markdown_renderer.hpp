#pragma once

#include "ui/theme_manager.hpp"

#include <QString>
#include <QUrl>
#include <QVector>

namespace ciel::studio {

struct MarkdownSegment {
    bool isCode = false;
    QString language;
    QString content;
};

class MarkdownRenderer {
public:
    [[nodiscard]] static QVector<MarkdownSegment> splitBlocks(const QString& markdown);
    [[nodiscard]] static QString toHtmlFragment(const QString& markdown, bool withStreamingCursor = false);
    [[nodiscard]] static QString toHtml(const QString& markdown, const ThemePalette& pal);
    [[nodiscard]] static QString toRichTextFragment(const QString& markdown, const ThemePalette& pal);
    [[nodiscard]] static QString toRichTextHtml(const QString& markdown, const ThemePalette& pal);
    [[nodiscard]] static QString buildDocumentShell(const ThemePalette& pal);
    [[nodiscard]] static QString buildThemeCss(const ThemePalette& pal);
    [[nodiscard]] static QString buildRichTextCss(const ThemePalette& pal);
    [[nodiscard]] static QUrl katexBaseUrl();
};

} // namespace ciel::studio
