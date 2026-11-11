#include <QtTest>
#include <QFont>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>

#include <algorithm>

#include "backend.h"
#include "markdownhighlighter.h"
#include "mathoverlay.h"
#include "mathrenderer.h"
#include "tablerender.h"

class OmawriteTest : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() {
        QVERIFY(m_settingsDirectory.isValid());
        // Keep typeset formulas out of the real cache directory.
        QVERIFY(qputenv("XDG_CACHE_HOME", m_settingsDirectory.filePath(QStringLiteral("cache")).toUtf8()));
        QQuickStyle::setStyle(QStringLiteral("Material"));
        qmlRegisterType<MathOverlay>("Omawrite", 1, 0, "MathOverlay");
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope,
                           m_settingsDirectory.path());
    }

    void countsWords() {
        QCOMPARE(Backend::countWords(QStringLiteral("one two-three don't 42")), 4);
        QCOMPARE(Backend::countWords(QStringLiteral("你好 世界")), 2);
        QCOMPARE(Backend::countWords(QString()), 0);
    }

    void normalizesLinks() {
        QCOMPARE(Backend::normalizedLinkUrl(QStringLiteral("www.example.com/path")),
                 QStringLiteral("https://www.example.com/path"));
        QCOMPARE(Backend::normalizedLinkUrl(QStringLiteral("mailto:writer@example.com")),
                 QStringLiteral("mailto:writer@example.com"));
        QVERIFY(Backend::normalizedLinkUrl(QStringLiteral("example.com")).isEmpty());
        QVERIFY(Backend::normalizedLinkUrl(QStringLiteral("file:///tmp/private")).isEmpty());
    }

    void suggestsSafeNames() {
        QCOMPARE(Backend::suggestedFileName(QStringLiteral("My first draft\nBody")),
                 QStringLiteral("My first draft.md"));
        QCOMPARE(Backend::suggestedFileName(QStringLiteral("A/B")), QStringLiteral("A-B.md"));
        QCOMPARE(Backend::suggestedFileName(QString()), QStringLiteral("Untitled.md"));
        QCOMPARE(Backend::suggestedFileName(QStringLiteral("Already.md")),
                 QStringLiteral("Already.md"));
    }

    void findsInlineMarkdownRanges() {
        const auto markup = MarkdownHighlighter::inlineMarkup(
            QStringLiteral("**bold** and *italic* and [site](https://example.com)"));
        QCOMPARE(markup.size(), 3);
        QCOMPARE(markup.at(0).content.start, 2);
        QCOMPARE(markup.at(0).content.length, 4);
        QCOMPARE(markup.at(2).content.length, 4);
        QCOMPARE(markup.at(2).markers[0].length, 1);
    }

    void findsMath() {
        const auto spans = [](const char *text) {
            return MarkdownHighlighter::mathSpans(QString::fromUtf8(text));
        };

        auto found = spans("a $x^2$ b");
        QCOMPARE(found.size(), 1);
        QCOMPARE(found.at(0).start, 2);
        QCOMPARE(found.at(0).end, 7);
        QCOMPARE(found.at(0).tex, QStringLiteral("x^2"));
        QVERIFY(!found.at(0).display);

        QVERIFY(spans("costs $5 and $10 each").isEmpty());
        QVERIFY(spans("$ x$ and $x $").isEmpty());
        QVERIFY(spans("a \\$x\\$ b").isEmpty());
        QVERIFY(spans("costs $5, see `$x$`").isEmpty());
        QVERIFY(spans("```\n$x$\n```").isEmpty());

        found = spans("then \\(a+b\\) done");
        QCOMPARE(found.size(), 1);
        QCOMPARE(found.at(0).tex, QStringLiteral("a+b"));
        QCOMPARE(found.at(0).delimiter, 2);
        QVERIFY(!found.at(0).display);

        found = spans("  $$\\int f$$ ");
        QCOMPARE(found.size(), 1);
        QVERIFY(found.at(0).display);
        QVERIFY(found.at(0).standalone);
        QCOMPARE(found.at(0).tex, QStringLiteral("\\int f"));
        QVERIFY(!spans("text $$x$$ more").at(0).standalone);

        found = spans("para\n\n$$\n\\begin{aligned}a&=b\\end{aligned}\n$$\nafter $y$");
        QCOMPARE(found.size(), 2);
        QVERIFY(found.at(0).standalone);
        QCOMPARE(found.at(0).tex, QStringLiteral("\n\\begin{aligned}a&=b\\end{aligned}\n"));
        QCOMPARE(found.at(1).tex, QStringLiteral("y"));

        found = spans("\\[\nx\n\\]");
        QCOMPARE(found.size(), 1);
        QVERIFY(found.at(0).standalone);
        QCOMPARE(spans("\\[x\\]").size(), 1);
        // Markdown prose escapes brackets the same way.
        QVERIFY(spans("see \\[1\\] and \\[sic\\]").isEmpty());

        // An unclosed $$ ends at the blank line instead of swallowing the rest.
        found = spans("$$\nx\n\ny $z$");
        QCOMPARE(found.size(), 1);
        QCOMPARE(found.at(0).tex, QStringLiteral("z"));
    }

    void masksMathFromInlineMarkup() {
        const QString text = QStringLiteral("$x_1 + y_2$ and _it_");
        const auto math = MarkdownHighlighter::mathSpans(text);
        QCOMPARE(math.size(), 1);
        const auto markup = MarkdownHighlighter::inlineMarkup(
            text, {{math.at(0).start, math.at(0).end - math.at(0).start}});
        QCOMPARE(markup.size(), 1);
        QCOMPARE(markup.at(0).kind, MarkdownHighlighter::InlineKind::Italic);
        QCOMPARE(markup.at(0).content.start, int(text.indexOf(QStringLiteral("it"))));
    }

    void findsTables() {
        const auto tables = [](const QString &text) { return MarkdownHighlighter::tables(text); };
        const auto cell = [](const QString &text, const MarkdownHighlighter::Span &span) {
            return text.mid(span.start, span.length);
        };

        QString text = QStringLiteral("intro\n| a | b |\n|:--|:-:|\n| 1 | 2 |\n\nafter");
        auto found = tables(text);
        QCOMPARE(found.size(), 1);
        QCOMPARE(found.at(0).start, int(text.indexOf(u'|')));
        QCOMPARE(found.at(0).end, int(text.indexOf(QStringLiteral("\n\nafter"))));
        QCOMPARE(found.at(0).source, text.mid(found.at(0).start, found.at(0).end - found.at(0).start));
        QCOMPARE(found.at(0).lines.size(), 3);
        QCOMPARE(found.at(0).alignments, (QList<Qt::Alignment>{Qt::AlignLeft, Qt::AlignHCenter}));
        QCOMPARE(found.at(0).rows.size(), 2);
        QCOMPARE(cell(text, found.at(0).rows.at(0).at(1)), QStringLiteral("b"));
        QCOMPARE(cell(text, found.at(0).rows.at(1).at(0)), QStringLiteral("1"));

        // An escaped pipe stays in its cell; any other splits, in math too, as on GitHub.
        text = QStringLiteral("| a \\| b | $x|y$ |\n|---|---|--:|");
        found = tables(text);
        QCOMPARE(found.size(), 1);
        QCOMPARE(found.at(0).alignments.at(2), Qt::AlignRight);
        QCOMPARE(cell(text, found.at(0).rows.at(0).at(0)), QStringLiteral("a \\| b"));
        QCOMPARE(cell(text, found.at(0).rows.at(0).at(2)), QStringLiteral("y$"));

        // Missing cells are empty and extra ones dropped; a line without a pipe ends the table.
        text = QStringLiteral("|a|b|\n|-|-|\n|1|\n|1|2|3|\nplain\n|x|y|");
        found = tables(text);
        QCOMPARE(found.size(), 1);
        QCOMPARE(found.at(0).rows.size(), 3);
        QCOMPARE(found.at(0).rows.at(1).at(1).length, 0);
        QCOMPARE(cell(text, found.at(0).rows.at(2).at(1)), QStringLiteral("2"));
        QCOMPARE(found.at(0).rows.at(2).size(), 2);

        // Not tables: unequal header and delimiter, a setext heading, a rule, code.
        QVERIFY(tables(QStringLiteral("|a|b|\n|-|")).isEmpty());
        QVERIFY(tables(QStringLiteral("a | b\n---")).isEmpty());
        QVERIFY(tables(QStringLiteral("| a |\n| b |")).isEmpty());
        QVERIFY(tables(QStringLiteral("```\n|a|b|\n|-|-|\n```")).isEmpty());
        QVERIFY(tables(QStringLiteral("    |a|b|\n    |-|-|")).isEmpty());
    }

    void laysOutTablesWithinTheirColumns() {
        // The formula's column has a short header, so the formula sets its width.
        const QString text = QStringLiteral(
            "| Dataset | Mean | w/o residual (fixed configuration) |\n|---|---|--:|\n"
            "| Amazon-ratings | $91.07 \\pm 0.42$ | **73.48** |\n");
        const auto found = MarkdownHighlighter::tables(text);
        QCOMPARE(found.size(), 1);
        TableRender::Style style;
        style.font = QFont(QStringLiteral("iA Writer Mono S"));
        style.font.setPixelSize(20);
        style.text = Qt::black;
        style.rule = Qt::gray;
        const auto math = [](const QString &, bool, int) {
            MathRenderer::Result result;
            result.ok = true;
            result.svg = "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 1 1'/>";
            result.width = 12;
            result.height = 1.5;
            result.depth = 0.3;
            return std::optional<MathRenderer::Result>(result);
        };
        const auto fitsItsColumns = [](const TableRender &render) {
            for (int c = 0; c < render.columnCount(); ++c) {
                if (render.columnLeft(c + 1) - render.columnLeft(c) < render.columnMinimumWidth(c) - 0.01)
                    return false;
            }
            return true;
        };

        const TableRender natural(found.at(0), style, 0, math);
        QVERIFY(natural.complete());
        QCOMPARE(natural.scale(), 1.0);
        QCOMPARE(natural.rowCount(), 2);
        QCOMPARE(natural.size().width(), natural.naturalWidth());

        // Narrower: the words wrap, but no column gets narrower than its
        // longest word or formula.
        const qreal squeezed = natural.naturalWidth() * 0.8;
        const TableRender wrapped(found.at(0), style, squeezed, math);
        QCOMPARE(wrapped.scale(), 1.0);
        QVERIFY(wrapped.size().width() <= squeezed);
        QVERIFY(wrapped.size().height() > natural.size().height());
        QVERIFY(fitsItsColumns(wrapped));

        // Narrower than its longest words: the whole grid is scaled down.
        const TableRender scaled(found.at(0), style, 120, math);
        QVERIFY(scaled.scale() < 1);
        QCOMPARE(qRound(scaled.size().width()), 120);
        QVERIFY(fitsItsColumns(scaled));

        // A click lands on the source under it: the start of the first body cell.
        const int amazon = int(text.indexOf(QStringLiteral("Amazon")));
        const int clicked = natural.positionAt(
            QPointF(natural.columnLeft(0) + 13, natural.rowHeight(0) + natural.rowHeight(1) / 2));
        QVERIFY2(clicked >= amazon && clicked <= amazon + 1, qPrintable(QString::number(clicked)));
    }

    void rendersMathWithMathJax() {
        MathRenderer renderer;
        QSignalSpy renderedSpy(&renderer, &MathRenderer::rendered);
        QVERIFY(!renderer.result(QStringLiteral("\\frac{a}{b}"), false));
        QVERIFY(!renderer.result(QStringLiteral("\\frac{a"), false));
        QTRY_COMPARE_WITH_TIMEOUT(renderedSpy.count(), 2, 20000);

        const auto rendered = renderer.result(QStringLiteral("\\frac{a}{b}"), false);
        QVERIFY(rendered && rendered->ok);
        QVERIFY(rendered->svg.startsWith("<svg"));
        QVERIFY(rendered->width > 0);
        QVERIFY(rendered->depth > 0);
        QVERIFY(rendered->height > rendered->depth);

        const auto failed = renderer.result(QStringLiteral("\\frac{a"), false);
        QVERIFY(failed && !failed->ok);
        QVERIFY(!failed->error.isEmpty());
    }

    void typesetsMathNearTheCaretFirst() {
        MathRenderer renderer;
        QStringList order;
        connect(&renderer, &MathRenderer::rendered, this,
                [&order](const QString &tex, bool) { order.append(tex); });
        renderer.setFocus(5000);
        for (int i = 0; i < 8; ++i)
            QVERIFY(!renderer.result(QStringLiteral("x_{%1}").arg(i), false, i * 10));
        QVERIFY(!renderer.result(QStringLiteral("y"), false, 5000));
        QTRY_COMPARE_WITH_TIMEOUT(order.size(), 9, 20000);
        // The worker may have taken the first jobs before the one at the caret came in.
        QVERIFY2(order.indexOf(QStringLiteral("y")) <= 2, qPrintable(order.join(u' ')));
    }

    void cachesTypesetMathOnDisk() {
        QTemporaryDir cache;
        QVERIFY(cache.isValid());
        const QString tex = QStringLiteral("\\sqrt{x^2+1}");
        MathRenderer::Result typeset;
        {
            MathRenderer renderer(cache.path());
            QSignalSpy renderedSpy(&renderer, &MathRenderer::rendered);
            QVERIFY(!renderer.result(tex, true));
            QTRY_COMPARE_WITH_TIMEOUT(renderedSpy.count(), 1, 20000);
            typeset = *renderer.result(tex, true);
            QVERIFY(typeset.ok);
        }
        QCOMPARE(QDir(cache.path()).entryList(QDir::Files).size(), 1);

        // A new session reads the formula back instead of typesetting it.
        MathRenderer renderer(cache.path());
        QSignalSpy renderedSpy(&renderer, &MathRenderer::rendered);
        QElapsedTimer timer;
        timer.start();
        QVERIFY(!renderer.result(tex, true));
        QTRY_COMPARE(renderedSpy.count(), 1);
        QVERIFY2(timer.elapsed() < 150, "the cached formula waited for MathJax to start");
        const auto cached = renderer.result(tex, true);
        QVERIFY(cached && cached->ok);
        QCOMPARE(cached->svg, typeset.svg);
        QCOMPARE(cached->width, typeset.width);
        QCOMPARE(cached->depth, typeset.depth);
    }

    void typesetsMathAfterItsMacroDefinitions() {
        QTemporaryDir cache;
        QVERIFY(cache.isValid());
        const QString use = QStringLiteral("\\R^n");
        const QStringList preamble{QStringLiteral("\\newcommand{\\R}{\\mathbb{R}}")};
        const auto typeset = [&](MathRenderer &renderer) {
            QSignalSpy renderedSpy(&renderer, &MathRenderer::rendered);
            if (const auto done = renderer.result(use, false))
                return *done;
            [&] { QTRY_VERIFY_WITH_TIMEOUT(renderedSpy.count() > 0, 20000); }();
            return renderer.result(use, false).value_or(MathRenderer::Result());
        };

        MathRenderer defined(cache.path());
        QVERIFY(defined.setPreamble(preamble));
        QVERIFY(!defined.setPreamble(preamble));
        QVERIFY(typeset(defined).ok);

        // Cached under its definitions, the formula is not served without them.
        MathRenderer undefined(cache.path());
        QVERIFY(!typeset(undefined).ok);
        QVERIFY(undefined.setPreamble(preamble));
        QVERIFY(typeset(undefined).ok);
    }

    void retypesetsMathWhenAMacroDefinitionChanges() {
        const QString mainQmlPath = QFINDTESTDATA("../src/Main.qml");
        QVERIFY(!mainQmlPath.isEmpty());

        Backend backend;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
        QQmlComponent component(&engine, QUrl::fromLocalFile(mainQmlPath));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));
        QObject *editor = window->findChild<QObject *>(QStringLiteral("sourceEditor"));
        QVERIFY(editor);

        const QString text = QStringLiteral("$\\newcommand{\\R}{\\mathbb{R}}$ so $\\R^n$ is a space.\nend");
        editor->setProperty("text", text);
        const int away = int(text.size());
        editor->setProperty("cursorPosition", away);
        const auto useSvg = [&backend]() {
            const auto placements = backend.mathPlacements();
            return placements.size() == 2 ? placements.at(1).svg : QByteArray();
        };
        QTRY_VERIFY_WITH_TIMEOUT(!useSvg().isEmpty(), 20000);
        const QByteArray reals = useSvg();

        // Editing the definition leaves its uses alone until the caret leaves it.
        const int letter = int(text.indexOf(QStringLiteral("{R}"))) + 1;
        editor->setProperty("cursorPosition", letter);
        QVERIFY(QMetaObject::invokeMethod(editor, "remove", Q_ARG(int, letter), Q_ARG(int, letter + 1)));
        QVERIFY(QMetaObject::invokeMethod(editor, "insert", Q_ARG(int, letter), Q_ARG(QString, QStringLiteral("Q"))));
        QTest::qWait(300);
        QTRY_COMPARE(backend.mathPlacements().size(), 1);
        QCOMPARE(backend.mathPlacements().at(0).svg, reals);

        editor->setProperty("cursorPosition", away);
        QTRY_VERIFY_WITH_TIMEOUT(!useSvg().isEmpty() && useSvg() != reals, 20000);
    }

    void showsMathSourceUnderTheCaret() {
        const QString mainQmlPath = QFINDTESTDATA("../src/Main.qml");
        QVERIFY(!mainQmlPath.isEmpty());

        Backend backend;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
        QQmlComponent component(&engine, QUrl::fromLocalFile(mainQmlPath));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));
        QObject *editor = window->findChild<QObject *>(QStringLiteral("sourceEditor"));
        QVERIFY(editor);

        const QString text = QStringLiteral("Euler: $e^{i\\pi}+1=0$ and $a_1 + b_2$ _it_\n\n"
                                            "$$\nx\n$$\n");
        editor->setProperty("text", text);
        editor->setProperty("cursorPosition", 0);
        QTRY_COMPARE_WITH_TIMEOUT(backend.mathPlacements().size(), 3, 20000);
        QCOMPARE(backend.mathPlacements().at(0).position, 7);

        // Underscores in math are not italic markers for the caret to skip.
        const QVariantList hidden = backend.hiddenRangesAt(0);
        QCOMPARE(hidden.size(), 2);
        QCOMPARE(hidden.at(0).toMap().value(QStringLiteral("start")).toInt(),
                 int(text.indexOf(QStringLiteral("_it_"))));

        // The caret inside a formula shows its source; leaving renders it again.
        editor->setProperty("cursorPosition", 12);
        QTRY_COMPARE(backend.mathPlacements().size(), 2);
        editor->setProperty("cursorPosition", 0);
        QTRY_COMPARE(backend.mathPlacements().size(), 3);

        // Editing a later line of display math re-typesets it from its first line.
        const QByteArray before = backend.mathPlacements().at(2).svg;
        QVERIFY(QMetaObject::invokeMethod(editor, "insert",
                                          Q_ARG(int, int(text.indexOf(QStringLiteral("x\n$$")))),
                                          Q_ARG(QString, QStringLiteral("y+"))));
        QCOMPARE(editor->property("cursorPosition").toInt(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(backend.mathPlacements().size() == 3
                                 && backend.mathPlacements().at(2).svg != before, 20000);

        // An opening code fence above turns everything after it into code.
        QVERIFY(QMetaObject::invokeMethod(editor, "insert", Q_ARG(int, 0), Q_ARG(QString, QStringLiteral("```\n"))));
        QTRY_VERIFY(backend.mathPlacements().isEmpty());
    }

    void opensMathSourceOnClick() {
        const QString mainQmlPath = QFINDTESTDATA("../src/Main.qml");
        QVERIFY(!mainQmlPath.isEmpty());

        Backend backend;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
        QQmlComponent component(&engine, QUrl::fromLocalFile(mainQmlPath));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.data());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        QObject *editor = window->findChild<QObject *>(QStringLiteral("sourceEditor"));
        auto *overlay = window->findChild<QQuickItem *>(QStringLiteral("mathOverlay"));
        QVERIFY(editor);
        QVERIFY(overlay);

        // Inline math, a display line with a trailing space, and a display block.
        const QString text = QStringLiteral("Inline $x^2$ here\n\n$$\\int f$$ \n\n"
                                            "$$\nx+1\n$$\n\nend");
        editor->setProperty("text", text);
        const int away = int(text.size());
        editor->setProperty("cursorPosition", away);
        QTRY_COMPARE_WITH_TIMEOUT(backend.mathPlacements().size(), 3, 20000);

        const auto isRendered = [&backend](int position) {
            const auto placements = backend.mathPlacements();
            return std::any_of(placements.cbegin(), placements.cend(),
                               [position](const auto &placement) {
                                   return placement.position == position;
                               });
        };
        for (int formula = 0; formula < 3; ++formula) {
            const auto placement = backend.mathPlacements().at(formula);
            const QPointF click = overlay->mapToScene(placement.image.center());
            QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, click.toPoint());
            QTRY_VERIFY2(!isRendered(placement.position),
                         qPrintable(QStringLiteral("formula %1 did not open; caret at %2")
                                        .arg(formula)
                                        .arg(editor->property("cursorPosition").toInt())));

            editor->setProperty("cursorPosition", away);
            QTRY_COMPARE(backend.mathPlacements().size(), 3);
        }
    }

    void rendersTablesInPlace() {
        const QString mainQmlPath = QFINDTESTDATA("../src/Main.qml");
        QVERIFY(!mainQmlPath.isEmpty());

        Backend backend;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
        QQmlComponent component(&engine, QUrl::fromLocalFile(mainQmlPath));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.data());
        QVERIFY(window);
        window->resize(1600, 900);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *editor = window->findChild<QQuickItem *>(QStringLiteral("sourceEditor"));
        auto *overlay = window->findChild<QQuickItem *>(QStringLiteral("mathOverlay"));
        QVERIFY(editor);
        QVERIFY(overlay);

        const QString text = QStringLiteral(
            "Intro $a$\n\n| Name | Score |\n|---|--:|\n| Ada | $x^2$ |\n| Bob | **7** |\n\n"
            "| A rather long header | Another long one here | And a third long header | "
            "And then a fourth | Fifth |\n|---|---|---|---|---|\n| 1 | 2 | 3 | 4 | 5 |\n\nend");
        editor->setProperty("text", text);
        const int away = int(text.size());
        editor->setProperty("cursorPosition", away);
        QTRY_COMPARE_WITH_TIMEOUT(backend.tablePlacements().size(), 2, 20000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.tablePlacements().at(0).render->complete(), 20000);
        // The table's formula is drawn in its grid, not over the hidden source.
        QTRY_COMPARE_WITH_TIMEOUT(backend.mathPlacements().size(), 1, 20000);

        const auto small = backend.tablePlacements().at(0);
        QCOMPARE(small.start, int(text.indexOf(QStringLiteral("| Name"))));
        QCOMPARE(small.render->rowCount(), 3);
        // Its rows hold the grid's height, so it does not reach over the text after it.
        QVERIFY(small.image.top() >= small.backing.top() - 0.5);
        QVERIFY(small.image.bottom() <= small.backing.bottom() + 0.5);

        // A table wider than the text column is centered on it, within the window.
        const auto wide = backend.tablePlacements().at(1);
        const qreal column = editor->width();
        QVERIFY2(wide.image.width() > column, qPrintable(QString::number(wide.image.width())));
        QVERIFY(wide.image.width() <= backend.tableWidth() + 0.5);
        QVERIFY(qAbs(wide.image.center().x() - column / 2) < 1);

        // The caret in a table shows its source; leaving renders it again.
        editor->setProperty("cursorPosition", int(text.indexOf(QStringLiteral("Bob"))));
        QTRY_COMPARE(backend.tablePlacements().size(), 1);
        QTRY_COMPARE(backend.mathPlacements().size(), 2);
        editor->setProperty("cursorPosition", away);
        QTRY_COMPARE(backend.tablePlacements().size(), 2);

        // A click on a cell opens the source where it landed, even beyond the column.
        const auto clickAt = [&](const MarkdownHighlighter::TablePlacement &table, qreal x, qreal y) {
            const QPointF point = table.image.topLeft()
                                  + QPointF(table.image.width() * x, table.image.height() * y);
            // The overlay learns of the table when it next draws.
            QTRY_VERIFY(static_cast<MathOverlay *>(overlay)->tablePositionAt(point) >= 0);
            QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier,
                              overlay->mapToScene(point).toPoint());
        };
        clickAt(small, 0.1, 0.5);
        QTRY_COMPARE(backend.tablePlacements().size(), 1);
        const int ada = int(text.indexOf(QStringLiteral("Ada")));
        int caret = editor->property("cursorPosition").toInt();
        QVERIFY2(caret >= ada && caret <= ada + 3, qPrintable(QString::number(caret)));

        editor->setProperty("cursorPosition", away);
        QTRY_COMPARE(backend.tablePlacements().size(), 2);
        clickAt(backend.tablePlacements().at(1), 0.01, 0.75);
        QTRY_COMPARE(backend.tablePlacements().size(), 1);
        caret = editor->property("cursorPosition").toInt();
        const int one = int(text.indexOf(QStringLiteral("| 1 |"))) + 2;
        QVERIFY2(caret >= one && caret <= one + 1, qPrintable(QString::number(caret)));
    }

    void scrollsOverTables() {
        const QString mainQmlPath = QFINDTESTDATA("../src/Main.qml");
        QVERIFY(!mainQmlPath.isEmpty());

        Backend backend;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
        QQmlComponent component(&engine, QUrl::fromLocalFile(mainQmlPath));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> root(component.create());
        QVERIFY2(root, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(root.data());
        QVERIFY(window);
        window->resize(1200, 700);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        auto *editor = window->findChild<QQuickItem *>(QStringLiteral("sourceEditor"));
        auto *overlay = window->findChild<QQuickItem *>(QStringLiteral("mathOverlay"));
        QVERIFY(editor);
        QVERIFY(overlay);
        QQuickItem *flick = editor->parentItem()->parentItem();
        QVERIFY(flick->inherits("QQuickFlickable"));

        QString text = QStringLiteral("| a | b |\n|---|---|\n");
        for (int row = 0; row < 12; ++row)
            text += QStringLiteral("| %1 | x |\n").arg(row);
        for (int line = 0; line < 80; ++line)
            text += QStringLiteral("\nline %1\n").arg(line);
        editor->setProperty("text", text);
        editor->setProperty("cursorPosition", int(text.size()));
        flick->setProperty("contentY", 0);
        QTRY_COMPARE_WITH_TIMEOUT(backend.tablePlacements().size(), 1, 20000);
        const QRectF table = backend.tablePlacements().at(0).image;
        QTRY_VERIFY(static_cast<MathOverlay *>(overlay)->tablePositionAt(table.center()) >= 0);

        // The wheel over a rendered table scrolls the text, as anywhere else.
        const QPointF at = overlay->mapToScene(table.center());
        QWheelEvent wheel(at, window->mapToGlobal(at), QPoint(), QPoint(0, -120), Qt::NoButton,
                          Qt::NoModifier, Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(window, &wheel);
        QTRY_VERIFY(flick->property("contentY").toReal() > 0);
    }

    void loadsCurrentOmarchyTheme() {
        QTemporaryDir homeDirectory;
        QVERIFY(homeDirectory.isValid());

        const QByteArray originalHome = qgetenv("HOME");
        struct HomeRestorer {
            QByteArray value;
            ~HomeRestorer() { qputenv("HOME", value); }
        } restoreHome{originalHome};
        QVERIFY(qputenv("HOME", homeDirectory.path().toUtf8()));

        const QString themeDirectory = homeDirectory.path()
            + QStringLiteral("/.local/state/omarchy/current/theme");
        QVERIFY(QDir().mkpath(themeDirectory));

        QFile colorsFile(themeDirectory + QStringLiteral("/colors.toml"));
        QVERIFY(colorsFile.open(QIODevice::WriteOnly | QIODevice::Text));
        const QByteArray palette(
            "mode = \"light\"\n"
            "accent = \"#112233\"\n"
            "selection = \"#445566\"\n"
            "background = \"#fefefe\"\n"
            "foreground = \"#101010\"\n");
        QCOMPARE(colorsFile.write(palette), qint64(palette.size()));
        colorsFile.close();

        Backend backend;
        QCOMPARE(backend.themeBackground(), QStringLiteral("#fefefe"));
        QCOMPARE(backend.themeForeground(), QStringLiteral("#101010"));
        QCOMPARE(backend.themeAccent(), QStringLiteral("#112233"));
        QCOMPARE(backend.themeSelection(), QStringLiteral("#445566"));
        QVERIFY(!backend.darkMode());
    }

    void ignoresFileWatcherEventsForSavedContents() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());

        const QString path = directory.filePath(QStringLiteral("first-save.md"));
        Backend backend;
        QSignalSpy externalChangeSpy(&backend, &Backend::externalChangeDetected);

        backend.saveAs(QUrl::fromLocalFile(path));
        QVERIFY(QFileInfo::exists(path));

        QFile sameContents(path);
        QVERIFY(sameContents.open(QIODevice::WriteOnly | QIODevice::Truncate));
        sameContents.close();
        QTest::qWait(100);
        QCOMPARE(externalChangeSpy.count(), 0);

        QFile changedContents(path);
        QVERIFY(changedContents.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(changedContents.write("changed elsewhere"), qint64(17));
        changedContents.close();
        QTRY_COMPARE(externalChangeSpy.count(), 1);
    }

    void keepsCursorAndSelectionStableAcrossInsertions() {
        const QString mutationsPath = QFINDTESTDATA("../src/EditorMutations.js");
        QVERIFY(!mutationsPath.isEmpty());

        QQmlEngine engine;
        QQmlComponent component(&engine);
        const QByteArray harness = R"QML(
            import QtQuick
            import "EditorMutations.js" as EditorMutations

            TextEdit {
                property string insertionText
                property int insertionCursor
                property string wrappedText
                property int wrappedSelectionStart
                property int wrappedSelectionEnd

                Component.onCompleted: {
                    text = "alpha omega";
                    cursorPosition = 5;
                    EditorMutations.replaceRange(this, 5, 5, "one\r\ntwo");
                    insertionText = text;
                    insertionCursor = cursorPosition;

                    text = "alpha beta omega";
                    select(6, 10);
                    EditorMutations.replaceRange(this, selectionStart, selectionEnd,
                                                 "**beta**", 2, 6);
                    wrappedText = text;
                    wrappedSelectionStart = selectionStart;
                    wrappedSelectionEnd = selectionEnd;
                }
            }
        )QML";
        const QUrl harnessUrl = QUrl::fromLocalFile(
            QFileInfo(mutationsPath).absolutePath() + QStringLiteral("/MutationHarness.qml"));
        component.setData(harness, harnessUrl);
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> editor(component.create());
        QVERIFY2(editor, qPrintable(component.errorString()));

        QCOMPARE(editor->property("insertionText").toString(),
                 QStringLiteral("alphaone\ntwo omega"));
        QCOMPARE(editor->property("insertionCursor").toInt(), 12);
        QCOMPARE(editor->property("wrappedText").toString(),
                 QStringLiteral("alpha **beta** omega"));
        QCOMPARE(editor->property("wrappedSelectionStart").toInt(), 8);
        QCOMPARE(editor->property("wrappedSelectionEnd").toInt(), 12);
    }

    void savesAndOpensFromFooterButtons() {
        const QString mainQmlPath = QFINDTESTDATA("../src/Main.qml");
        QVERIFY(!mainQmlPath.isEmpty());

        Backend backend;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
        QQmlComponent component(&engine, QUrl::fromLocalFile(mainQmlPath));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));

        QVERIFY(window->findChild<QObject *>(QStringLiteral("sourceEditor")));
        QVERIFY(!window->findChild<QObject *>(QStringLiteral("renderedPreview")));
        QVERIFY(!window->findChild<QObject *>(QStringLiteral("modeToggle")));

        QObject *saveButton = window->findChild<QObject *>(QStringLiteral("saveButton"));
        QObject *openButton = window->findChild<QObject *>(QStringLiteral("openButton"));
        QVERIFY(saveButton);
        QVERIFY(openButton);

        QSignalSpy saveDialogSpy(&backend, &Backend::saveDialogRequested);
        QVERIFY(QMetaObject::invokeMethod(saveButton, "clicked"));
        QCOMPARE(saveDialogSpy.count(), 1);

        QSignalSpy openDialogSpy(&backend, &Backend::openDialogRequested);
        QVERIFY(QMetaObject::invokeMethod(openButton, "clicked"));
        QCOMPARE(openDialogSpy.count(), 1);
    }

    void scalesTextWithDesktopTextSize() {
        const QString mainQmlPath = QFINDTESTDATA("../src/Main.qml");
        QVERIFY(!mainQmlPath.isEmpty());

        Backend backend;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
        QQmlComponent component(&engine, QUrl::fromLocalFile(mainQmlPath));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));

        QObject *editor = window->findChild<QObject *>(QStringLiteral("sourceEditor"));
        QVERIFY(editor);
        QCOMPARE(editor->property("font").value<QFont>().pixelSize(), 20);

        // `omarchy display text size 16` sets the GNOME factor to 16/12.
        backend.setTextScale(16.0 / 12.0);
        QCOMPARE(window->property("editorFontPixelSize").toInt(), 27);
        QCOMPARE(editor->property("font").value<QFont>().pixelSize(), 27);

        backend.setTextScale(9.0 / 12.0);
        QCOMPARE(window->property("editorFontPixelSize").toInt(), 15);
        QCOMPARE(editor->property("font").value<QFont>().pixelSize(), 15);
    }

    void remembersLastSaveDirectory() {
        QTemporaryDir saveDirectory;
        QVERIFY(saveDirectory.isValid());

        const QString savedPath = saveDirectory.filePath(QStringLiteral("first.md"));
        Backend savedDocument;
        savedDocument.saveAs(QUrl::fromLocalFile(savedPath));

        Backend nextDocument;
        QSignalSpy saveDialogSpy(&nextDocument, &Backend::saveDialogRequested);
        nextDocument.saveAsDialog();
        QCOMPARE(saveDialogSpy.count(), 1);

        const QUrl suggestedUrl = saveDialogSpy.takeFirst().constFirst().toUrl();
        QCOMPARE(QFileInfo(suggestedUrl.toLocalFile()).absolutePath(),
                 saveDirectory.path());
        QCOMPARE(QFileInfo(suggestedUrl.toLocalFile()).fileName(),
                 QStringLiteral("Untitled.md"));

        QSettings().setValue(QStringLiteral("file/lastSaveDirectory"),
                             saveDirectory.filePath(QStringLiteral("missing")));
        Backend fallbackDocument;
        QSignalSpy fallbackDialogSpy(&fallbackDocument, &Backend::saveDialogRequested);
        fallbackDocument.saveAsDialog();
        const QUrl fallbackUrl = fallbackDialogSpy.takeFirst().constFirst().toUrl();
        QCOMPARE(QFileInfo(fallbackUrl.toLocalFile()).absolutePath(), QDir::homePath());
    }

private:
    QTemporaryDir m_settingsDirectory;
};

QTEST_MAIN(OmawriteTest)
#include "tst_omawrite.moc"
