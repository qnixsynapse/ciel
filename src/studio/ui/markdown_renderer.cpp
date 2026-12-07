#include "ui/markdown_renderer.hpp"

#include <md4c-html.h>

#include <QCoreApplication>
#include <QDir>
#include <QRegularExpression>
#include <QStringList>

namespace ciel::studio {

namespace {

// Convert \[...\] and \(...\) delimiters to $$...$$ and $...$ outside of code fences/spans
QString normalizeLatexDelimiters(const QString& markdown) {
    QString out;
    out.reserve(markdown.size() + 32);
    const qsizetype n = markdown.size();
    bool in_fence = false;
    bool in_inline_code = false;

    for (qsizetype i = 0; i < n; ++i) {
        if (!in_inline_code && i + 2 < n && markdown[i] == '`' && markdown[i + 1] == '`' && markdown[i + 2] == '`') {
            in_fence = !in_fence;
            out += QStringLiteral("```");
            i += 2;
            continue;
        }
        if (!in_fence && markdown[i] == '`') {
            in_inline_code = !in_inline_code;
            out += '`';
            continue;
        }
        if (!in_fence && !in_inline_code && markdown[i] == '\\' && i + 1 < n) {
            const QChar next = markdown[i + 1];
            if (next == '[' || next == ']') {
                out += QStringLiteral("$$");
                ++i;
                continue;
            }
            if (next == '(' || next == ')') {
                out += '$';
                ++i;
                continue;
            }
        }
        out += markdown[i];
    }
    return out;
}

QString injectStreamingCursor(QString html) {
    static const QString kCursor = QStringLiteral("<span id=\"ciel-orb-cursor\">&#8203;</span>");
    // Place cursor inside the last block element so it sits inline with the final text
    static const QRegularExpression re_last_close(
        QStringLiteral(R"((</(?:p|li|h[1-6]|blockquote|td|th|code|pre)>)\s*$)")
    );
    const auto m = re_last_close.match(html);
    if (m.hasMatch()) {
        html.insert(m.capturedStart(1), kCursor);
        return html;
    }
    return html + kCursor;
}

} // namespace

QUrl MarkdownRenderer::katexBaseUrl() {
    const QStringList candidates = {
        QCoreApplication::applicationDirPath() + QStringLiteral("/katex_res"),
        QCoreApplication::applicationDirPath() + QStringLiteral("/../share/ciel-studio/katex_res"),
        QStringLiteral(CIEL_KATEX_DIR),
    };
    for (const QString& dir : candidates) {
        if (QDir(dir).exists()) {
            return QUrl::fromLocalFile(dir + QLatin1Char('/'));
        }
    }
    return {};
}

QVector<MarkdownSegment> MarkdownRenderer::splitBlocks(const QString& markdown) {
    QVector<MarkdownSegment> out;
    QString normalized = markdown;
    normalized.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    const QStringList lines = normalized.split(QLatin1Char('\n'));

    bool in_code = false;
    QString code_lang;
    QString code_buf;
    QString prose_buf;

    auto flushProse = [&]() {
        if (!prose_buf.trimmed().isEmpty()) {
            out.push_back({false, {}, prose_buf});
        }
        prose_buf.clear();
    };

    for (const QString& line : lines) {
        const QString trimmed = line.trimmed();
        if (in_code) {
            if (trimmed.startsWith(QStringLiteral("```"))) {
                out.push_back({true, code_lang, code_buf});
                in_code = false;
                code_lang.clear();
                code_buf.clear();
            } else {
                if (!code_buf.isEmpty()) code_buf += QLatin1Char('\n');
                code_buf += line;
            }
            continue;
        }
        if (trimmed.startsWith(QStringLiteral("```"))) {
            flushProse();
            in_code = true;
            code_lang = trimmed.mid(3).trimmed();
            code_buf.clear();
            continue;
        }
        if (!prose_buf.isEmpty()) prose_buf += QLatin1Char('\n');
        prose_buf += line;
    }

    if (in_code) {
        out.push_back({true, code_lang, code_buf});
    } else {
        flushProse();
    }
    return out;
}

QString MarkdownRenderer::toHtmlFragment(const QString& markdown, bool withStreamingCursor) {
    const QString normalized = normalizeLatexDelimiters(markdown);
    const QByteArray utf8 = normalized.toUtf8();

    QByteArray raw_html;
    raw_html.reserve(utf8.size() * 2 + 128);

    auto append_cb = [](const MD_CHAR* text, MD_SIZE size, void* userdata) {
        auto* buf = static_cast<QByteArray*>(userdata);
        buf->append(text, static_cast<qsizetype>(size));
    };

    const unsigned flags = MD_DIALECT_GITHUB | MD_FLAG_LATEXMATHSPANS;
    md_html(utf8.constData(), static_cast<MD_SIZE>(utf8.size()), append_cb, &raw_html, flags, 0);

    QString html = QString::fromUtf8(raw_html);
    if (withStreamingCursor) {
        html = injectStreamingCursor(std::move(html));
    }
    return html;
}

QString MarkdownRenderer::buildThemeCss(const ThemePalette& pal) {
    return QStringLiteral(R"(
        html, body {
            margin: 0;
            padding: 0;
            height: auto;
            min-height: 0;
            background: transparent;
            color: %1;
            font-family: "Inter", "Noto Sans", "Segoe UI", sans-serif;
            font-size: 15px;
            line-height: 1.58;
            overflow: hidden;
            word-wrap: break-word;
        }
        #content > *:first-child { margin-top: 0; }
        #content > *:last-child { margin-bottom: 0; }
        p { margin: 6px 0; }
        h1, h2, h3, h4, h5, h6 {
            color: %1;
            font-weight: 600;
            margin: 14px 0 6px 0;
            line-height: 1.3;
        }
        h1 { font-size: 21px; }
        h2 { font-size: 18px; }
        h3 { font-size: 16px; }
        h4, h5, h6 { font-size: 15px; }
        a { color: %2; text-decoration: none; }
        a:hover { text-decoration: underline; }
        ul, ol { margin: 6px 0 8px 0; padding-left: 22px; }
        li { margin: 3px 0; }
        blockquote {
            margin: 8px 0;
            padding: 2px 0 2px 12px;
            border-left: 3px solid %2;
            color: %3;
        }
        code {
            background-color: %4;
            color: %1;
            font-family: "JetBrains Mono", "Fira Code", monospace;
            font-size: 13px;
            padding: 1px 5px;
            border-radius: 5px;
        }
        pre {
            margin: 8px 0;
            padding: 10px 12px;
            background-color: %4;
            border: 1px solid %5;
            border-radius: 8px;
            overflow-x: auto;
        }
        pre code {
            background: transparent;
            padding: 0;
            border-radius: 0;
            font-size: 13px;
            line-height: 1.48;
        }
        table {
            border-collapse: collapse;
            margin: 10px 0;
            width: auto;
        }
        th, td {
            border-bottom: 1px solid %5;
            padding: 6px 12px;
            text-align: left;
        }
        th {
            border-bottom-color: %6;
            font-weight: 600;
        }
        hr {
            border: none;
            border-top: 1px solid %5;
            margin: 12px 0;
        }
        .katex-display {
            margin: 10px 0;
            padding: 10px 14px;
            background-color: %4;
            border-radius: 8px;
            overflow-x: auto;
            overflow-y: hidden;
        }
        .katex { font-size: 1.06em; }
        #ciel-orb-cursor {
            display: inline-block;
            width: 1px;
            height: 1em;
            vertical-align: text-bottom;
        }
    )").arg(
        pal.textPrimary.name(),
        pal.accent.name(),
        pal.textSecondary.name(),
        pal.surfaceBg.name(),
        pal.borderSubtle.name(),
        pal.border.name()
    );
}

QString MarkdownRenderer::buildDocumentShell(const ThemePalette& pal) {
    return QStringLiteral(R"(<!DOCTYPE html>
<html>
<head>
<meta charset="utf-8" />
<link rel="stylesheet" href="katex.min.css" />
<style id="ciel-theme-css">%1</style>
<script src="katex.min.js"></script>
</head>
<body>
<div id="content"></div>
<script>
window.setCielThemeCss = function(css) {
    var el = document.getElementById('ciel-theme-css');
    if (el) el.textContent = css;
};
window.renderCielContent = function(html) {
    var root = document.getElementById('content');
    if (!root) return null;
    root.innerHTML = html;
    if (typeof katex !== 'undefined') {
        var eqs = root.querySelectorAll('x-equation');
        for (var i = 0; i < eqs.length; i++) {
            var eq = eqs[i];
            var isDisplay = (eq.getAttribute('type') === 'display');
            var tex = eq.textContent || '';
            try {
                katex.render(tex, eq, { displayMode: isDisplay, throwOnError: false });
            } catch (e) {
                eq.textContent = tex;
            }
        }
    }
    var cur = document.getElementById('ciel-orb-cursor');
    var cx = -1, cy = -1;
    if (cur) {
        var r = cur.getBoundingClientRect();
        cx = r.right;
        cy = r.top + r.height * 0.5;
    }
    var h = Math.ceil(root.getBoundingClientRect().height);
    return { h: h, cx: cx, cy: cy };
};
</script>
</body>
</html>)").arg(buildThemeCss(pal));
}

QString MarkdownRenderer::toHtml(const QString& markdown, const ThemePalette& pal) {
    return QStringLiteral("<div style='color: %1; font-size: 15px;'>%2</div>")
        .arg(pal.textPrimary.name(), toHtmlFragment(markdown, false));
}

} // namespace ciel::studio
