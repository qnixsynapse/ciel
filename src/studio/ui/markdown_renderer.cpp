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
    static const QString kCursor = QStringLiteral("<span id=\"ciel-orb-cursor\"></span>");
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
            display: inline-flex;
            align-items: center;
            justify-content: center;
            width: 22px;
            height: 22px;
            vertical-align: middle;
            margin-left: 4px;
        }
    )").arg(
        pal.textPrimary.name(),
        pal.accentFg.name(),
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
window._cielOrbTheme = { accent: '%2', isDark: %3 };
window.setCielOrbTheme = function(accent, isDark) {
    window._cielOrbTheme = { accent: accent, isDark: !!isDark };
};
(function() {
    var CSS_SIZE = 22;
    var canvas = document.createElement('canvas');
    canvas.id = 'ciel-orb-canvas';
    canvas.style.width = CSS_SIZE + 'px';
    canvas.style.height = CSS_SIZE + 'px';
    canvas.style.display = 'block';
    canvas.style.pointerEvents = 'none';
    window._cielOrbCanvas = canvas;

    var st = {
        rafId: 0,
        lastTs: 0,
        lastChunkTs: 0,
        tpsEma: 12.0,
        phase: 0.0,
        tokenPulse: 0.0,
        bounceY: 0.0,
        bounceVy: 0.0,
        blinkTimer: 2.2,
        blinkAmt: 0.0,
        doubleBlink: false,
        causal: new Float32Array(10),
        ffn: new Float32Array(12),
        ffnTimer: 0.08
    };

    function hexToRgb(hex) {
        var m = /^#?([a-f\d]{2})([a-f\d]{2})([a-f\d]{2})$/i.exec(hex || '#3daee9');
        if (!m) return [61, 174, 233];
        return [parseInt(m[1], 16), parseInt(m[2], 16), parseInt(m[3], 16)];
    }

    function rgba(rgb, a) {
        return 'rgba(' + rgb[0] + ',' + rgb[1] + ',' + rgb[2] + ',' + Math.max(0, Math.min(1, a)).toFixed(3) + ')';
    }

    function lighten(rgb, f) {
        return [
            Math.min(255, Math.round(rgb[0] + (255 - rgb[0]) * f)),
            Math.min(255, Math.round(rgb[1] + (255 - rgb[1]) * f)),
            Math.min(255, Math.round(rgb[2] + (255 - rgb[2]) * f))
        ];
    }

    window.cielOrbPulse = function(tpsHint) {
        var now = performance.now();
        if (typeof tpsHint === 'number' && tpsHint > 0.1) {
            var clampedHint = Math.min(240.0, Math.max(0.5, tpsHint));
            st.tpsEma = st.tpsEma > 0.1 ? (st.tpsEma * 0.65 + clampedHint * 0.35) : clampedHint;
        } else if (st.lastChunkTs > 0) {
            var dt = Math.max(0.008, (now - st.lastChunkTs) * 0.001);
            var inst = Math.min(140.0, 1.0 / dt);
            st.tpsEma = st.tpsEma * 0.72 + inst * 0.28;
        }
        st.lastChunkTs = now;
        st.tokenPulse = 1.0;
        st.bounceVy = -28.0;
    };

    function drawFrame(ts) {
        if (!canvas.isConnected) {
            st.rafId = 0;
            st.lastTs = 0;
            return;
        }
        if (st.lastTs === 0) st.lastTs = ts;
        var dt = Math.min(0.05, Math.max(0.001, (ts - st.lastTs) * 0.001));
        st.lastTs = ts;

        var sinceChunk = st.lastChunkTs > 0 ? (ts - st.lastChunkTs) * 0.001 : 0.0;
        if (sinceChunk > 0.12) {
            st.tpsEma *= Math.exp(-3.5 * dt);
        }

        var speedBoost = Math.min(st.tpsEma * 0.045, 4.5);
        st.phase += dt * (2.8 + speedBoost);
        st.tokenPulse *= Math.exp(-12.0 * dt);

        var springF = -220.0 * st.bounceY - 22.0 * st.bounceVy;
        st.bounceVy += springF * dt;
        st.bounceY = Math.max(-3.0, Math.min(3.0, st.bounceY + st.bounceVy * dt));

        st.blinkTimer -= dt;
        if (st.blinkTimer <= 0) {
            st.blinkAmt = 1.0;
            if (!st.doubleBlink && Math.random() < 0.28) {
                st.doubleBlink = true;
                st.blinkTimer = 0.18;
            } else {
                st.doubleBlink = false;
                st.blinkTimer = 1.9 + Math.random() * 2.8;
            }
        }
        st.blinkAmt *= Math.exp(-18.0 * dt);

        var fireRate = Math.min(st.tpsEma / 18.0, 4.5);
        for (var i = 0; i < st.causal.length; i++) st.causal[i] *= Math.exp(-6.0 * dt);
        for (var j = 0; j < st.ffn.length; j++) st.ffn[j] *= Math.exp(-7.5 * dt);
        if (fireRate > 0.05) {
            st.ffnTimer -= dt * fireRate;
            if (st.ffnTimer <= 0) {
                st.ffnTimer = 0.055 + Math.random() * 0.06;
                st.causal[Math.floor(Math.random() * 10)] = 0.75 + Math.random() * 0.25;
                st.ffn[Math.floor(Math.random() * 3)] = 0.9;
                st.ffn[3 + Math.floor(Math.random() * 6)] = 1.0;
                st.ffn[9 + Math.floor(Math.random() * 3)] = 0.85;
            }
        }

        var dpr = window.devicePixelRatio || 1;
        var targetW = Math.round(CSS_SIZE * dpr);
        if (canvas.width !== targetW || canvas.height !== targetW) {
            canvas.width = targetW;
            canvas.height = targetW;
        }

        var ctx = canvas.getContext('2d');
        if (!ctx) return;
        ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
        ctx.clearRect(0, 0, CSS_SIZE, CSS_SIZE);

        var theme = window._cielOrbTheme || { accent: '#3daee9', isDark: true };
        var rgb = hexToRgb(theme.accent);
        var bright = lighten(rgb, 0.45);
        var R = 7.0 + 1.8 * st.tokenPulse;
        var cx = CSS_SIZE * 0.5;
        var cy = CSS_SIZE * 0.5 + st.bounceY * 0.55;

        ctx.save();
        ctx.translate(cx, cy);

        // Aura
        var aura = ctx.createRadialGradient(0, 0, R * 0.2, 0, 0, R * 1.45);
        aura.addColorStop(0, rgba(rgb, 0.30));
        aura.addColorStop(1, rgba(rgb, 0.0));
        ctx.fillStyle = aura;
        ctx.beginPath();
        ctx.arc(0, 0, R * 1.45, 0, Math.PI * 2);
        ctx.fill();

        // Spherical obsidian visor
        var shell = ctx.createRadialGradient(-R * 0.34, -R * 0.38, R * 0.1, 0, 0, R);
        shell.addColorStop(0.0, theme.isDark ? 'rgb(71,85,105)' : 'rgb(51,65,85)');
        shell.addColorStop(0.35, 'rgb(30,41,59)');
        shell.addColorStop(0.80, 'rgb(9,13,22)');
        shell.addColorStop(1.0, 'rgb(2,6,23)');
        ctx.fillStyle = shell;
        ctx.beginPath();
        ctx.arc(0, 0, R, 0, Math.PI * 2);
        ctx.fill();

        // Clip interior circuits
        ctx.save();
        ctx.beginPath();
        ctx.arc(0, 0, R * 0.94, 0, Math.PI * 2);
        ctx.clip();

        // Top 4x4 lower-triangular causal attention
        var idx = 0;
        var cell = R * 0.135;
        var gap = R * 0.055;
        for (var row = 0; row < 4; row++) {
            for (var col = 0; col <= row; col++) {
                var act = st.causal[idx++];
                var gx = -R * 0.28 + col * (cell + gap);
                var gy = -R * 0.68 + row * (cell + gap);
                ctx.fillStyle = rgba(bright, 0.14 + act * 0.78);
                ctx.fillRect(gx, gy, cell, cell);
            }
        }

        // Bottom 3->6->3 FFN nodes
        for (var k = 0; k < 6; k++) {
            var nx = (k - 2.5) * R * 0.22;
            var ny = R * 0.56 + Math.abs(k - 2.5) * R * 0.04;
            var fact = st.ffn[3 + k];
            ctx.fillStyle = fact > 0.4 ? '#ffffff' : rgba(bright, 0.28 + fact * 0.65);
            ctx.beginPath();
            ctx.arc(nx, ny, R * 0.065, 0, Math.PI * 2);
            ctx.fill();
        }

        // Eyes (looking slightly down-left during streaming)
        var ex = -0.28 * R * 0.24;
        var ey = 0.22 * R * 0.18;
        var eyeW = R * 0.23;
        var eyeH = Math.max(0.7, R * 0.30 * (1.0 - st.blinkAmt * 0.9));
        var eyeSep = R * 0.31;
        ctx.fillStyle = 'rgba(2,6,23,0.78)';
        ctx.beginPath();
        ctx.ellipse(ex, ey, R * 0.58, R * 0.24, 0, 0, Math.PI * 2);
        ctx.fill();

        ctx.fillStyle = '#ffffff';
        for (var s = -1; s <= 1; s += 2) {
            var x0 = ex + s * eyeSep - eyeW * 0.5;
            var y0 = ey - eyeH * 0.5;
            var rad = Math.min(eyeW, eyeH) * 0.48;
            ctx.beginPath();
            ctx.roundRect(x0, y0, eyeW, eyeH, rad);
            ctx.fill();
        }
        ctx.restore();

        // Specular & rim
        ctx.strokeStyle = 'rgba(255,255,255,0.28)';
        ctx.lineWidth = Math.max(0.8, R * 0.07);
        ctx.lineCap = 'round';
        ctx.beginPath();
        ctx.arc(0, 0, R * 0.78, Math.PI * 1.15, Math.PI * 1.48);
        ctx.stroke();

        ctx.strokeStyle = theme.isDark ? rgba(bright, 0.58) : 'rgba(15,23,42,0.55)';
        ctx.lineWidth = Math.max(0.8, R * 0.075);
        ctx.beginPath();
        ctx.arc(0, 0, R - ctx.lineWidth * 0.5, 0, Math.PI * 2);
        ctx.stroke();

        ctx.restore();
        st.rafId = window.requestAnimationFrame(drawFrame);
    }

    window._cielOrbStart = function() {
        if (!st.rafId) {
            st.lastTs = 0;
            st.rafId = window.requestAnimationFrame(drawFrame);
        }
    };
    window._cielOrbStop = function() {
        if (st.rafId) {
            window.cancelAnimationFrame(st.rafId);
            st.rafId = 0;
            st.lastTs = 0;
        }
    };
})();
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
        if (window._cielOrbCanvas) {
            cur.appendChild(window._cielOrbCanvas);
            window._cielOrbStart();
        }
        var r = cur.getBoundingClientRect();
        cx = r.right;
        cy = r.top + r.height * 0.5;
    } else if (window._cielOrbStop) {
        window._cielOrbStop();
    }
    var h = Math.ceil(root.getBoundingClientRect().height);
    return { h: h, cx: cx, cy: cy };
};
</script>
</body>
</html>)").arg(buildThemeCss(pal), pal.accent.name(), pal.mode == ThemeMode::Dark ? QStringLiteral("true") : QStringLiteral("false"));
}

QString MarkdownRenderer::toHtml(const QString& markdown, const ThemePalette& pal) {
    return QStringLiteral("<div style='color: %1; font-size: 15px;'>%2</div>")
        .arg(pal.textPrimary.name(), toHtmlFragment(markdown, false));
}

QString MarkdownRenderer::buildRichTextCss(const ThemePalette& pal) {
    const QString link_color = (pal.mode == ThemeMode::Dark ? pal.accent.lighter(125) : pal.accent.darker(115)).name();
    return QStringLiteral(R"(
        body {
            color: %1;
            font-family: "Inter", "Noto Sans", "Segoe UI", sans-serif;
            font-size: 13px;
        }
        p { margin: 5px 0; }
        h1, h2, h3, h4, h5, h6 {
            color: %1;
            font-weight: 600;
            margin: 10px 0 4px 0;
        }
        h1 { font-size: 18px; }
        h2 { font-size: 16px; }
        h3 { font-size: 14px; }
        h4, h5, h6 { font-size: 13px; }
        a { color: %2; text-decoration: none; }
        ul, ol { margin: 4px 0 6px 0; }
        li { margin: 2px 0; }
        code {
            background-color: %4;
            color: %1;
            font-family: "JetBrains Mono", "Fira Code", monospace;
            font-size: 12px;
        }
        pre {
            margin: 0;
            font-family: "JetBrains Mono", "Fira Code", monospace;
            font-size: 12px;
            color: %1;
        }
        del, s {
            text-decoration: line-through;
            color: %3;
        }
        table {
            border-collapse: collapse;
            margin: 6px 0;
        }
        th {
            font-weight: 600;
            text-align: left;
            padding: 4px 8px;
            border-bottom: 1px solid %6;
            color: %1;
        }
        td {
            padding: 4px 8px;
            border-bottom: 1px solid %5;
            color: %1;
        }
        hr {
            border: none;
            border-top: 1px solid %5;
            margin: 8px 0;
        }
    )").arg(
        pal.textPrimary.name(),
        link_color,
        pal.textSecondary.name(),
        pal.surfaceBg.name(),
        pal.borderSubtle.name(),
        pal.border.name()
    );
}

QString MarkdownRenderer::toRichTextFragment(const QString& markdown, const ThemePalette& pal) {
    QString html = toHtmlFragment(markdown, false);

    // Wrap fenced <pre> blocks in a styled single-cell table so QTextBrowser draws
    // a clean padded background box with a subtle border.
    const QString code_box_bg = pal.surfaceBg.name();
    const QString code_box_border = pal.borderSubtle.name();
    static const QRegularExpression re_pre(
        QStringLiteral(R"(<pre>(.*?)</pre>)"),
        QRegularExpression::DotMatchesEverythingOption
    );
    html.replace(re_pre,
        QStringLiteral(
            "<table width=\"100%\" cellspacing=\"0\" cellpadding=\"8\" "
            "style=\"background-color:%1; border:1px solid %2; margin:6px 0;\">"
            "<tr><td style=\"border:none; padding:6px 10px;\"><pre>\\1</pre></td></tr></table>"
        ).arg(code_box_bg, code_box_border));

    // Wrap <blockquote> in a two-column table so QTextBrowser renders a crisp left accent bar.
    static const QRegularExpression re_bq(
        QStringLiteral(R"(<blockquote>(.*?)</blockquote>)"),
        QRegularExpression::DotMatchesEverythingOption
    );
    html.replace(re_bq,
        QStringLiteral(
            "<table width=\"100%\" cellspacing=\"0\" cellpadding=\"0\" style=\"margin:5px 0;\">"
            "<tr><td width=\"3\" style=\"background-color:%1; border:none; padding:0;\"></td>"
            "<td style=\"border:none; padding:2px 0 2px 10px; color:%2;\">\\1</td></tr></table>"
        ).arg(pal.accent.name(), pal.textSecondary.name()));

    // Make <x-equation> spans legible in QTextBrowser (no JS/KaTeX).
    static const QRegularExpression re_eq_display(
        QStringLiteral(R"(<x-equation type="display">(.*?)</x-equation>)"),
        QRegularExpression::DotMatchesEverythingOption
    );
    html.replace(re_eq_display,
        QStringLiteral(
            "<table width=\"100%\" cellspacing=\"0\" cellpadding=\"6\" "
            "style=\"background-color:%1; margin:5px 0;\">"
            "<tr><td style=\"border:none; font-family:'JetBrains Mono','Fira Code',monospace; "
            "font-size:12px; color:%2;\">\\1</td></tr></table>"
        ).arg(code_box_bg, pal.textPrimary.name()));

    static const QRegularExpression re_eq_inline(
        QStringLiteral(R"(<x-equation>(.*?)</x-equation>)"),
        QRegularExpression::DotMatchesEverythingOption
    );
    html.replace(re_eq_inline,
        QStringLiteral("<code style=\"font-style:italic;\">\\1</code>"));

    return html;
}

QString MarkdownRenderer::toRichTextHtml(const QString& markdown, const ThemePalette& pal) {
    return QStringLiteral("<html><head><style>%1</style></head><body>%2</body></html>")
        .arg(buildRichTextCss(pal), toRichTextFragment(markdown, pal));
}

} // namespace ciel::studio
