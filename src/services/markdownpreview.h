#pragma once

#include <QString>

const QString &markdownSvgMarkerToken();
void warmMarkdownMathFonts();

QString renderMarkdownPreview(const QString &markdown, bool lightTheme, const QString &path);
QString renderHtmlPreview(const QString &html, bool lightTheme, const QString &path);
