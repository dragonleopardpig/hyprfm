#include "markdownpreview.h"

#include <QBuffer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QMutexLocker>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QSvgRenderer>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextDocumentFragment>
#include <QUrl>
#include <QUuid>
#include <QXmlStreamReader>

#ifdef HYPRFM_MARKDOWN_MATH
#include "outlinesvg.h"

#include <QFontDatabase>
#include <QFontMetricsF>
#include <QImage>
#include <QtMath>
#include <jkqtmathtext/jkqtmathtext.h>
#endif

const QString &markdownSvgMarkerToken()
{
    static const QString *token = new QString(QUuid::createUuid().toString(QUuid::Id128));
    return *token;
}

namespace {

#ifdef HYPRFM_MARKDOWN_MATH
QMutex &mathFontMutex()
{
    static auto *mutex = new QMutex;
    return *mutex;
}

const QSet<QString> &cachedFontFamilies()
{
    static auto *families = []() {
        const QStringList list = QFontDatabase::families();
        return new QSet<QString>(list.cbegin(), list.cend());
    }();
    return *families;
}
#endif

} // namespace

void warmMarkdownMathFonts()
{
#ifdef HYPRFM_MARKDOWN_MATH
    QMutexLocker locker(&mathFontMutex());
    static bool warmed = false;
    if (warmed)
        return;
    warmed = true;
    JKQTMathText math;
    math.useXITS();
    Q_UNUSED(cachedFontFamilies());
#endif
}

namespace {

QString md4cHtml(const QString &markdown)
{
    static const auto *md2html = new QString(QStandardPaths::findExecutable(QStringLiteral("md2html")));
    if (!md2html->isEmpty()) {
        QProcess proc;
        proc.start(*md2html, {QStringLiteral("--github")});
        if (proc.waitForStarted(2000)) {
            proc.write(markdown.toUtf8());
            proc.closeWriteChannel();
            if (proc.waitForFinished(5000) && proc.exitStatus() == QProcess::NormalExit
                && proc.exitCode() == 0) {
                return QString::fromUtf8(proc.readAllStandardOutput());
            }
            if (proc.state() != QProcess::NotRunning) {
                proc.kill();
                proc.waitForFinished(1000);
            }
        }
    }

    return {};
}

// md2html escapes code verbatim. Decode a single layer so that entities within
// the SVG itself, such as &amp; in a label, stay intact.
QString unescapeCode(QString code)
{
    return code.replace(QStringLiteral("&quot;"), QStringLiteral("\""))
        .replace(QStringLiteral("&#39;"), QStringLiteral("'"))
        .replace(QStringLiteral("&lt;"), QStringLiteral("<"))
        .replace(QStringLiteral("&gt;"), QStringLiteral(">"))
        .replace(QStringLiteral("&amp;"), QStringLiteral("&"));
}

QString svgDataUrl(const QByteArray &svg, const QSize &size, qreal xHeight = 0, qreal descent = 0)
{
    return QStringLiteral("data:image/svg+xml;base64,%1#hyprfm-svg,%2,%3,%4,%5,%6")
        .arg(QString::fromLatin1(svg.toBase64())).arg(size.width()).arg(size.height())
        .arg(xHeight).arg(descent).arg(markdownSvgMarkerToken());
}

QString imageTag(const QString &source, const QString &description)
{
    return QStringLiteral("<img src=\"%1\" alt=\"%2\">").arg(source, description.toHtmlEscaped());
}

QString diagramUrl(const QString &source)
{
    if (source.size() > 128 * 1024)
        return {};

    // Permit self-contained SVG geometry. Qt's SVG loader also understands
    // embedded images and references, which a Markdown preview must not load.
    static const auto *elements = new QSet<QString>{
        QStringLiteral("svg"), QStringLiteral("title"), QStringLiteral("desc"),
        QStringLiteral("defs"), QStringLiteral("g"), QStringLiteral("path"),
        QStringLiteral("rect"), QStringLiteral("circle"), QStringLiteral("ellipse"),
        QStringLiteral("line"), QStringLiteral("polyline"), QStringLiteral("polygon"),
        QStringLiteral("text"), QStringLiteral("tspan"), QStringLiteral("use"),
        QStringLiteral("symbol"), QStringLiteral("clipPath"), QStringLiteral("mask"),
        QStringLiteral("linearGradient"), QStringLiteral("radialGradient"), QStringLiteral("stop"),
        QStringLiteral("marker"), QStringLiteral("pattern")
    };
    static const auto *externalUrl = new QRegularExpression(
        QStringLiteral(R"(url\s*\(\s*['"]?\s*[^#'"\s]|\\|/\*)"),
        QRegularExpression::CaseInsensitiveOption);
    QXmlStreamReader xml(source.trimmed());
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isDTD() || xml.isEntityReference() || xml.isProcessingInstruction())
            return {};
        if (!xml.isStartElement())
            continue;
        if (!elements->contains(xml.name().toString()))
            return {};
        for (const auto &attribute : xml.attributes()) {
            const auto attrName = attribute.name();
            if (((attrName == QLatin1String("href") || attrName == QLatin1String("xlink:href"))
                 && !attribute.value().startsWith(u'#'))
                || externalUrl->matchView(attribute.value()).hasMatch()) {
                return {};
            }
        }
    }
    if (xml.hasError())
        return {};

    const QByteArray svg = source.trimmed().toUtf8();
    QSvgRenderer renderer(svg);
    const QSize size = renderer.defaultSize();
    if (!renderer.isValid() || size.isEmpty() || size.width() > 4096 || size.height() > 4096)
        return {};
    return svgDataUrl(svg, size);
}

struct Equation
{
    QString source;
    QString original;
    bool display;
};

QString equationImage(const Equation &equation, bool lightTheme)
{
#ifdef HYPRFM_MARKDOWN_MATH
    // Bound work on the preview thread, including malformed or partial input.
    if (equation.source.size() > 4096 || equation.source.count(u'{') > 256)
        return {};

    JKQTMathText math;
    {
        QMutexLocker locker(&mathFontMutex());
        math.useXITS();
    }
    // Match Sioyek's note typography. The 10 pt optical master has genuine
    // italic letterforms. The math face supplies operators and symbols.
    const auto encoding = JKQTMathTextFontEncoding::MTFEUnicode;
    const QSet<QString> &families = cachedFontFamilies();
    const QString latinMath = QStringLiteral("Latin Modern Math");
    if (families.contains(latinMath)) {
        math.setFontRomanAndMath(latinMath, encoding);
        math.setFallbackFontSymbols(latinMath, encoding);
        if (families.contains(QStringLiteral("LM Roman 10")))
            math.setFontMathRoman(QStringLiteral("LM Roman 10"), encoding);
    }
    if (families.contains(QStringLiteral("TeX Gyre Chorus")))
        math.setFontCaligraphic(QStringLiteral("TeX Gyre Chorus"), encoding);

    constexpr int em = 48;
    math.setFontSizePixels(equation.display ? 60 : em);
    math.setFontColor(lightTheme ? QColor(Qt::black) : QColor(Qt::white));
    if (!math.parse(equation.source.trimmed(), JKQTMathText::DefaultParser,
                    JKQTMathText::StartWithMathMode) || !math.getErrorList().isEmpty()) {
        return {};
    }

    QImage metrics(1, 1, QImage::Format_ARGB32_Premultiplied);
    QPainter measuring(&metrics);
    const auto dimensions = math.getSizeDetail(measuring);
    constexpr int padding = 2;
    const QSize size(qCeil(dimensions.width) + 2 * padding,
                     qCeil(dimensions.getAscent() + dimensions.getDescent()) + 2 * padding);
    if (size.isEmpty() || size.width() > 8192 || size.height() > 3072)
        return {};

    QByteArray svg;
    QBuffer buffer(&svg);
    buffer.open(QIODevice::WriteOnly);
    OutlineSvg generator(&buffer, size);
    QPainter painter(&generator);
    math.draw(painter, padding, padding + dimensions.getAscent());
    painter.end();

    QFont font(math.getFontMathRoman());
    font.setPixelSize(em);
    const qreal xHeight = QFontMetricsF(font, &metrics).xHeight();
    const qreal descent = equation.display ? 0 : size.height() - padding - dimensions.getAscent();
    const QString image = imageTag(svgDataUrl(svg, size, xHeight, descent), equation.original);
    return equation.display ? QStringLiteral("<br>%1<br>").arg(image) : image;
#else
    Q_UNUSED(equation);
    Q_UNUSED(lightTheme);
    return {};
#endif
}

class MarkdownGraphics
{
public:
    explicit MarkdownGraphics(bool lightTheme)
        : m_lightTheme(lightTheme)
    {
    }

    QString toHtml(const QString &markdown, bool alreadyHtml = false)
    {
        if (alreadyHtml)
            return render(markdown);
        const QString protectedText = protectEquations(markdown);
        const QString html = md4cHtml(protectedText);
        return render(html.isEmpty() ? qtHtml(protectedText) : html);
    }

private:
    QString qtHtml(const QString &markdown) const
    {
        QTextDocument doc;
        doc.setMarkdown(markdown, QTextDocument::MarkdownDialectGitHub);
        // Qt exports inline code as styled spans. Restore code literals using
        // the imported character format before that distinction is lost.
        QList<QPair<QTextCursor, QString>> codeSpans;
        if (!m_equations.isEmpty()) {
            for (auto block = doc.begin(); block.isValid(); block = block.next()) {
                for (auto it = block.begin(); !it.atEnd(); ++it) {
                    const auto fragment = it.fragment();
                    if (!fragment.charFormat().fontFixedPitch() || !fragment.text().contains(m_prefix))
                        continue;
                    QTextCursor cursor(&doc);
                    cursor.setPosition(fragment.position());
                    cursor.setPosition(fragment.position() + fragment.length(), QTextCursor::KeepAnchor);
                    codeSpans.append({cursor, restoreEquations(fragment.text(), false)});
                }
            }
        }
        for (auto &[cursor, text] : codeSpans)
            cursor.insertText(text);

        // The body tag pins a font and size that would override preview zoom.
        const QString html = doc.toHtml();
        const qsizetype body = html.indexOf(QLatin1String("<body"));
        const qsizetype start = body < 0 ? -1 : html.indexOf(QLatin1Char('>'), body);
        const qsizetype end = html.lastIndexOf(QLatin1String("</body>"));
        return start < 0 || end < start ? html : html.mid(start + 1, end - start - 1);
    }

    QString protectEquations(const QString &markdown)
    {
#ifndef HYPRFM_MARKDOWN_MATH
        return markdown;
#else
        // Keep TeX punctuation intact through Markdown parsing. The tokens
        // are resolved only in rendered text, with literal source restored in
        // code and HTML tags. Display spans cannot consume a blank line.
        static const QRegularExpression math(QStringLiteral(
            R"((?<![\\$])\$\$((?:(?!\n[ \t\r]*\n)[\s\S])+?)(?<!\\)\$\$(?!\$))"
            R"(|(?<!\\)\\\[((?:(?!\n[ \t\r]*\n)[\s\S])+?)(?<!\\)\\\])"
            R"(|(?<!\\)\\\(([^\n]+?)(?<!\\)\\\))"
            R"(|(?<![\\$])\$(?![\s$])((?:\\.|[^$\n\\])+?)(?<!\s)\$(?![\d$]))"));
        QString protectedText;
        qsizetype pos = 0;
        auto matches = math.globalMatch(markdown);
        while (matches.hasNext() && m_equations.size() < 128) {
            const auto match = matches.next();
            protectedText += QStringView(markdown).mid(pos, match.capturedStart() - pos);
            protectedText += m_prefix + QString::number(m_equations.size()) + u'Z';
            const int capture = match.lastCapturedIndex();
            m_equations.append({match.captured(capture), match.captured(), capture <= 2});
            pos = match.capturedEnd();
        }
        return protectedText + QStringView(markdown).mid(pos);
#endif
    }

    QString render(const QString &html) const
    {
        // Match complete code blocks before their contents so a fenced example
        // stays literal. md2html supplies the language even inside lists and
        // quotes, without us having to parse Markdown block indentation.
        const QRegularExpression markup(QStringLiteral(
            R"re(<!--.*?-->|<pre\b[^>]*>(?:<code class="language-(svg|math|latex)">)?(.*?)(?:</code>)?</pre>)re"
            R"(|(<svg\b[^>]*\s*/>|<svg\b[^>]*>.*?</svg\s*>)|<code\b[^>]*>.*?</code>)"
            R"(|<(?:"[^"]*"|'[^']*'|[^'">])*>|%1(\d+)Z)").arg(m_prefix),
            QRegularExpression::CaseInsensitiveOption | QRegularExpression::DotMatchesEverythingOption);

        QString output;
        qsizetype pos = 0;
        auto matches = markup.globalMatch(html);
        while (matches.hasNext()) {
            const auto match = matches.next();
            output += QStringView(html).mid(pos, match.capturedStart() - pos);
            if (match.hasCaptured(4)) {
                const Equation &equation = m_equations.at(match.captured(4).toInt());
                const QString image = equationImage(equation, m_lightTheme);
                output += image.isEmpty() ? equation.original.toHtmlEscaped() : image;
            } else if (match.hasCaptured(1)) {
                const QString source = unescapeCode(restoreEquations(match.captured(2)));
                QString image;
                if (match.captured(1).compare(QLatin1String("svg"), Qt::CaseInsensitive) == 0) {
                    const QString url = diagramUrl(source);
                    if (!url.isEmpty())
                        image = imageTag(url, QStringLiteral("SVG diagram"));
                } else {
                    image = equationImage({source, source, true}, m_lightTheme);
                }
                output += image.isEmpty() ? restoreEquations(match.captured()) : image;
            } else if (match.hasCaptured(3)) {
                const QString svg = restoreEquations(match.captured(), false);
                const QString url = diagramUrl(svg);
                output += url.isEmpty() ? svg.toHtmlEscaped() : imageTag(url, QStringLiteral("SVG diagram"));
            } else {
                output += restoreEquations(match.captured());
            }
            pos = match.capturedEnd();
        }
        return output + QStringView(html).mid(pos);
    }

    QString restoreEquations(QString text, bool escape = true) const
    {
        if (m_equations.isEmpty() || !text.contains(m_prefix))
            return text;
        auto matches = m_tokens.globalMatch(text);
        qsizetype shift = 0;
        while (matches.hasNext()) {
            const auto match = matches.next();
            const QString &original = m_equations.at(match.captured(1).toInt()).original;
            const QString source = escape ? original.toHtmlEscaped() : original;
            text.replace(match.capturedStart() + shift, match.capturedLength(), source);
            shift += source.size() - match.capturedLength();
        }
        return text;
    }

    const bool m_lightTheme;
    const QString m_prefix = QStringLiteral("HyprfmEquation")
        + QUuid::createUuid().toString(QUuid::Id128) + u'X';
    const QRegularExpression m_tokens{m_prefix + QStringLiteral("(\\d+)Z")};
    QList<Equation> m_equations;
};

// QTextEdit can request images and external stylesheets. Admit local and
// inline images and keep the rest of the document usable offline.
QString decodeHtmlEntities(QString value)
{
    if (!value.contains(u'&'))
        return value.trimmed();
    value.replace(u'<', QStringLiteral("&lt;"));
    value.replace(u'>', QStringLiteral("&gt;"));
    return QTextDocumentFragment::fromHtml(value).toPlainText().trimmed();
}

bool containsUnsafeCss(const QString &css)
{
    static const auto *unsafeCss = new QRegularExpression(
        QStringLiteral(R"(url\s*\(|@import|\\|/\*)"),
        QRegularExpression::CaseInsensitiveOption);
    return unsafeCss->match(css).hasMatch();
}

bool isTagNameChar(QChar ch)
{
    const ushort u = ch.unicode();
    return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z')
        || (u >= '0' && u <= '9') || u == '-' || u == '_' || u == ':';
}

bool isAttrNameChar(QChar ch)
{
    return !ch.isSpace() && ch != u'=' && ch != u'/' && ch != u'>'
        && ch != u'<' && ch != u'"' && ch != u'\'';
}

bool isBlockedRawTag(const QString &lowerName)
{
    return lowerName == QLatin1String("script")
        || lowerName == QLatin1String("iframe")
        || lowerName == QLatin1String("object")
        || lowerName == QLatin1String("audio")
        || lowerName == QLatin1String("video")
        || lowerName == QLatin1String("noscript");
}

bool isBlockedStandaloneTag(const QString &lowerName)
{
    return lowerName == QLatin1String("link")
        || lowerName == QLatin1String("base")
        || lowerName == QLatin1String("embed")
        || lowerName == QLatin1String("meta")
        || lowerName == QLatin1String("form")
        || lowerName == QLatin1String("applet");
}

bool isBlockedAttr(const QString &lowerKey)
{
    return lowerKey == QLatin1String("background")
        || lowerKey == QLatin1String("srcset")
        || lowerKey == QLatin1String("poster")
        || lowerKey == QLatin1String("cite")
        || lowerKey == QLatin1String("action")
        || lowerKey == QLatin1String("formaction")
        || lowerKey.startsWith(QLatin1String("on"));
}

QString resolveAllowedImgSrc(const QString &rawValue, const QString &docPath, bool *dropImage)
{
    *dropImage = false;
    const QString value = decodeHtmlEntities(rawValue);
    if (value.isEmpty())
        return {};

    // Allow trusted SVG diagrams/equations generated by MarkdownGraphics (must carry process nonce).
    if (value.startsWith(QLatin1String("data:image/svg+xml"), Qt::CaseInsensitive)) {
        const QString marker = QStringLiteral("#hyprfm-svg,");
        const qsizetype idx = value.lastIndexOf(marker);
        if (idx > 0) {
            const qsizetype lastComma = value.lastIndexOf(u',');
            if (lastComma > idx && QStringView(value).mid(lastComma + 1) == markdownSvgMarkerToken())
                return value;
        }
        *dropImage = true;
        return {};
    }

    if (value.startsWith(QLatin1String("data:image/"), Qt::CaseInsensitive))
        return value;

    const QUrl url(value);
    const bool relative = url.scheme().isEmpty() && url.authority().isEmpty()
        && !value.startsWith(QLatin1String("//"));
    const bool localFileUrl = url.isLocalFile() && url.host().isEmpty();
    if (!relative && !localFileUrl) {
        *dropImage = true;
        return {};
    }

    if (docPath.isEmpty() || docPath.startsWith(QLatin1String("trash://"), Qt::CaseInsensitive)) {
        // Virtual/trash documents cannot resolve local relative or file:// paths safely.
        *dropImage = true;
        return {};
    }

    const QFileInfo docInfo(docPath);
    const QString baseDir = QDir::cleanPath(docInfo.absolutePath());
    if (baseDir.isEmpty()) {
        *dropImage = true;
        return {};
    }

    QString targetPath;
    if (localFileUrl) {
        targetPath = QDir::cleanPath(url.toLocalFile());
    } else {
        const QString relPath = url.path();
        if (relPath.isEmpty() || relPath.startsWith(u'/')) {
            *dropImage = true;
            return {};
        }
        targetPath = QDir::cleanPath(baseDir + u'/' + relPath);
    }

    const QString basePrefix = baseDir == QLatin1String("/") ? baseDir : (baseDir + u'/');
    if (targetPath != baseDir && !targetPath.startsWith(basePrefix)) {
        *dropImage = true;
        return {};
    }

    const QFileInfo targetInfo(targetPath);
    if (targetInfo.exists() || targetInfo.isSymLink()) {
        const QString canonBase = QFileInfo(baseDir).canonicalFilePath();
        const QString canonTarget = targetInfo.canonicalFilePath();
        if (canonBase.isEmpty() || canonTarget.isEmpty()) {
            *dropImage = true;
            return {};
        }
        const QString canonPrefix = canonBase == QLatin1String("/") ? canonBase : (canonBase + u'/');
        if (!canonTarget.startsWith(canonPrefix) || !QFileInfo(canonTarget).isFile()) {
            *dropImage = true;
            return {};
        }
        if (canonTarget.endsWith(QLatin1String(".svg"), Qt::CaseInsensitive)) {
            if (targetInfo.size() > 128 * 1024) {
                *dropImage = true;
                return {};
            }
            QFile file(canonTarget);
            if (!file.open(QIODevice::ReadOnly)) {
                *dropImage = true;
                return {};
            }
            const QString sanitized = diagramUrl(QString::fromUtf8(file.read(128 * 1024 + 1)));
            if (sanitized.isEmpty()) {
                *dropImage = true;
                return {};
            }
            return sanitized;
        }
    }

    return value;
}

QString offlineHtml(const QString &html, const QString &docPath)
{
    QString clean;
    clean.reserve(html.size());

    const qsizetype n = html.size();
    qsizetype i = 0;
    while (i < n) {
        const qsizetype lt = html.indexOf(u'<', i);
        if (lt < 0) {
            clean += QStringView(html).mid(i);
            break;
        }
        clean += QStringView(html).mid(i, lt - i);

        // Comment: <!-- ... -->
        if (lt + 3 < n && html.mid(lt, 4) == QLatin1String("<!--")) {
            const qsizetype endComment = html.indexOf(QLatin1String("-->"), lt + 4);
            if (endComment < 0) {
                i = n;
                break;
            }
            clean += QStringView(html).mid(lt, endComment + 3 - lt);
            i = endComment + 3;
            continue;
        }

        // Closing tag: </name ...>
        if (lt + 1 < n && html.at(lt + 1) == u'/') {
            qsizetype p = lt + 2;
            while (p < n && html.at(p).isSpace())
                ++p;
            const qsizetype nameStart = p;
            while (p < n && isTagNameChar(html.at(p)))
                ++p;
            if (p == nameStart) {
                clean += QStringLiteral("&lt;");
                i = lt + 1;
                continue;
            }
            const QString name = html.mid(nameStart, p - nameStart);
            const qsizetype gt = html.indexOf(u'>', p);
            if (gt < 0) {
                i = n;
                break;
            }
            const QString lower = name.toLower();
            if (!isBlockedRawTag(lower) && !isBlockedStandaloneTag(lower) && lower != QLatin1String("style"))
                clean += QStringLiteral("</") + name + u'>';
            i = gt + 1;
            continue;
        }

        // Opening tag: <name ...>
        qsizetype p = lt + 1;
        if (p >= n || !isTagNameChar(html.at(p))) {
            clean += QStringLiteral("&lt;");
            i = lt + 1;
            continue;
        }
        const qsizetype nameStart = p;
        while (p < n && isTagNameChar(html.at(p)))
            ++p;
        const QString tagName = html.mid(nameStart, p - nameStart);
        const QString lowerTag = tagName.toLower();

        struct ParsedAttr {
            QString name;
            QString lowerName;
            bool hasValue = false;
            QString value;
        };
        QList<ParsedAttr> parsedAttrs;
        bool selfClosing = false;

        while (p < n) {
            while (p < n && (html.at(p).isSpace() || html.at(p) == u'/')) {
                if (html.at(p) == u'/')
                    selfClosing = true;
                ++p;
            }
            if (p >= n || html.at(p) == u'>')
                break;
            if (!isAttrNameChar(html.at(p))) {
                ++p;
                continue;
            }
            selfClosing = false;
            const qsizetype attrStart = p;
            while (p < n && isAttrNameChar(html.at(p)))
                ++p;
            const QString attrName = html.mid(attrStart, p - attrStart);
            const QString lowerAttr = attrName.toLower();
            while (p < n && html.at(p).isSpace())
                ++p;
            bool hasValue = false;
            QString attrValue;
            if (p < n && html.at(p) == u'=') {
                hasValue = true;
                ++p;
                while (p < n && html.at(p).isSpace())
                    ++p;
                if (p < n && (html.at(p) == u'"' || html.at(p) == u'\'')) {
                    const QChar quote = html.at(p++);
                    const qsizetype valStart = p;
                    while (p < n && html.at(p) != quote)
                        ++p;
                    attrValue = html.mid(valStart, p - valStart);
                    if (p < n && html.at(p) == quote)
                        ++p;
                } else {
                    const qsizetype valStart = p;
                    while (p < n && !html.at(p).isSpace() && html.at(p) != u'>')
                        ++p;
                    attrValue = html.mid(valStart, p - valStart);
                }
            }
            parsedAttrs.append({attrName, lowerAttr, hasValue, attrValue});
        }

        if (p < n && html.at(p) == u'>')
            ++p;

        if (isBlockedRawTag(lowerTag)) {
            const QRegularExpression closeRe(
                QStringLiteral(R"(</%1\s*>)").arg(QRegularExpression::escape(lowerTag)),
                QRegularExpression::CaseInsensitiveOption);
            const auto closeMatch = closeRe.match(html, p);
            i = closeMatch.hasMatch() ? closeMatch.capturedEnd() : n;
            continue;
        }

        if (lowerTag == QLatin1String("style")) {
            static const auto *styleCloseRe = new QRegularExpression(
                QStringLiteral(R"(</style\s*>)"),
                QRegularExpression::CaseInsensitiveOption);
            const auto closeMatch = styleCloseRe->match(html, p);
            const qsizetype bodyEnd = closeMatch.hasMatch() ? closeMatch.capturedStart() : n;
            const QString styleBody = html.mid(p, bodyEnd - p);
            if (!containsUnsafeCss(styleBody)) {
                clean += QStringLiteral("<style>") + styleBody + QStringLiteral("</style>");
            }
            i = closeMatch.hasMatch() ? closeMatch.capturedEnd() : n;
            continue;
        }

        if (isBlockedStandaloneTag(lowerTag)) {
            i = p;
            continue;
        }

        const bool isImg = lowerTag == QLatin1String("img");
        bool imageAllowed = false;
        bool dropImage = false;
        QString rebuilt = u'<' + tagName;

        for (const ParsedAttr &attr : std::as_const(parsedAttrs)) {
            if (isBlockedAttr(attr.lowerName))
                continue;
            if (attr.lowerName == QLatin1String("style")) {
                if (attr.hasValue) {
                    const QString decoded = decodeHtmlEntities(attr.value);
                    if (!containsUnsafeCss(decoded))
                        rebuilt += QStringLiteral(" style=\"") + decoded.toHtmlEscaped() + u'"';
                }
                continue;
            }
            if (isImg && attr.lowerName == QLatin1String("src")) {
                if (imageAllowed || !attr.hasValue)
                    continue;
                bool shouldDrop = false;
                const QString allowed = resolveAllowedImgSrc(attr.value, docPath, &shouldDrop);
                if (!allowed.isEmpty()) {
                    rebuilt += QStringLiteral(" src=\"") + allowed.toHtmlEscaped() + u'"';
                    imageAllowed = true;
                } else if (shouldDrop) {
                    dropImage = true;
                }
                continue;
            }
            if (attr.hasValue)
                rebuilt += u' ' + attr.name + QStringLiteral("=\"") + decodeHtmlEntities(attr.value).toHtmlEscaped() + u'"';
            else
                rebuilt += u' ' + attr.name;
        }

        if (selfClosing)
            rebuilt += QStringLiteral(" /");
        rebuilt += u'>';

        if (!isImg || (imageAllowed && !dropImage))
            clean += rebuilt;
        i = p;
    }

    return clean;
}

QString stripRawHtmlBlocks(const QString &html)
{
    static const auto *rawBlocks = new QRegularExpression(
        QStringLiteral(R"re(<(script|iframe|object|audio|video|noscript)\b[^>]*>.*?(?:</\1\s*>|$))re"),
        QRegularExpression::CaseInsensitiveOption | QRegularExpression::DotMatchesEverythingOption);
    QString out = html;
    out.remove(*rawBlocks);
    return out;
}

QString normalizePreviewHtml(QString html, const QString &path)
{
    html.replace(QStringLiteral("<table>"),
                 QStringLiteral("<table border=\"1\" cellpadding=\"4\" cellspacing=\"0\">"));

    // Qt rich text ignores HTML form controls. Keep the task status visible
    // as a glyph, inside the paragraph for loose lists.
    static const auto *checked = new QRegularExpression(
        QStringLiteral(R"(<input type="checkbox" class="task-list-item-checkbox" disabled checked>(<p>)?)"));
    static const auto *unchecked = new QRegularExpression(
        QStringLiteral(R"(<input type="checkbox" class="task-list-item-checkbox" disabled>(<p>)?)"));
    html.replace(*checked, QStringLiteral("\\1&#9745;&nbsp;"));
    html.replace(*unchecked, QStringLiteral("\\1&#9744;&nbsp;"));

    return offlineHtml(html, path);
}

}

QString renderMarkdownPreview(const QString &markdown, bool lightTheme, const QString &path)
{
    return normalizePreviewHtml(MarkdownGraphics(lightTheme).toHtml(markdown), path);
}

QString renderHtmlPreview(const QString &html, bool lightTheme, const QString &path)
{
    const QString safeInput = stripRawHtmlBlocks(html);
    return normalizePreviewHtml(MarkdownGraphics(lightTheme).toHtml(safeInput, true), path);
}
