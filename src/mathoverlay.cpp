#include "mathoverlay.h"

#include "backend.h"
#include "tablerender.h"

#include <QHash>
#include <QImage>
#include <QMouseEvent>
#include <QPainter>
#include <QQuickWindow>
#include <QSGImageNode>
#include <QSGNode>
#include <QSGRectangleNode>
#include <QSGTexture>
#include <QSvgRenderer>
#include <QtMath>

namespace {
// Owns the formula textures, so they are released on the render thread
// together with the node tree. A transform node rather than a plain one: the
// software renderer only positions children added later under a node whose
// transform it has recorded, and it records none for plain nodes.
class MathNode : public QSGTransformNode {
public:
    ~MathNode() override { qDeleteAll(textures); }
    QHash<QByteArray, QSGTexture *> textures;
};

QByteArray textureKey(const QByteArray &svg, const QSize &pixels, const QColor &color) {
    return QByteArray::number(quint64(qHash(svg))) + ' ' + QByteArray::number(pixels.width())
           + 'x' + QByteArray::number(pixels.height()) + ' ' + color.name().toLatin1();
}

QImage rasterize(const QByteArray &svg, const QSize &pixels, const QColor &color) {
    QByteArray colored = svg;
    colored.replace("currentColor", color.name().toLatin1());
    QImage image(pixels, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    QSvgRenderer renderer(colored);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    renderer.render(&painter, QRectF(QPointF(0, 0), QSizeF(pixels)));
    return image;
}

// Whole device pixels, so a formula's texture maps one to one onto the screen.
QRectF snapped(const QRectF &rect, qreal dpr) {
    const QPointF topLeft(qRound(rect.x() * dpr) / dpr, qRound(rect.y() * dpr) / dpr);
    return QRectF(topLeft, QSizeF(qRound(rect.width() * dpr) / dpr,
                                  qRound(rect.height() * dpr) / dpr));
}
}

namespace {
// Takes the presses on rendered tables. Qt Quick only offers a press to an
// item whose rectangle holds it, and the overlay's own is empty, so this one
// spans the tables, which a wide one makes reach left of the editor; within
// it, only the tables themselves count, and the rest goes to the editor.
class TableHitArea : public QQuickItem {
public:
    explicit TableHitArea(MathOverlay *overlay) : QQuickItem(overlay), m_overlay(overlay) {
        setAcceptedMouseButtons(Qt::LeftButton);
        setCursor(Qt::IBeamCursor);
    }

    bool contains(const QPointF &point) const override {
        return m_overlay->tablePositionAt(mapToItem(m_overlay, point)) >= 0;
    }

protected:
    void mousePressEvent(QMouseEvent *event) override {
        const int position = m_overlay->tablePositionAt(mapToItem(m_overlay, event->position()));
        if (position < 0) {
            event->ignore();
            return;
        }
        event->accept();
        emit m_overlay->tableClicked(position);
    }

private:
    MathOverlay *m_overlay;
};
}

MathOverlay::MathOverlay(QQuickItem *parent) : QQuickItem(parent) {
    setFlag(ItemHasContents);
    m_tableHitArea = new TableHitArea(this);
}

QObject *MathOverlay::source() const {
    return m_source.data();
}

void MathOverlay::setSource(QObject *source) {
    Backend *backend = qobject_cast<Backend *>(source);
    if (m_source == backend)
        return;
    if (m_source)
        disconnect(m_source, nullptr, this, nullptr);
    m_source = backend;
    // Placements are read in updatePolish, right before the frame is synced,
    // so formulas never trail a frame behind the text they sit in.
    if (backend)
        connect(backend, &Backend::mathPlacementsChanged, this, &QQuickItem::polish);
    polish();
    emit sourceChanged();
}

void MathOverlay::setColor(const QColor &color) {
    if (m_color == color)
        return;
    m_color = color;
    update();
    emit colorChanged();
}

void MathOverlay::setSelectionColor(const QColor &color) {
    if (m_selectionColor == color)
        return;
    m_selectionColor = color;
    update();
    emit selectionColorChanged();
}

void MathOverlay::setSelectionStart(int position) {
    if (m_selectionStart == position)
        return;
    m_selectionStart = position;
    update();
    emit selectionStartChanged();
}

void MathOverlay::setSelectionEnd(int position) {
    if (m_selectionEnd == position)
        return;
    m_selectionEnd = position;
    update();
    emit selectionEndChanged();
}

void MathOverlay::updatePolish() {
    m_placements = m_source ? m_source->mathPlacements()
                            : QList<MarkdownHighlighter::MathPlacement>();
    m_tables = m_source ? m_source->tablePlacements()
                        : QList<MarkdownHighlighter::TablePlacement>();

    // Tables are painted here, on the GUI thread their layouts live on, and
    // only turned into textures when the frame is synced.
    const qreal dpr = window() ? window()->effectiveDevicePixelRatio() : 1;
    QHash<quint64, QImage> images;
    for (const MarkdownHighlighter::TablePlacement &table : std::as_const(m_tables)) {
        // Painted one to one with the screen's pixels, so its text stays sharp.
        const QSize pixels(qCeil(table.image.width() * dpr), qCeil(table.image.height() * dpr));
        const quint64 serial = table.render->serial();
        if (pixels.isEmpty() || images.contains(serial))
            continue;
        QImage image = m_tableImages.value(serial);
        if (image.size() != pixels) {
            image = QImage(pixels, QImage::Format_ARGB32_Premultiplied);
            image.fill(Qt::transparent);
            image.setDevicePixelRatio(dpr);
            QPainter painter(&image);
            painter.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing);
            table.render->paint(&painter);
        }
        images.insert(serial, image);
    }
    m_tableImages = images;

    QRectF tables;
    for (const MarkdownHighlighter::TablePlacement &table : std::as_const(m_tables))
        tables = tables.united(table.image);
    m_tableHitArea->setPosition(tables.topLeft());
    m_tableHitArea->setSize(tables.size());
    update();
}

void MathOverlay::itemChange(ItemChange change, const ItemChangeData &value) {
    if (change == ItemDevicePixelRatioHasChanged)
        polish();
    QQuickItem::itemChange(change, value);
}

int MathOverlay::tablePositionAt(const QPointF &point) const {
    for (const MarkdownHighlighter::TablePlacement &table : std::as_const(m_tables)) {
        if (table.image.contains(point))
            return table.start + table.render->positionAt(point - table.image.topLeft());
    }
    return -1;
}

QSGNode *MathOverlay::updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *) {
    auto *root = static_cast<MathNode *>(oldNode);
    if (!root)
        root = new MathNode;
    while (QSGNode *child = root->firstChild()) {
        root->removeChildNode(child);
        delete child;
    }

    const qreal dpr = window()->effectiveDevicePixelRatio();
    QHash<QByteArray, QSGTexture *> used;
    for (const MarkdownHighlighter::MathPlacement &placement : std::as_const(m_placements)) {
        // A selected formula's source character is drawn in the selected
        // text colour, whatever its format says; cover it with the selection.
        const bool selected = m_selectionStart <= placement.position
                              && placement.position < m_selectionEnd;
        if (selected && m_selectionColor.alpha() > 0) {
            QSGRectangleNode *backing = window()->createRectangleNode();
            backing->setRect(snapped(placement.backing, dpr));
            backing->setColor(m_selectionColor);
            root->appendChildNode(backing);
        }

        const QRectF rect = snapped(placement.image, dpr);
        const QSize pixels = (rect.size() * dpr).toSize();
        if (pixels.isEmpty())
            continue;
        const QByteArray key = textureKey(placement.svg, pixels, m_color);
        QSGTexture *texture = used.value(key);
        if (!texture)
            texture = root->textures.take(key);
        if (!texture)
            texture = window()->createTextureFromImage(rasterize(placement.svg, pixels, m_color));
        used.insert(key, texture);

        QSGImageNode *image = window()->createImageNode();
        image->setTexture(texture);
        image->setOwnsTexture(false);
        image->setFiltering(QSGTexture::Linear);
        image->setRect(rect);
        root->appendChildNode(image);
    }

    for (const MarkdownHighlighter::TablePlacement &table : std::as_const(m_tables)) {
        // Selected source rows are drawn in the selected text colour, whatever
        // their format says; cover them with the selection.
        const bool selected = m_selectionStart < m_selectionEnd
                              && m_selectionStart < table.end && table.start < m_selectionEnd;
        if (selected && m_selectionColor.alpha() > 0) {
            QSGRectangleNode *backing = window()->createRectangleNode();
            backing->setRect(snapped(table.backing, dpr));
            backing->setColor(m_selectionColor);
            root->appendChildNode(backing);
        }

        const quint64 serial = table.render->serial();
        const QImage picture = m_tableImages.value(serial);
        if (picture.isNull())
            continue;
        const QByteArray key = "table " + QByteArray::number(serial) + ' '
                               + QByteArray::number(picture.width()) + 'x'
                               + QByteArray::number(picture.height());
        QSGTexture *texture = used.value(key);
        if (!texture)
            texture = root->textures.take(key);
        if (!texture)
            texture = window()->createTextureFromImage(picture);
        used.insert(key, texture);

        QSGImageNode *image = window()->createImageNode();
        image->setTexture(texture);
        image->setOwnsTexture(false);
        image->setFiltering(QSGTexture::Linear);
        const QRectF at = snapped(table.image, dpr);
        image->setRect(QRectF(at.topLeft(), QSizeF(picture.size()) / dpr));
        root->appendChildNode(image);
    }
    qDeleteAll(root->textures);
    root->textures = used;
    return root;
}
