#include "markdownhighlighter.h"

#include "mathrenderer.h"
#include "tablerender.h"

#include <QAbstractTextDocumentLayout>
#include <QColor>
#include <QElapsedTimer>
#include <QFont>
#include <QFontInfo>
#include <QFontMetricsF>
#include <QSet>
#include <QTextBlock>
#include <QTextDocument>
#include <QTextLayout>
#include <QtMath>

#include <algorithm>
#include <memory>
#include <optional>

namespace {
// Stands in for math while markup is matched, so markup can neither start nor
// end inside a formula. A private-use character no markup pattern names.
constexpr QChar mathMask(0xE000);

// Renders arriving within a window share one refresh, so a document full of
// formulas does not reflow once per formula. The window is twice what the
// last refresh cost, which in a long note is mostly Qt laying the text out.
constexpr int minimumMathRenderBatchMs = 40;
constexpr int maximumMathRenderBatchMs = 1000;

struct MathBox {
    qreal width;
    qreal height;
    qreal depth; // below the baseline
};

// What the highlighter hid in a block and the space it held in its place,
// kept so the overlay draws exactly what the text layout made room for: the
// formulas in a block, or the table whose header row the block is.
class MathBlockData : public QTextBlockUserData {
public:
    struct Formula {
        int offset;
        int length;
        bool standalone;
        MathBox box;
        QByteArray svg;
        QString tex;
    };
    QList<Formula> formulas;
    std::shared_ptr<const TableRender> table;
};

qreal mathAvailableWidth(const QTextDocument *document) {
    const qreal width = document->textWidth();
    return width > 0 ? width - 2 * document->documentMargin() : 0;
}

// MathJax measures in ex of its TeX font; matching that to the editor font's
// x-height sizes math the way MathJax does next to text in a browser.
MathBox mathBox(const MathRenderer::Result &result, const QTextDocument *document) {
    const qreal ex = QFontMetricsF(document->defaultFont()).xHeight();
    qreal scale = ex;
    const qreal available = mathAvailableWidth(document);
    if (available > 0 && result.width * ex > available)
        scale = available / result.width;
    return {result.width * scale, result.height * scale, result.depth * scale};
}

bool isBlank(const QString &text, int from, int to) {
    for (int i = from; i < to; ++i) {
        if (!text.at(i).isSpace())
            return false;
    }
    return true;
}

// Follows fenced code a line at a time. Fences open and close with ``` or
// ~~~, indented up to three spaces.
class FenceTracker {
public:
    // Whether the line is code: inside a fence, or a fence's opening or closing line.
    bool isCode(const QString &text, int lineStart, int lineEnd) {
        int marker = lineStart;
        while (marker < lineEnd && marker - lineStart < 3 && text.at(marker) == QLatin1Char(' '))
            ++marker;
        int run = 0;
        if (marker < lineEnd && (text.at(marker) == QLatin1Char('`') || text.at(marker) == QLatin1Char('~'))) {
            while (marker + run < lineEnd && text.at(marker + run) == text.at(marker))
                ++run;
        }
        if (m_length > 0) {
            if (run >= m_length && text.at(marker) == m_fence && isBlank(text, marker + run, lineEnd))
                m_length = 0;
            return true;
        }
        if (run >= 3) {
            m_fence = text.at(marker);
            m_length = run;
            return true;
        }
        return false;
    }

private:
    QChar m_fence;
    int m_length = 0;
};

// Where a position before an edit is after it.
int mappedPosition(int p, int position, int charsRemoved, int charsAdded) {
    if (p < position)
        return p;
    if (p >= position + charsRemoved)
        return p + charsAdded - charsRemoved;
    return charsRemoved == charsAdded ? p : position;
}

// Whether the character at i is escaped by an odd run of backslashes after from.
bool isEscaped(const QString &text, int i, int from) {
    int backslashes = 0;
    while (i - backslashes - 1 >= from && text.at(i - backslashes - 1) == QLatin1Char('\\'))
        ++backslashes;
    return backslashes % 2 == 1;
}

// The cells of a table row in [from, to), trimmed of spaces: split at pipes
// not escaped by a backslash, the row's leading and trailing pipe dropped.
QList<MarkdownHighlighter::Span> tableCells(const QString &text, int from, int to, bool *hasPipe) {
    *hasPipe = false;
    while (from < to && text.at(from).isSpace())
        ++from;
    while (to > from && text.at(to - 1).isSpace())
        --to;
    QList<MarkdownHighlighter::Span> cells;
    if (from >= to)
        return cells;
    if (text.at(from) == QLatin1Char('|')) {
        ++from;
        *hasPipe = true;
    }
    if (to > from && text.at(to - 1) == QLatin1Char('|') && !isEscaped(text, to - 1, from)) {
        --to;
        *hasPipe = true;
    }
    int cellStart = from;
    for (int i = from; i <= to; ++i) {
        if (i < to && text.at(i) == QLatin1Char('\\')) {
            ++i;
            continue;
        }
        if (i < to && text.at(i) != QLatin1Char('|'))
            continue;
        if (i < to)
            *hasPipe = true;
        int start = cellStart;
        int end = i;
        while (start < end && text.at(start).isSpace())
            ++start;
        while (end > start && text.at(end - 1).isSpace())
            --end;
        cells.append({start, end - start});
        cellStart = i + 1;
    }
    return cells;
}

// The column alignments a delimiter row sets, or nothing if it is not one:
// each cell dashes, with a colon on the side it aligns to, or on both to center.
std::optional<QList<Qt::Alignment>> delimiterAlignments(const QString &text,
                                                        const QList<MarkdownHighlighter::Span> &cells) {
    QList<Qt::Alignment> alignments;
    for (const MarkdownHighlighter::Span &cell : cells) {
        const QStringView content = QStringView(text).mid(cell.start, cell.length);
        const bool left = content.startsWith(QLatin1Char(':'));
        const bool right = content.endsWith(QLatin1Char(':'));
        const QStringView dashes = content.mid(left ? 1 : 0, content.size() - (left ? 1 : 0) - (right ? 1 : 0));
        if (dashes.isEmpty() || !std::all_of(dashes.cbegin(), dashes.cend(), [](QChar c) { return c == QLatin1Char('-'); }))
            return std::nullopt;
        alignments.append(left && right ? Qt::AlignHCenter : right ? Qt::AlignRight : Qt::AlignLeft);
    }
    return alignments;
}

int indentation(const QString &text, int lineStart, int lineEnd) {
    int column = 0;
    for (int i = lineStart; i < lineEnd && text.at(i) == QLatin1Char(' '); ++i)
        ++column;
    return column;
}

// Whether a line starts a block that ends a table above it: a heading, a
// quote or a code fence.
bool startsBlock(const QString &text, int lineStart, int lineEnd) {
    static const QRegularExpression blockRe(QStringLiteral("^ {0,3}(?:#{1,6}(?:\\s|$)|>|```|~~~)"));
    return blockRe.matchView(QStringView(text).mid(lineStart, lineEnd - lineStart)).hasMatch();
}

// The next unescaped occurrence of a closing delimiter in [from, to), or -1.
int findClosing(const QString &text, QStringView delimiter, int from, int to) {
    for (int i = from; i + delimiter.size() <= to; ++i) {
        if (QStringView(text).mid(i, delimiter.size()) == delimiter)
            return i;
        if (text.at(i) == QLatin1Char('\\'))
            ++i;
    }
    return -1;
}

// Pandoc's rule for a closing $: no space before it and no digit after it,
// which keeps prices like "$5 and $10" out of math. Code spans bind tighter
// than math, so a backtick ends the search.
int findInlineClosing(const QString &text, int from, int to) {
    for (int i = from; i < to; ++i) {
        const QChar c = text.at(i);
        if (c == QLatin1Char('`')) {
            return -1;
        } else if (c == QLatin1Char('\\')) {
            ++i;
        } else if (c == QLatin1Char('$') && !text.at(i - 1).isSpace()
                   && !(i + 1 < text.size() && text.at(i + 1).isDigit())) {
            return i;
        }
    }
    return -1;
}

// Completes a two-character delimited span opening at `open`. Display math
// alone on its line may close on a later line, before any blank line.
bool closeMath(const QString &text, int open, int lineStart, int lineEnd, QStringView closing,
               bool multiline, MarkdownHighlighter::MathSpan &span) {
    const int contentStart = open + 2;
    int close = findClosing(text, closing, contentStart, lineEnd);
    bool standalone = false;
    if (close < 0) {
        if (!multiline || !isBlank(text, lineStart, open))
            return false;
        for (int from = lineEnd + 1; from <= text.size() && close < 0;) {
            int to = text.indexOf(QLatin1Char('\n'), from);
            if (to < 0)
                to = text.size();
            if (isBlank(text, from, to))
                return false;
            close = findClosing(text, closing, from, to);
            if (close >= 0 && !isBlank(text, close + 2, to))
                return false;
            lineEnd = to;
            from = to + 1;
        }
        if (close < 0)
            return false;
        standalone = true;
    } else {
        standalone = span.display && isBlank(text, lineStart, open)
                     && isBlank(text, close + 2, lineEnd);
    }
    if (isBlank(text, contentStart, close))
        return false;

    span.start = open;
    span.end = close + 2;
    span.delimiter = 2;
    span.standalone = standalone;
    span.tex = text.mid(contentStart, close - contentStart);
    span.outerStart = standalone ? lineStart : span.start;
    span.outerEnd = standalone ? lineEnd : span.end;
    return true;
}

bool sameMath(const MarkdownHighlighter::MathSpan &a, const MarkdownHighlighter::MathSpan &b) {
    return a.start == b.start && a.end == b.end && a.outerStart == b.outerStart
           && a.outerEnd == b.outerEnd && a.display == b.display
           && a.standalone == b.standalone && a.tex == b.tex;
}

QString maskedText(const QString &text, const QList<MarkdownHighlighter::Span> &masked) {
    QString visible = text;
    for (const MarkdownHighlighter::Span &span : masked)
        visible.replace(span.start, span.length, QString(span.length, mathMask));
    return visible;
}
}

MarkdownHighlighter::MarkdownHighlighter(QTextDocument *document)
    : QSyntaxHighlighter(static_cast<QObject *>(document)) {
    // Index math before QSyntaxHighlighter reacts to the same change, so the
    // blocks it re-highlights already see the new formulas: slots run in the
    // order they were connected, and setDocument() connects the highlighter.
    connect(document, &QTextDocument::contentsChange, this,
            &MarkdownHighlighter::updateMathIndex);
    connect(document->documentLayout(), &QAbstractTextDocumentLayout::update, this,
            &MarkdownHighlighter::documentLayoutChanged);
    m_mathRefreshTimer.setSingleShot(true);
    connect(&m_mathRefreshTimer, &QTimer::timeout, this, &MarkdownHighlighter::refreshMath);
    const QString text = document->toPlainText();
    m_math = mathSpans(text);
    m_tables = tables(text);
    m_mathCaret = QTextCursor(document);
    m_mathFont = document->defaultFont();
    m_mathTextWidth = document->textWidth();

    setDocument(document);
    rebuildFormats();
}

void MarkdownHighlighter::setDarkMode(bool darkMode) {
    if (m_darkMode == darkMode)
        return;

    m_darkMode = darkMode;
    rebuildFormats();
    rehighlight();
}

void MarkdownHighlighter::setColors(const QString &background, const QString &foreground,
                                    const QString &accent) {
    if (m_customBackground == background && m_customForeground == foreground
            && m_customAccent == accent)
        return;

    m_customBackground = background;
    m_customForeground = foreground;
    m_customAccent = accent;
    rebuildFormats();
    rehighlight();
}

void MarkdownHighlighter::setSearch(const QString &query, int currentMatchStart) {
    if (m_searchQuery == query && m_currentMatchStart == currentMatchStart)
        return;
    m_searchQuery = query;
    m_currentMatchStart = currentMatchStart;
    rehighlight();
}

void MarkdownHighlighter::rebuildFormats() {
    const QColor marker = m_darkMode ? QColor(QStringLiteral("#4f525a"))
                                     : QColor(QStringLiteral("#aeb1b5"));
    const QColor background = !m_customBackground.isEmpty() ? QColor(m_customBackground)
        : (m_darkMode ? QColor(QStringLiteral("#101010")) : QColor(QStringLiteral("#ffffff")));
    const QColor text = !m_customForeground.isEmpty() ? QColor(m_customForeground)
        : (m_darkMode ? QColor(QStringLiteral("#eeeeee")) : QColor(QStringLiteral("#222324")));
    const QColor link = !m_customAccent.isEmpty() ? QColor(m_customAccent)
        : (m_darkMode ? QColor(QStringLiteral("#5584aa")) : QColor(QStringLiteral("#2077b2")));
    const QColor quote = marker;
    const QColor codeBackground = m_darkMode ? QColor(QStringLiteral("#1c1a1a"))
                                             : QColor(QStringLiteral("#f8f8f8"));

    m_markerFormat = QTextCharFormat();
    m_markerFormat.setForeground(marker);

    // A sub-pixel font size combined with a stretch factor used to make these
    // markers occupy (close to) zero space, but that combination deadlocks Qt's
    // font metrics engine on some platforms. Instead, use a normal font size and
    // cancel out its advance width with negative absolute letter-spacing.
    m_hiddenMarkerFormat = QTextCharFormat();
    m_hiddenMarkerFormat.setForeground(background);
    m_hiddenMarkerFormat.setFontPointSize(1.0);

    QFont hiddenFont = document() ? document()->defaultFont() : QFont();
    hiddenFont.setPointSizeF(1.0);
    const qreal charWidth = QFontMetricsF(hiddenFont).horizontalAdvance(QLatin1Char('['));

    m_hiddenMarkerFormat.setFontLetterSpacingType(QFont::AbsoluteSpacing);
    m_hiddenMarkerFormat.setFontLetterSpacing(-charWidth);

    m_headingFormat = QTextCharFormat();
    m_headingFormat.setForeground(text);
    m_headingFormat.setFontWeight(QFont::Bold);

    m_boldFormat = QTextCharFormat();
    m_boldFormat.setFontWeight(QFont::Bold);
    m_boldFormat.setForeground(text);

    m_italicFormat = QTextCharFormat();
    m_italicFormat.setFontItalic(true);
    m_italicFormat.setForeground(text);

    m_codeFormat = QTextCharFormat();
    m_codeFormat.setForeground(text);
    m_codeFormat.setBackground(codeBackground);

    m_quoteFormat = QTextCharFormat();
    m_quoteFormat.setForeground(quote);
    m_quoteFormat.setFontItalic(true);

    m_linkFormat = QTextCharFormat();
    m_linkFormat.setForeground(link);
    m_linkFormat.setFontUnderline(true);

    m_mathErrorFormat = QTextCharFormat();
    m_mathErrorFormat.setForeground(m_darkMode ? QColor(QStringLiteral("#e5534b"))
                                               : QColor(QStringLiteral("#c9302c")));

    // Tables are laid out in these colours.
    m_tableRenders.clear();

    m_searchFormat = QTextCharFormat();
    m_searchFormat.setBackground(m_darkMode ? QColor(QStringLiteral("#725b18"))
                                            : QColor(QStringLiteral("#ffe58a")));
    m_currentSearchFormat = QTextCharFormat();
    m_currentSearchFormat.setBackground(m_darkMode ? QColor(QStringLiteral("#b36b20"))
                                                   : QColor(QStringLiteral("#ffad42")));
}

void MarkdownHighlighter::highlightBlock(const QString &text) {
    const int table = tableAt(currentBlock().position());
    const int caret = m_mathCaret.position();
    if (table >= 0 && (caret < m_tables.at(table).start || caret > m_tables.at(table).end)) {
        highlightTableRow(text, table);
        return;
    }

    if (!text.isEmpty()) {
        highlightMarkers(text);
        if (text.contains(QLatin1Char('`')) || text.contains(QLatin1Char('*'))
            || text.contains(QLatin1Char('_')) || text.contains(QLatin1Char('['))) {
            highlightInline(text, mathSegments(currentBlock()));
        }
    }
    highlightMath(text);
    highlightSearch(text);
}

void MarkdownHighlighter::highlightSearch(const QString &text) {
    if (m_searchQuery.isEmpty())
        return;

    int from = 0;
    while ((from = text.indexOf(m_searchQuery, from, Qt::CaseInsensitive)) >= 0) {
        const int documentStart = currentBlock().position() + from;
        QTextCharFormat format = this->format(from);
        format.setBackground(documentStart == m_currentMatchStart
                                 ? m_currentSearchFormat.background()
                                 : m_searchFormat.background());
        setFormat(from, m_searchQuery.length(), format);
        from += qMax(1, m_searchQuery.length());
    }
}

void MarkdownHighlighter::highlightMarkers(const QString &text) {
    int first = 0;
    while (first < text.length() && text.at(first).isSpace())
        ++first;
    if (first >= text.length())
        return;

    const QChar firstChar = text.at(first);
    if (first == 0 && firstChar == QLatin1Char('#')) {
        static const QRegularExpression headingRe(QStringLiteral("^(#{1,6})(\\s+)(.*)$"));
        const QRegularExpressionMatch heading = headingRe.match(text);
        if (heading.hasMatch()) {
            setFormat(0, heading.capturedLength(1) + heading.capturedLength(2),
                      m_markerFormat);
            setFormat(heading.capturedStart(3), heading.capturedLength(3),
                      m_headingFormat);
            return;
        }
    }

    if (firstChar == QLatin1Char('>')) {
        static const QRegularExpression quoteRe(QStringLiteral("^(\\s*>+\\s?)(.*)$"));
        const QRegularExpressionMatch quote = quoteRe.match(text);
        if (quote.hasMatch()) {
            setFormat(0, quote.capturedLength(1), m_markerFormat);
            setFormat(quote.capturedStart(2), quote.capturedLength(2), m_quoteFormat);
        }
    }

    if (firstChar == QLatin1Char('-') || firstChar == QLatin1Char('+')
            || firstChar == QLatin1Char('*') || firstChar.isDigit()) {
        static const QRegularExpression listRe(
            QStringLiteral("^(\\s*(?:[-+*]|\\d+[.)])\\s+)(.*)$"));
        const QRegularExpressionMatch list = listRe.match(text);
        if (list.hasMatch())
            setFormat(0, list.capturedLength(1), m_markerFormat);
    }

    if (firstChar == QLatin1Char('-') || firstChar == QLatin1Char('*')
            || firstChar == QLatin1Char('_')) {
        static const QRegularExpression ruleRe(QStringLiteral("^\\s{0,3}([-*_])(?:\\s*\\1){2,}\\s*$"));
        const QRegularExpressionMatch rule = ruleRe.match(text);
        if (rule.hasMatch())
            setFormat(0, text.length(), m_markerFormat);
    }
}

void MarkdownHighlighter::highlightInline(const QString &text, const QList<Span> &math) {
    if (text.contains(QLatin1Char('`'))) {
        static const QRegularExpression codeRe(QStringLiteral("`([^`]+)`"));
        QRegularExpressionMatchIterator codeMatches = codeRe.globalMatch(maskedText(text, math));
        while (codeMatches.hasNext()) {
            const QRegularExpressionMatch match = codeMatches.next();
            setFormat(match.capturedStart(0), match.capturedLength(0), m_codeFormat);
        }
    }

    const QList<InlineMarkup> markup = inlineMarkup(text, math);
    for (const InlineMarkup &item : markup) {
        const QTextCharFormat &contentFormat =
            item.kind == InlineKind::Bold ? m_boldFormat
            : item.kind == InlineKind::Italic ? m_italicFormat
                                              : m_linkFormat;
        setFormat(item.content.start, item.content.length, contentFormat);
        for (const Span &marker : item.markers)
            setFormat(marker.start, marker.length, m_hiddenMarkerFormat);
    }
}

QList<MarkdownHighlighter::InlineMarkup> MarkdownHighlighter::inlineMarkup(
        const QString &text, const QList<Span> &masked) {
    if (!masked.isEmpty())
        return inlineMarkup(maskedText(text, masked));

    QList<InlineMarkup> markup;
    if (!text.contains(QLatin1Char('*')) && !text.contains(QLatin1Char('_'))
            && !text.contains(QLatin1Char('['))) {
        return markup;
    }

    const auto span = [](const QRegularExpressionMatch &match, int group) {
        return Span{int(match.capturedStart(group)), int(match.capturedLength(group))};
    };

    static const QRegularExpression boldRe(QStringLiteral("(\\*\\*|__)(.+?)(\\1)"));
    QRegularExpressionMatchIterator boldMatches = boldRe.globalMatch(text);
    while (boldMatches.hasNext()) {
        const QRegularExpressionMatch match = boldMatches.next();
        markup.append({InlineKind::Bold, span(match, 2),
                       {span(match, 1), span(match, 3)}});
    }

    static const QRegularExpression italicRe(
        QStringLiteral("(?<!\\*)\\*([^*\\n]+)\\*(?!\\*)|(?<!_)_([^_\\n]+)_(?!_)"));
    QRegularExpressionMatchIterator italicMatches = italicRe.globalMatch(text);
    while (italicMatches.hasNext()) {
        const QRegularExpressionMatch match = italicMatches.next();
        const Span whole = span(match, 0);
        const int contentIndex = match.capturedStart(1) >= 0 ? 1 : 2;
        markup.append({InlineKind::Italic, span(match, contentIndex),
                       {{whole.start, 1}, {whole.start + whole.length - 1, 1}}});
    }

    static const QRegularExpression linkRe(
        QStringLiteral("\\[([^\\]]+)\\]\\(((?:\\\\.|[^)])+)\\)"));
    QRegularExpressionMatchIterator linkMatches = linkRe.globalMatch(text);
    while (linkMatches.hasNext()) {
        const QRegularExpressionMatch match = linkMatches.next();
        const Span whole = span(match, 0);
        const Span content = span(match, 1);
        const int contentEnd = content.start + content.length;
        markup.append({InlineKind::Link, content,
                       {{whole.start, 1},
                        {contentEnd, whole.start + whole.length - contentEnd}}});
    }

    return markup;
}

namespace {
// The character that holds a formula's place: as wide as the formula, in a
// font size that makes its line as tall as the formula needs. It is drawn
// transparent under the formula, and the overlay covers it when selected.
QTextCharFormat mathSpaceFormat(const QTextDocument *document, const QTextBlock &block,
                                const MathBox &box, bool standalone, QChar glyph) {
    const QFont font = document->defaultFont();
    const QFontMetricsF metrics(font);
    const qreal ascent = metrics.ascent();
    const qreal descent = metrics.descent();
    const qreal height = ascent + descent;
    qreal scale = 1;
    if (standalone) {
        const QTextBlockFormat blockFormat = block.blockFormat();
        const qreal spacing =
            blockFormat.lineHeightType() == QTextBlockFormat::ProportionalHeight
                ? blockFormat.lineHeight() / 100 : 1;
        // The formula and half a line of air, over the spaced line.
        scale = (box.height + height / 2) / (height * spacing);
    } else {
        // Inline math may reach a little into the leading above and below
        // before its line has to grow, so subscripts keep the spacing even.
        scale = qMax((box.height - box.depth) / (ascent + 0.2 * height),
                     box.depth / (descent + 0.35 * height));
    }

    const int basePixelSize = font.pixelSize() > 0 ? font.pixelSize() : QFontInfo(font).pixelSize();
    const int pixelSize = qCeil(basePixelSize * qMax<qreal>(1, scale));
    QFont spaceFont = font;
    spaceFont.setPixelSize(pixelSize);

    QTextCharFormat format;
    format.setForeground(Qt::transparent);
    format.setProperty(QTextFormat::FontPixelSize, pixelSize);
    format.setFontLetterSpacingType(QFont::AbsoluteSpacing);
    format.setFontLetterSpacing(box.width - QFontMetricsF(spaceFont).horizontalAdvance(glyph));
    return format;
}

// The character that holds a table row's height in the editor: zero wide, in
// a font size that makes its line at least that tall.
QTextCharFormat rowSpaceFormat(const QTextDocument *document, const QTextBlock &block,
                               qreal height, QChar glyph) {
    const QTextBlockFormat blockFormat = block.blockFormat();
    const qreal spacing = blockFormat.lineHeightType() == QTextBlockFormat::ProportionalHeight
        ? blockFormat.lineHeight() / 100 : 1;
    QFont font = document->defaultFont();
    const int basePixelSize = font.pixelSize() > 0 ? font.pixelSize() : QFontInfo(font).pixelSize();
    int pixelSize = qMax(1, qCeil(basePixelSize * height / (QFontMetricsF(font).height() * spacing)));
    font.setPixelSize(pixelSize);
    while (QFontMetricsF(font).height() * spacing < height)
        font.setPixelSize(++pixelSize);

    QTextCharFormat format;
    format.setForeground(Qt::transparent);
    format.setProperty(QTextFormat::FontPixelSize, pixelSize);
    format.setFontLetterSpacingType(QFont::AbsoluteSpacing);
    format.setFontLetterSpacing(-QFontMetricsF(font).horizontalAdvance(glyph));
    return format;
}

const MathBlockData::Formula *placedFormula(const QTextBlock &block,
                                            const MarkdownHighlighter::MathSpan &span) {
    const auto *data = static_cast<const MathBlockData *>(block.userData());
    if (!data)
        return nullptr;
    const int offset = span.start - block.position();
    for (const MathBlockData::Formula &formula : data->formulas) {
        if (formula.offset == offset && formula.length == span.end - span.start)
            return &formula;
    }
    return nullptr;
}
}

QList<MarkdownHighlighter::MathSpan> MarkdownHighlighter::mathSpans(const QString &text) {
    QList<MathSpan> spans;
    if (!text.contains(QLatin1Char('$')) && !text.contains(QLatin1Char('\\')))
        return spans;

    const int length = int(text.size());
    FenceTracker fences;
    int lineStart = 0;
    while (lineStart <= length) {
        int lineEnd = int(text.indexOf(QLatin1Char('\n'), lineStart));
        if (lineEnd < 0)
            lineEnd = length;
        int nextLine = lineEnd + 1;
        if (fences.isCode(text, lineStart, lineEnd)) {
            lineStart = nextLine;
            continue;
        }

        int position = lineStart;
        while (position < lineEnd) {
            const QChar c = text.at(position);
            if (c == QLatin1Char('`')) {
                // A code span closes with a run of exactly as many backticks.
                int ticks = 1;
                while (position + ticks < lineEnd && text.at(position + ticks) == QLatin1Char('`'))
                    ++ticks;
                int close = position + ticks;
                while (close < lineEnd) {
                    close = int(text.indexOf(QLatin1Char('`'), close));
                    if (close < 0 || close >= lineEnd) {
                        close = lineEnd;
                        break;
                    }
                    int closeTicks = 1;
                    while (close + closeTicks < lineEnd && text.at(close + closeTicks) == QLatin1Char('`'))
                        ++closeTicks;
                    if (closeTicks == ticks)
                        break;
                    close += closeTicks;
                }
                position = close < lineEnd ? close + ticks : position + ticks;
                continue;
            }

            MathSpan span;
            if (c == QLatin1Char('\\')) {
                const QChar opener = position + 1 < lineEnd ? text.at(position + 1) : QChar();
                span.display = opener == QLatin1Char('[');
                const bool opens = (opener == QLatin1Char('(') || span.display)
                    && closeMath(text, position, lineStart, lineEnd,
                                 span.display ? u"\\]" : u"\\)", span.display, span)
                    && (span.standalone || !span.display);
                if (!opens) {
                    position += 2; // an escaped character, \$ and \[ included
                    continue;
                }
            } else if (c == QLatin1Char('$') && position + 1 < lineEnd
                       && text.at(position + 1) == QLatin1Char('$')) {
                span.display = true;
                if (!closeMath(text, position, lineStart, lineEnd, u"$$", true, span)) {
                    position += 2;
                    continue;
                }
            } else if (c == QLatin1Char('$')) {
                const int close = position + 1 < lineEnd && !text.at(position + 1).isSpace()
                    ? findInlineClosing(text, position + 1, lineEnd) : -1;
                if (close < 0) {
                    ++position;
                    continue;
                }
                span.start = span.outerStart = position;
                span.end = span.outerEnd = close + 1;
                span.tex = text.mid(position + 1, close - position - 1);
            } else {
                ++position;
                continue;
            }

            spans.append(span);
            position = span.end;
            if (span.end > lineEnd) {
                // Display math that closed on a later line; scanning resumes
                // on the line after it.
                lineEnd = int(text.indexOf(QLatin1Char('\n'), span.end));
                nextLine = lineEnd < 0 ? length + 1 : lineEnd + 1;
                break;
            }
        }
        lineStart = nextLine;
    }
    return spans;
}

QList<MarkdownHighlighter::Table> MarkdownHighlighter::tables(const QString &text) {
    QList<Table> found;
    if (!text.contains(QLatin1Char('|')))
        return found;

    struct Line {
        int start;
        int end;
        bool code;
    };
    QList<Line> lines;
    FenceTracker fences;
    for (int start = 0; start <= text.size();) {
        int end = int(text.indexOf(QLatin1Char('\n'), start));
        if (end < 0)
            end = int(text.size());
        lines.append({start, end, fences.isCode(text, start, end)});
        start = end + 1;
    }

    const auto hasPipe = [&text](const Line &line) {
        const qsizetype pipe = text.indexOf(QLatin1Char('|'), line.start);
        return pipe >= 0 && pipe < line.end;
    };
    for (int i = 0; i + 1 < lines.size(); ++i) {
        const Line &header = lines.at(i);
        const Line &delimiter = lines.at(i + 1);
        if (header.code || delimiter.code || !hasPipe(delimiter) || !hasPipe(header)
            || indentation(text, header.start, header.end) >= 4
            || startsBlock(text, header.start, header.end)) {
            continue;
        }
        bool pipe = false;
        const QList<Span> delimiterCells = tableCells(text, delimiter.start, delimiter.end, &pipe);
        const std::optional<QList<Qt::Alignment>> alignments =
            pipe ? delimiterAlignments(text, delimiterCells) : std::nullopt;
        if (!alignments || alignments->isEmpty())
            continue;
        const QList<Span> headerCells = tableCells(text, header.start, header.end, &pipe);
        if (!pipe || headerCells.size() != alignments->size())
            continue;

        Table table;
        table.start = header.start;
        table.alignments = *alignments;
        table.lines = {header.start, delimiter.start};
        table.rows.append(headerCells);
        int last = i + 1;
        for (int j = i + 2; j < lines.size(); ++j) {
            const Line &line = lines.at(j);
            if (line.code || isBlank(text, line.start, line.end)
                || startsBlock(text, line.start, line.end)) {
                break;
            }
            QList<Span> cells = tableCells(text, line.start, line.end, &pipe);
            if (!pipe)
                break;
            // Extra cells are dropped and missing ones are empty.
            cells.resize(qMin(cells.size(), alignments->size()));
            while (cells.size() < alignments->size())
                cells.append({line.end, 0});
            table.lines.append(line.start);
            table.rows.append(cells);
            last = j;
        }
        table.end = lines.at(last).end;
        table.source = text.mid(table.start, table.end - table.start);
        found.append(table);
        i = last;
    }
    return found;
}

void MarkdownHighlighter::setMathRenderer(MathRenderer *renderer) {
    if (m_mathRenderer)
        disconnect(m_mathRenderer, nullptr, this, nullptr);
    m_mathRenderer = renderer;
    if (renderer)
        connect(renderer, &MathRenderer::rendered, this, &MarkdownHighlighter::mathRendered);
    updateMathPreamble();
    for (const MathSpan &span : std::as_const(m_math))
        scheduleMathRefresh(span.start, span.end);
    refreshAllTables();
}

void MarkdownHighlighter::updateMathPreamble() {
    if (!m_mathRenderer)
        return;

    static const QRegularExpression definitionRe(QStringLiteral(
        "\\\\(?:newcommand|renewcommand|newenvironment|renewenvironment|def|let"
        "|DeclareMathOperator)(?![A-Za-z])"));
    const int caret = m_mathCaret.position();
    QStringList definitions;
    for (const MathSpan &span : std::as_const(m_math)) {
        if (!definitionRe.match(span.tex).hasMatch())
            continue;
        // A definition being edited applies once the caret leaves it, rather
        // than typesetting every formula again at each keystroke.
        if (caret >= span.outerStart && caret <= span.outerEnd)
            return;
        definitions.append(span.tex);
    }
    if (m_mathRenderer->setPreamble(definitions)) {
        for (const MathSpan &span : std::as_const(m_math))
            scheduleMathRefresh(span.start, span.end);
        refreshAllTables();
    }
}

void MarkdownHighlighter::setMathCaret(int position) {
    if (!document())
        return;
    const int before = mathSpanAt(m_mathCaret.position());
    const int tableBefore = tableAt(m_mathCaret.position());
    m_mathCaret.setPosition(qBound(0, position, document()->characterCount() - 1));
    const int after = mathSpanAt(m_mathCaret.position());
    const int tableAfter = tableAt(m_mathCaret.position());
    if (m_mathRenderer)
        m_mathRenderer->setFocus(m_mathCaret.position());
    if (tableBefore != tableAfter) {
        for (const int index : {tableBefore, tableAfter}) {
            if (index >= 0)
                scheduleMathRefresh(m_tables.at(index).start, m_tables.at(index).end);
        }
    }
    if (before == after)
        return;
    for (const int index : {before, after}) {
        if (index >= 0)
            scheduleMathRefresh(m_math.at(index).outerStart, m_math.at(index).outerEnd);
    }
    updateMathPreamble();
}

QList<MarkdownHighlighter::Span> MarkdownHighlighter::mathSegments(const QTextBlock &block) const {
    QList<Span> segments;
    const int blockStart = block.position();
    const int blockEnd = blockStart + block.length() - 1;
    for (int i = firstMathSpanAfter(blockStart);
         i < m_math.size() && m_math.at(i).start < blockEnd; ++i) {
        const int from = qMax(m_math.at(i).start, blockStart);
        segments.append({from - blockStart, qMin(m_math.at(i).end, blockEnd) - from});
    }
    return segments;
}

void MarkdownHighlighter::highlightMath(const QString &text) {
    const int blockStart = currentBlock().position();
    const int blockEnd = blockStart + int(text.size());
    const int caret = m_mathCaret.position();
    std::unique_ptr<MathBlockData> data;
    if (m_mathRenderer)
        m_mathRenderer->setFocus(caret);

    for (int i = firstMathSpanAfter(blockStart);
         i < m_math.size() && m_math.at(i).start < blockEnd; ++i) {
        const MathSpan &span = m_math.at(i);
        const int from = qMax(span.start, blockStart) - blockStart;
        const int to = qMin(span.end, blockEnd) - blockStart;
        const bool revealed = caret >= span.outerStart && caret <= span.outerEnd;
        const std::optional<MathRenderer::Result> result = revealed || !m_mathRenderer
            ? std::nullopt : m_mathRenderer->result(span.tex, span.display, span.start);

        // A formula being typeset again, as after a macro definition changed,
        // keeps its previous rendering meanwhile instead of flashing its source.
        MathBox box{};
        QByteArray svg;
        const MathBlockData::Formula *previous =
            placedFormula(document()->findBlock(span.start), span);
        if (result && result->ok) {
            box = mathBox(*result, document());
            svg = result->svg;
        } else if (!result && !revealed && previous && previous->tex == span.tex) {
            box = previous->box;
            svg = previous->svg;
        } else {
            // The source shows while it is being edited, while MathJax is
            // still typesetting it, and in the error colour if MathJax failed.
            if (result)
                setFormat(from, to - from, m_mathErrorFormat);
            if (span.start >= blockStart)
                setFormat(span.start - blockStart, span.delimiter, m_markerFormat);
            if (span.end <= blockEnd)
                setFormat(span.end - blockStart - span.delimiter, span.delimiter, m_markerFormat);
            continue;
        }

        if (span.standalone)
            setFormat(0, int(text.size()), m_hiddenMarkerFormat);
        else
            setFormat(from, to - from, m_hiddenMarkerFormat);
        if (span.start < blockStart)
            continue;

        const int offset = span.start - blockStart;
        setFormat(offset, 1, mathSpaceFormat(document(), currentBlock(), box, span.standalone,
                                             text.at(offset)));
        if (!data)
            data = std::make_unique<MathBlockData>();
        data->formulas.append({offset, span.end - span.start, span.standalone, box, svg, span.tex});
    }
    setCurrentBlockUserData(data.release());
}

QList<MarkdownHighlighter::MathPlacement> MarkdownHighlighter::mathPlacements() const {
    QList<MathPlacement> placements;
    QTextDocument *doc = document();
    if (!doc)
        return placements;

    QAbstractTextDocumentLayout *layout = doc->documentLayout();
    for (const MathSpan &span : m_math) {
        const QTextBlock block = doc->findBlock(span.start);
        const MathBlockData::Formula *formula = placedFormula(block, span);
        const QTextLayout *textLayout = block.layout();
        if (!formula || !textLayout)
            continue;
        const QTextLine line = textLayout->lineForTextPosition(formula->offset);
        if (!line.isValid())
            continue;

        const QPointF origin = layout->blockBoundingRect(block).topLeft();
        const qreal top = origin.y() + line.y();
        const QSizeF size(formula->box.width, formula->box.height);
        MathPlacement placement{{}, {}, span.start, formula->svg};
        if (formula->standalone) {
            // Centered in the text column and between the formula's lines.
            const QTextBlock last = doc->findBlock(span.end);
            const QTextBlock after = last.next();
            const qreal bottom = after.isValid() ? layout->blockBoundingRect(after).top()
                                                 : layout->blockBoundingRect(last).bottom();
            const qreal left = origin.x() + line.x();
            placement.image = QRectF(QPointF(left + (line.width() - size.width()) / 2,
                                             top + (bottom - top - size.height()) / 2), size);
            placement.backing = QRectF(left, top, line.width(), line.height());
        } else {
            const qreal x = origin.x() + line.cursorToX(formula->offset);
            const qreal baseline = top + line.ascent();
            placement.image = QRectF(QPointF(x, baseline - size.height() + formula->box.depth), size);
            placement.backing = QRectF(x, top, size.width(), line.height());
        }
        placements.append(placement);
    }
    return placements;
}

void MarkdownHighlighter::updateMathIndex(int position, int charsRemoved, int charsAdded) {
    const QString text = document()->toPlainText();
    updateTableIndex(text, position, charsRemoved, charsAdded);
    const QList<MathSpan> previous = std::exchange(m_math, mathSpans(text));
    if (previous.isEmpty() && m_math.isEmpty())
        return;
    updateMathPreamble();

    // A formula the edit left as it was is highlighted correctly already.
    // Any other one is refreshed, which covers the blocks QSyntaxHighlighter
    // does not revisit: an opening $$ lines above the edit, or math below a
    // code fence that the edit opened or closed.
    const auto map = [&](int p) {
        return mappedPosition(p, position, charsRemoved, charsAdded);
    };
    int i = 0;
    int j = 0;
    while (i < previous.size() || j < m_math.size()) {
        MathSpan old;
        if (i < previous.size()) {
            old = previous.at(i);
            old.start = map(old.start);
            old.end = map(old.end);
            old.outerStart = map(old.outerStart);
            old.outerEnd = map(old.outerEnd);
        }
        if (i < previous.size() && j < m_math.size() && sameMath(old, m_math.at(j))) {
            ++i;
            ++j;
        } else if (j >= m_math.size() || (i < previous.size() && old.start <= m_math.at(j).start)) {
            scheduleMathRefresh(old.start, qMax(old.start, old.end));
            ++i;
        } else {
            scheduleMathRefresh(m_math.at(j).start, m_math.at(j).end);
            ++j;
        }
    }
}

void MarkdownHighlighter::mathRendered(const QString &tex, bool display) {
    ++m_mathGeneration;
    for (const MathSpan &span : std::as_const(m_math)) {
        if (span.display == display && span.tex == tex)
            scheduleMathRefresh(span.start, span.end, m_mathRenderBatchMs);
    }
    // Cells find their formulas on their own, since a pipe ends a cell even
    // inside math; so look for the formula in the source of tables waiting on one.
    for (const Table &table : std::as_const(m_tables)) {
        const auto cached = m_tableRenders.constFind(table.source);
        if (cached != m_tableRenders.cend() && !cached->render->complete()
            && table.source.contains(tex)) {
            scheduleMathRefresh(table.start, table.end, m_mathRenderBatchMs);
        }
    }
}

void MarkdownHighlighter::documentLayoutChanged() {
    const QTextDocument *doc = document();
    if (!doc)
        return;

    // The space held for a formula depends on the editor font, and on the
    // text width for formulas scaled down to fit it; neither change reaches
    // the highlighter by itself.
    const bool fontChanged = doc->defaultFont() != m_mathFont;
    if (fontChanged || doc->textWidth() != m_mathTextWidth) {
        const qreal tablesBefore = tableAvailableWidth(m_mathTextWidth);
        const qreal narrower = qMin(doc->textWidth(), m_mathTextWidth) - 2 * doc->documentMargin();
        m_mathFont = doc->defaultFont();
        m_mathTextWidth = doc->textWidth();
        for (const MathSpan &span : std::as_const(m_math)) {
            const MathBlockData::Formula *formula = placedFormula(doc->findBlock(span.start), span);
            if (fontChanged || (formula && formula->box.width >= narrower - 0.5))
                scheduleMathRefresh(span.start, span.end);
        }
        if (fontChanged)
            refreshAllTables();
        else
            relayoutTables(tablesBefore);
    }
    emit mathLayoutChanged();
}

void MarkdownHighlighter::scheduleMathRefresh(int start, int end, int delay) {
    m_mathRefresh.append({start, end});
    if (!m_mathRefreshTimer.isActive() || m_mathRefreshTimer.remainingTime() > delay)
        m_mathRefreshTimer.start(delay);
}

void MarkdownHighlighter::refreshMath() {
    const QList<std::pair<int, int>> ranges = std::exchange(m_mathRefresh, {});
    QTextDocument *doc = document();
    if (!doc)
        return;

    QElapsedTimer cost;
    cost.start();
    // One edit block, so the editor re-renders once for the whole batch.
    const int last = doc->characterCount() - 1;
    QSet<int> refreshed;
    QTextCursor batch(doc);
    batch.beginEditBlock();
    for (auto [start, end] : ranges) {
        // A table's rows are laid out together: refresh the whole of it.
        for (const Table &table : std::as_const(m_tables)) {
            if (table.start <= end && start <= table.end) {
                start = qMin(start, table.start);
                end = qMax(end, table.end);
            }
        }
        const int stop = qBound(0, end, last);
        for (QTextBlock block = doc->findBlock(qBound(0, start, last));
             block.isValid() && block.position() <= stop; block = block.next()) {
            if (!refreshed.contains(block.blockNumber())) {
                refreshed.insert(block.blockNumber());
                rehighlightBlock(block);
            }
        }
    }
    batch.endEditBlock();
    m_mathRenderBatchMs = qBound(minimumMathRenderBatchMs, int(2 * cost.elapsed()),
                                 maximumMathRenderBatchMs);
}

int MarkdownHighlighter::mathSpanAt(int position) const {
    // The caret at either edge of a formula counts as inside it.
    const auto found = std::partition_point(m_math.cbegin(), m_math.cend(),
                                            [position](const MathSpan &span) {
        return span.outerEnd < position;
    });
    return found != m_math.cend() && found->outerStart <= position
               ? int(found - m_math.cbegin()) : -1;
}

int MarkdownHighlighter::firstMathSpanAfter(int position) const {
    return int(std::partition_point(m_math.cbegin(), m_math.cend(),
                                    [position](const MathSpan &span) {
        return span.end <= position;
    }) - m_math.cbegin());
}

void MarkdownHighlighter::highlightTableRow(const QString &text, int index) {
    const Table &table = m_tables.at(index);
    const std::shared_ptr<const TableRender> render = tableRender(table);
    const int line = int(table.lines.indexOf(currentBlock().position()));

    // The source hides, and each row of it holds the height of its row in the
    // grid: the header the first, the delimiter row none, every body row its
    // own. So the drawn rows sit about where their sources are.
    setFormat(0, int(text.size()), m_hiddenMarkerFormat);
    qreal height = line == 0 ? render->rowHeight(0)
                 : line >= 2 && line - 1 < render->rowCount() ? render->rowHeight(line - 1)
                                                              : 0;
    const qreal air = 0.25 * QFontMetricsF(document()->defaultFont()).height();
    if (line == 0)
        height += air;
    if (line == table.lines.size() - 1)
        height += air;
    if (height > 0 && !text.isEmpty())
        setFormat(0, 1, rowSpaceFormat(document(), currentBlock(), height, text.at(0)));

    auto data = std::make_unique<MathBlockData>();
    if (line == 0)
        data->table = render;
    setCurrentBlockUserData(data.release());
}

QList<MarkdownHighlighter::TablePlacement> MarkdownHighlighter::tablePlacements() const {
    QList<TablePlacement> placements;
    QTextDocument *doc = document();
    if (!doc)
        return placements;

    QAbstractTextDocumentLayout *layout = doc->documentLayout();
    for (const Table &table : m_tables) {
        const QTextBlock first = doc->findBlock(table.start);
        const auto *data = static_cast<const MathBlockData *>(first.userData());
        if (!data || !data->table || !first.layout() || first.layout()->lineCount() == 0)
            continue;

        // Centered between the lines its source holds; on the text column,
        // or centered on it when wider.
        const QTextBlock last = doc->findBlock(table.end);
        const QTextBlock after = last.next();
        const QRectF firstRect = layout->blockBoundingRect(first);
        const qreal top = firstRect.top();
        const qreal bottom = after.isValid() ? layout->blockBoundingRect(after).top()
                                             : layout->blockBoundingRect(last).bottom();
        const QTextLine line = first.layout()->lineAt(0);
        const qreal columnLeft = firstRect.left() + line.x();
        const qreal columnWidth = line.width();
        const QSizeF size = data->table->size();
        const qreal left = size.width() <= columnWidth
            ? columnLeft : columnLeft + (columnWidth - size.width()) / 2;
        placements.append({QRectF(QPointF(left, top + (bottom - top - size.height()) / 2), size),
                           QRectF(qMin(left, columnLeft), top, qMax(size.width(), columnWidth),
                                  bottom - top),
                           table.start, table.end, data->table});
    }
    return placements;
}

void MarkdownHighlighter::setTableWidth(qreal width) {
    if (qAbs(width - m_tableWidth) < 0.5)
        return;
    const qreal before = document() ? tableAvailableWidth(document()->textWidth()) : 0;
    m_tableWidth = width;
    if (document())
        relayoutTables(before);
}

qreal MarkdownHighlighter::tableAvailableWidth(qreal textWidth) const {
    const qreal column = textWidth > 0 ? textWidth - 2 * document()->documentMargin() : 0;
    return qMax(column, m_tableWidth);
}

void MarkdownHighlighter::updateTableIndex(const QString &text, int position, int charsRemoved,
                                           int charsAdded) {
    const QList<Table> previous = std::exchange(m_tables, tables(text));
    if (previous.isEmpty() && m_tables.isEmpty())
        return;

    // A table the edit left as it was is highlighted correctly already. Any
    // other is refreshed where it was and where it is: QSyntaxHighlighter
    // revisits only the rows the edit touched, and a table's rows depend on
    // one another.
    const auto map = [&](int p) {
        return mappedPosition(p, position, charsRemoved, charsAdded);
    };
    const auto kept = [&](const Table &old, const Table &table) {
        return map(old.start) == table.start && map(old.end) == table.end
               && old.source == table.source;
    };
    for (const Table &old : previous) {
        if (std::none_of(m_tables.cbegin(), m_tables.cend(),
                         [&](const Table &table) { return kept(old, table); })) {
            scheduleMathRefresh(map(old.start), qMax(map(old.start), map(old.end)));
        }
    }
    QSet<QString> sources;
    for (const Table &table : std::as_const(m_tables)) {
        sources.insert(table.source);
        if (std::none_of(previous.cbegin(), previous.cend(),
                         [&](const Table &old) { return kept(old, table); })) {
            scheduleMathRefresh(table.start, table.end);
        }
    }
    m_tableRenders.removeIf([&sources](const QHash<QString, CachedTable>::iterator &entry) {
        return !sources.contains(entry.key());
    });
}

int MarkdownHighlighter::tableAt(int position) const {
    // The caret at either edge of a table counts as inside it.
    const auto found = std::partition_point(m_tables.cbegin(), m_tables.cend(),
                                            [position](const Table &table) {
        return table.end < position;
    });
    return found != m_tables.cend() && found->start <= position
               ? int(found - m_tables.cbegin()) : -1;
}

std::shared_ptr<const TableRender> MarkdownHighlighter::tableRender(const Table &table) {
    // A layout waiting on formulas is redone once any has been typeset since.
    const auto cached = m_tableRenders.constFind(table.source);
    if (cached != m_tableRenders.cend()
        && (cached->render->complete() || cached->mathGeneration == m_mathGeneration)) {
        return cached->render;
    }

    TableRender::Style style;
    style.font = document()->defaultFont();
    style.text = m_boldFormat.foreground().color();
    style.rule = m_markerFormat.foreground().color();
    style.link = m_linkFormat.foreground().color();
    style.codeBackground = m_codeFormat.background().color();
    style.error = m_mathErrorFormat.foreground().color();
    const auto math = [this](const QString &tex, bool display, int position) {
        return m_mathRenderer ? m_mathRenderer->result(tex, display, position)
                              : std::optional<MathRenderer::Result>();
    };
    auto render = std::make_shared<const TableRender>(
        table, style, tableAvailableWidth(document()->textWidth()), math);
    m_tableRenders.insert(table.source, {render, m_mathGeneration});
    return render;
}

void MarkdownHighlighter::relayoutTables(qreal availableBefore) {
    const qreal available = tableAvailableWidth(document()->textWidth());
    if (qAbs(available - availableBefore) < 0.5)
        return;
    // A table narrower than both widths is laid out the same either way.
    const qreal narrower = qMin(available, availableBefore);
    QSet<QString> changed;
    for (auto entry = m_tableRenders.begin(); entry != m_tableRenders.end();) {
        if (narrower <= 0 || entry->render->naturalWidth() > narrower - 0.5) {
            changed.insert(entry.key());
            entry = m_tableRenders.erase(entry);
        } else {
            ++entry;
        }
    }
    for (const Table &table : std::as_const(m_tables)) {
        if (changed.contains(table.source))
            scheduleMathRefresh(table.start, table.end);
    }
}

void MarkdownHighlighter::refreshAllTables() {
    m_tableRenders.clear();
    for (const Table &table : std::as_const(m_tables))
        scheduleMathRefresh(table.start, table.end);
}
