#include "tablerender.h"

#include <QFontInfo>
#include <QFontMetricsF>
#include <QPainter>
#include <QRegularExpression>
#include <QSvgRenderer>
#include <QTextLayout>
#include <QtMath>

#include <algorithm>
#include <atomic>
#include <memory>

namespace {
// Holds a typeset formula's place in a cell's text; drawn transparent, with
// the formula painted over it.
constexpr QChar placeholder = QLatin1Char('x');

// Wide enough that no cell wraps: a cell's natural width.
constexpr qreal unwrapped = 1e6;

// Lines in a cell are a little more open than the font's own spacing.
constexpr qreal cellLineSpacing = 1.2;

std::atomic<quint64> nextSerial{1};

enum Flag : quint8 { Bold = 1, Italic = 2, Link = 4, Code = 8, Marker = 16 };

bool isAsciiPunctuation(QChar c) {
    static const QString punctuation = QStringLiteral("!\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~");
    return punctuation.contains(c);
}

int pixelSizeOf(const QFont &font) {
    return font.pixelSize() > 0 ? font.pixelSize() : QFontInfo(font).pixelSize();
}

// As wide as the formula, in a font size that makes its line as tall as the
// formula needs; the same room the editor holds for inline math.
QTextCharFormat formulaFormat(const QTextCharFormat &base, const QFont &font, qreal width,
                              qreal height, qreal depth) {
    const QFontMetricsF metrics(font);
    const qreal ascent = metrics.ascent();
    const qreal descent = metrics.descent();
    const qreal lineHeight = ascent + descent;
    const qreal scale = qMax((height - depth) / (ascent + 0.2 * lineHeight),
                             depth / (descent + 0.35 * lineHeight));
    const int pixelSize = qCeil(pixelSizeOf(font) * qMax<qreal>(1, scale));
    QFont spaceFont = font;
    spaceFont.setPixelSize(pixelSize);

    QTextCharFormat format = base;
    format.setForeground(Qt::transparent);
    format.setProperty(QTextFormat::FontPixelSize, pixelSize);
    format.setFontLetterSpacingType(QFont::AbsoluteSpacing);
    format.setFontLetterSpacing(width - QFontMetricsF(spaceFont).horizontalAdvance(placeholder));
    return format;
}

// Lays a cell's text out in lines of the given width; returns its height.
qreal layOut(QTextLayout &layout, qreal width) {
    layout.beginLayout();
    qreal y = 0;
    for (QTextLine line = layout.createLine(); line.isValid(); line = layout.createLine()) {
        line.setLineWidth(width);
        const qreal spaced = line.height() * cellLineSpacing;
        line.setPosition(QPointF(0, y + (spaced - line.height()) / 2));
        y += spaced;
    }
    layout.endLayout();
    return y;
}

qreal widestLine(const QTextLayout &layout) {
    qreal widest = 0;
    for (int i = 0; i < layout.lineCount(); ++i)
        widest = qMax(widest, layout.lineAt(i).naturalTextWidth());
    return widest;
}

qreal sum(const QList<qreal> &values) {
    qreal total = 0;
    for (const qreal value : values)
        total += value;
    return total;
}

// The interval of sorted edges that holds a coordinate, clamped to the grid.
int intervalAt(const QList<qreal> &edges, qreal coordinate) {
    const auto above = std::upper_bound(edges.cbegin(), edges.cend(), coordinate);
    return qBound(0, int(above - edges.cbegin()) - 1, int(edges.size()) - 2);
}
}

struct TableRender::Cell {
    struct Formula {
        int index; // of its placeholder in text
        qreal width;
        qreal height;
        qreal depth;
        QByteArray svg;
    };

    Cell(const QString &source, int offset, int position, bool header, Qt::Alignment alignment,
         const Style &style, const MathLookup &math, bool *pending);

    QString text; // what the cell shows
    // For each shown character, and one past the last, where it comes from
    // in the table's source.
    QList<int> sources;
    QList<Formula> formulas;
    std::unique_ptr<QTextLayout> layout;
    qreal minimumWidth = 0;
    qreal naturalWidth = 0;
    qreal height = 0;
    QPointF origin; // where the layout is drawn, unscaled
};

// Source is the cell's text, offset where it starts in the table's source and
// position where it starts in the document.
TableRender::Cell::Cell(const QString &source, int offset, int position, bool header,
                        Qt::Alignment alignment, const Style &style, const MathLookup &math,
                        bool *pending) {
    const QList<MarkdownHighlighter::MathSpan> spans = MarkdownHighlighter::mathSpans(source);
    QList<MarkdownHighlighter::Span> masked;
    QString maskedSource = source;
    for (const MarkdownHighlighter::MathSpan &span : spans) {
        masked.append({span.start, span.end - span.start});
        maskedSource.replace(span.start, span.end - span.start,
                             QString(span.end - span.start, QChar(0xE000)));
    }

    // What each source character is: shown in which style, or a hidden marker.
    QList<quint8> flags(source.size(), 0);
    static const QRegularExpression codeRe(QStringLiteral("`([^`]+)`"));
    for (auto matches = codeRe.globalMatch(maskedSource); matches.hasNext();) {
        const QRegularExpressionMatch match = matches.next();
        flags[match.capturedStart(0)] |= Marker;
        flags[match.capturedEnd(0) - 1] |= Marker;
        for (qsizetype i = match.capturedStart(1); i < match.capturedEnd(1); ++i)
            flags[i] |= Code;
    }
    for (const MarkdownHighlighter::InlineMarkup &item :
         MarkdownHighlighter::inlineMarkup(source, masked)) {
        const bool inCode = std::any_of(std::begin(item.markers), std::end(item.markers),
                                        [&flags](const MarkdownHighlighter::Span &marker) {
                                            return marker.length > 0 && (flags[marker.start] & Code);
                                        });
        if (inCode)
            continue;
        const quint8 flag = item.kind == MarkdownHighlighter::InlineKind::Bold ? Bold
            : item.kind == MarkdownHighlighter::InlineKind::Italic           ? Italic
                                                                              : Link;
        for (int i = item.content.start; i < item.content.start + item.content.length; ++i)
            flags[i] |= flag;
        for (const MarkdownHighlighter::Span &marker : item.markers) {
            for (int i = marker.start; i < marker.start + marker.length; ++i)
                flags[i] |= Marker;
        }
    }

    QTextCharFormat base;
    base.setForeground(style.text);
    QFont baseFont = style.font;
    if (header) {
        base.setFontWeight(QFont::Bold);
        baseFont.setWeight(QFont::Bold);
    }
    const qreal ex = QFontMetricsF(style.font).xHeight();

    QList<QTextCharFormat> formats;
    const auto show = [&](QChar c, int from, const QTextCharFormat &format) {
        text.append(c);
        sources.append(offset + from);
        formats.append(format);
    };
    qsizetype nextSpan = 0;
    for (int i = 0; i < source.size();) {
        if (nextSpan < spans.size() && spans.at(nextSpan).start == i) {
            const MarkdownHighlighter::MathSpan &span = spans.at(nextSpan++);
            const std::optional<MathRenderer::Result> result =
                math ? math(span.tex, span.display, position + i) : std::nullopt;
            if (result && result->ok) {
                const Formula formula{int(text.size()), result->width * ex, result->height * ex,
                                      result->depth * ex, result->svg};
                formulas.append(formula);
                show(placeholder, i, formulaFormat(base, baseFont, formula.width, formula.height,
                                                   formula.depth));
            } else {
                // Its source shows while MathJax is still typesetting it, and
                // in the error colour if MathJax failed.
                if (!result)
                    *pending = true;
                QTextCharFormat format = base;
                if (result)
                    format.setForeground(style.error);
                for (int j = span.start; j < span.end; ++j)
                    show(source.at(j), j, format);
            }
            i = span.end;
            continue;
        }

        const quint8 flag = flags.at(i);
        if (flag & Marker) {
            ++i;
            continue;
        }
        QTextCharFormat format = base;
        if (flag & Bold)
            format.setFontWeight(QFont::Bold);
        if (flag & Italic)
            format.setFontItalic(true);
        if (flag & Link) {
            format.setForeground(style.link);
            format.setFontUnderline(true);
        }
        if (flag & Code)
            format.setBackground(style.codeBackground);

        // A backslash escapes punctuation, and in code only the pipe, which
        // tables escape everywhere.
        const QChar c = source.at(i);
        const QChar after = i + 1 < source.size() ? source.at(i + 1) : QChar();
        if (c == QLatin1Char('\\')
            && ((flag & Code) ? after == QLatin1Char('|') : isAsciiPunctuation(after))) {
            show(after, i, format);
            i += 2;
            continue;
        }
        show(c, i, format);
        ++i;
    }
    sources.append(offset + int(source.size()));

    QList<QTextLayout::FormatRange> ranges;
    for (int i = 0; i < formats.size(); ++i) {
        if (!ranges.isEmpty() && ranges.last().format == formats.at(i))
            ++ranges.last().length;
        else
            ranges.append({i, 1, formats.at(i)});
    }

    layout = std::make_unique<QTextLayout>(text, style.font);
    QTextOption option(alignment);
    option.setWrapMode(QTextOption::WordWrap);
    layout->setTextOption(option);
    layout->setFormats(ranges);
    layout->setCacheEnabled(true);
    layOut(*layout, 0);
    minimumWidth = widestLine(*layout);
    layOut(*layout, unwrapped);
    naturalWidth = widestLine(*layout);
}

TableRender::TableRender(const MarkdownHighlighter::Table &table, const Style &style,
                         qreal availableWidth, const MathLookup &math)
    : m_serial(nextSerial.fetch_add(1)), m_style(style) {
    const int columns = int(table.alignments.size());
    const int pixelSize = pixelSizeOf(style.font);
    const qreal hPad = qRound(0.6 * pixelSize);
    const qreal vPad = qRound(0.25 * pixelSize);

    QList<qreal> minimum(columns, 0);
    QList<qreal> natural(columns, 0);
    m_rows.reserve(table.rows.size());
    for (qsizetype r = 0; r < table.rows.size(); ++r) {
        std::vector<Cell> &cells = m_rows.emplace_back();
        cells.reserve(columns);
        for (int c = 0; c < columns; ++c) {
            const MarkdownHighlighter::Span span = table.rows.at(r).at(c);
            const int offset = span.start - table.start;
            bool pending = false;
            const Cell &cell = cells.emplace_back(table.source.mid(offset, span.length), offset,
                                                  span.start, r == 0, table.alignments.at(c),
                                                  style, math, &pending);
            m_complete = m_complete && !pending;
            minimum[c] = qMax(minimum.at(c), qreal(qCeil(cell.minimumWidth)));
            natural[c] = qMax(natural.at(c), qreal(qCeil(cell.naturalWidth)));
        }
    }

    // Natural widths when they fit; otherwise each column keeps its longest
    // word or formula and shares the rest in proportion to what wrapping
    // costs it, as a browser lays out a table.
    const qreal chrome = (columns + 1) * m_border + columns * 2 * hPad;
    const qreal room = availableWidth - chrome;
    const qreal sumMinimum = sum(minimum);
    const qreal sumNatural = sum(natural);
    m_naturalWidth = sumNatural + chrome;
    QList<qreal> widths = natural;
    if (availableWidth > 0 && sumNatural > room) {
        if (sumMinimum >= room) {
            widths = minimum;
        } else {
            const qreal share = (room - sumMinimum) / (sumNatural - sumMinimum);
            for (int c = 0; c < columns; ++c)
                widths[c] = qFloor(minimum.at(c) + (natural.at(c) - minimum.at(c)) * share);
        }
    }

    qreal x = 0;
    for (int c = 0; c < columns; ++c) {
        m_columnLefts.append(x);
        x += m_border + 2 * hPad + widths.at(c);
    }
    m_columnLefts.append(x);

    qreal y = 0;
    for (std::vector<Cell> &cells : m_rows) {
        qreal content = 0;
        for (int c = 0; c < columns; ++c) {
            cells[c].height = layOut(*cells[c].layout, widths.at(c));
            content = qMax(content, cells[c].height);
        }
        for (int c = 0; c < columns; ++c) {
            // On whole pixels, so text is not drawn between them.
            cells[c].origin = QPointF(m_columnLefts.at(c) + m_border + hPad,
                                      qRound(y + m_border + vPad + (content - cells[c].height) / 2));
        }
        m_rowTops.append(y);
        y += m_border + 2 * vPad + qCeil(content);
    }
    m_rowTops.append(y);

    m_size = QSizeF(x + m_border, y + m_border);
    if (availableWidth > 0 && m_size.width() > availableWidth)
        m_scale = availableWidth / m_size.width();
    m_minimumWidths.reserve(columns);
    for (int c = 0; c < columns; ++c)
        m_minimumWidths.append(m_border + 2 * hPad + minimum.at(c));
}

TableRender::~TableRender() = default;

QSizeF TableRender::size() const {
    return m_size * m_scale;
}

qreal TableRender::rowHeight(int row) const {
    const qreal closing = row == rowCount() - 1 ? m_border : 0;
    return (m_rowTops.at(row + 1) - m_rowTops.at(row) + closing) * m_scale;
}

qreal TableRender::columnMinimumWidth(int column) const {
    return m_minimumWidths.at(column);
}

void TableRender::paint(QPainter *painter) const {
    painter->save();
    painter->scale(m_scale, m_scale);
    for (const qreal top : m_rowTops)
        painter->fillRect(QRectF(0, top, m_size.width(), m_border), m_style.rule);
    for (const qreal left : m_columnLefts)
        painter->fillRect(QRectF(left, 0, m_border, m_size.height()), m_style.rule);

    const QByteArray color = m_style.text.name().toLatin1();
    for (const std::vector<Cell> &cells : m_rows) {
        for (const Cell &cell : cells) {
            cell.layout->draw(painter, cell.origin);
            for (const Cell::Formula &formula : cell.formulas) {
                const QTextLine line = cell.layout->lineForTextPosition(formula.index);
                if (!line.isValid())
                    continue;
                const qreal left = cell.origin.x() + line.cursorToX(formula.index);
                const qreal baseline = cell.origin.y() + line.y() + line.ascent();
                QByteArray svg = formula.svg;
                svg.replace("currentColor", color);
                QSvgRenderer renderer(svg);
                renderer.render(painter, QRectF(left, baseline - formula.height + formula.depth,
                                                formula.width, formula.height));
            }
        }
    }
    painter->restore();
}

int TableRender::positionAt(const QPointF &point) const {
    const QPointF unscaled = point / m_scale;
    const Cell &cell = m_rows.at(intervalAt(m_rowTops, unscaled.y()))
                           .at(intervalAt(m_columnLefts, unscaled.x()));
    const QPointF local = unscaled - cell.origin;
    int line = 0;
    while (line + 1 < cell.layout->lineCount()
           && local.y() >= cell.layout->lineAt(line + 1).y())
        ++line;
    const int shown = cell.layout->lineAt(line).xToCursor(local.x());
    return cell.sources.at(qBound(0, shown, int(cell.sources.size()) - 1));
}
