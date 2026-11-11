#pragma once

#include <QColor>
#include <QFont>
#include <QList>
#include <QPointF>
#include <QSizeF>

#include <functional>
#include <optional>
#include <vector>

#include "markdownhighlighter.h"
#include "mathrenderer.h"

class QPainter;

// A Markdown table laid out as a grid, which the overlay paints over the
// table's hidden source. Cells show their inline markup and their math
// typeset. Columns take their natural widths when the table fits, wrap their
// words when it does not, and the grid is scaled down only when even its
// longest words and formulas do not fit.
class TableRender {
public:
    struct Style {
        QFont font;
        QColor text;
        QColor rule;
        QColor link;
        QColor codeBackground;
        QColor error;
    };

    // A formula's typeset result, or nothing while MathJax is still at it.
    // Position is where the formula is in the document.
    using MathLookup = std::function<std::optional<MathRenderer::Result>(
        const QString &tex, bool display, int position)>;

    // Laid out to fit availableWidth; zero or less leaves every column its
    // natural width.
    TableRender(const MarkdownHighlighter::Table &table, const Style &style,
                qreal availableWidth, const MathLookup &math);
    ~TableRender();
    TableRender(const TableRender &) = delete;
    TableRender &operator=(const TableRender &) = delete;

    QSizeF size() const;               // as drawn, scale included
    qreal scale() const { return m_scale; }
    qreal naturalWidth() const { return m_naturalWidth; } // unwrapped, unscaled
    int rowCount() const { return int(m_rowTops.size()) - 1; }
    int columnCount() const { return int(m_columnLefts.size()) - 1; }
    qreal rowHeight(int row) const;    // as drawn, the closing rule in the last
    // A column's left edge, and the narrowest it may be with its rule and
    // padding, unscaled.
    qreal columnLeft(int column) const { return m_columnLefts.at(column); }
    qreal columnMinimumWidth(int column) const;
    bool complete() const { return m_complete; } // no formula still being typeset
    quint64 serial() const { return m_serial; }  // unique to this layout

    // Paints the grid at the painter's origin, at size().
    void paint(QPainter *painter) const;
    // The offset in the table's source of the character nearest a point of the
    // drawn grid, so a click opens the source where it landed.
    int positionAt(const QPointF &point) const;

private:
    struct Cell;

    std::vector<std::vector<Cell>> m_rows;
    QList<qreal> m_rowTops;     // the rule above each row, and the closing one
    QList<qreal> m_columnLefts; // the rule left of each column, and the closing one
    QList<qreal> m_minimumWidths;
    QSizeF m_size;              // unscaled
    qreal m_border = 1;
    qreal m_scale = 1;
    qreal m_naturalWidth = 0;
    bool m_complete = true;
    quint64 m_serial = 0;
    Style m_style;
};
