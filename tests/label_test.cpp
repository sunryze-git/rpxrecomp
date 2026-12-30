// Where the labels of controls stand: their capitals in the middle, on one baseline whatever the text says,
// and nothing else about the control changed.
#include "preferences.h"
#include "typeface.h"
#include <QFile>
#include <QFontDatabase>
#include <QFontInfo>
#include <QFontMetricsF>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickView>
#include <QTemporaryDir>
#include <QTest>
#include <cmath>
#include <cstdio>

#define CHECK(...)                                                                                         \
    do {                                                                                                   \
        if (!(__VA_ARGS__)) {                                                                              \
            std::fprintf(stderr, "label_test:%d: %s (%s)\n", __LINE__, #__VA_ARGS__, qPrintable(context)); \
            std::exit(1);                                                                                  \
        }                                                                                                  \
    } while (false)

namespace {
QString context;

QQuickItem *find(QQuickItem *from, const QString &text) {
    for (QQuickItem *child : from->childItems()) {
        if (child->property("capitals").isValid() && child->property("text").toString() == text) return child;
        if (QQuickItem *found = find(child, text)) return found;
    }
    return nullptr;
}

double baseline(const QQuickItem *label, const QQuickItem *control) {
    return label->mapToItem(control, QPointF(0, label->baselineOffset())).y();
}
} // namespace

int main(int argc, char **argv) {
    QTemporaryDir config;
    qputenv("XDG_CONFIG_HOME", config.path().toUtf8());
    // Without the system's own Inter, so that only the bundled files can provide it.
    QFile fonts(config.filePath("fonts.conf"));
    CHECK(fonts.open(QIODevice::WriteOnly));
    fonts.write(
        "<fontconfig><include ignore_missing=\"yes\">/etc/fonts/fonts.conf</include><selectfont><rejectfont>"
        "<pattern><patelt name=\"family\"><string>Inter</string></patelt></pattern></rejectfont></selectfont></fontconfig>");
    fonts.close();
    qputenv("FONTCONFIG_FILE", fonts.fileName().toUtf8());
    QGuiApplication app(argc, argv);
    CHECK(!QFontDatabase::hasFamily("Inter"));
    QQuickStyle::setStyle("Basic");
    useTypeface("../ui/fonts");
    CHECK(QFontDatabase::hasFamily("Inter"));
    // Three real weights, each wider than the last.
    double advance = 0;
    for (const int weight : {400, 500, 600}) {
        QFont font("Inter", -1, weight);
        font.setPixelSize(100);
        context = QString::number(weight);
        CHECK(QFontInfo(font).family() == "Inter" && QFontInfo(font).weight() == weight);
        const double width = QFontMetricsF(font).horizontalAdvance("Settings");
        CHECK(width > advance);
        advance = width;
    }
    CafeUiHost host{};
    host.setting = [](void *, const char *, double) {};
    Preferences::setHost(&host);
    qmlRegisterSingletonType<Preferences>("Cafe.Ui", 1, 0, "Preferences",
                                          [](QQmlEngine *, QJSEngine *) -> QObject * { return new Preferences; });

    const struct {
        const char *name, *source;
    } controls[] = {
        {"button", "CafeButton { text: label }"},
        {"small button", "CafeButton { text: label; implicitHeight: 35 }"},
        {"picker", "Picker { label: 'Pick'; model: [root.label]; currentIndex: 0 }"},
        {"segmented", "Segmented { label: 'Pick'; model: [root.label]; currentIndex: 0 }"},
        {"chip",
         "Rectangle { width: 200; height: 20; ControlLabel { anchors.centerIn: parent; text: root.label; font.pixelSize: 12 } }"},
        {"row",
         "Item { width: 200; height: 61; ControlLabel { anchors.verticalCenter: parent.verticalCenter; text: root.label; font.pixelSize: 16 } }"},
    };
    // Descenders, accents and letters that come from another font.
    const QString latin[] = {"H",
                             "Settings",
                             "gypsy",
                             QString::fromUtf8("Éçğ Ñ"),
                             "12 of 40",
                             "100%",
                             "2",
                             QString::fromUtf8("H ゲーム"),
                             QString::fromUtf8("ゲーム2 HD"),
                             QString::fromUtf8("Игра 2")};
    for (const char *family : {"Inter"}) {
        QQuickView window;
        if (const QString qt = qEnvironmentVariable("CAFE_QML_DIR"); !qt.isEmpty()) window.engine()->addImportPath(qt);
        window.engine()->addImportPath(argv[1]);
        window.resize(400, 200);
        window.setColor(Qt::black);
        window.show();
        const double ratio = window.effectiveDevicePixelRatio();
        for (const auto &control : controls) {
            const auto make = [&](const QString &text) {
                context = QString("%1, %2, \"%3\" at %4").arg(family, control.name, text).arg(ratio);
                QQmlComponent component(window.engine());
                component.setData(
                    QString(
                        "import QtQuick\nimport Cafe.Ui\nItem { id: root; property string label; property Item control: item; %1 }")
                        .arg(QString(control.source)
                                 .replace("{", "{ id: item;")
                                 .replace("ControlLabel { id: item;", "ControlLabel {"))
                        .toUtf8(),
                    QUrl());
                auto *root = qobject_cast<QQuickItem *>(component.createWithInitialProperties({{"label", text}}));
                if (!root) std::fprintf(stderr, "%s\n", qPrintable(component.errorString()));
                CHECK(root);
                root->setParentItem(window.contentItem());
                QTest::qWait(20);
                return root;
            };
            for (const QString &text : latin) {
                QQuickItem *root = make(text), *item = root->property("control").value<QQuickItem *>();
                QQuickItem *label = find(item, text);
                CHECK(label && label->property("capitals").toBool());
                // A name in a label is never read as markup.
                CHECK(label->property("textFormat").toInt() == Qt::PlainText);
                const auto font = label->property("font").value<QFont>();
                CHECK(QFontInfo(font).family() == family);
                // Within half a device pixel of the middle, on a whole one.
                const double stands = baseline(label, item), cap = QFontMetricsF(font).capHeight();
                CHECK(cap > 0.6 * font.pixelSize() &&
                      std::abs(stands - (item->height() + cap) / 2) <= 0.5 / ratio + 1e-6);
                CHECK(std::abs(stands * ratio - std::round(stands * ratio)) < 1e-6);
                delete root;
            }
            // A script without capitals keeps its line box, with or without digits, as Text does it.
            for (const QString &text : {QString::fromUtf8("ゲーム"), QString::fromUtf8("ゲーム2"),
                                        QString::fromUtf8("لعبة"), QString::fromUtf8("لعبة 2")}) {
                QQuickItem *root = make(text), *item = root->property("control").value<QQuickItem *>();
                QQuickItem *label = find(item, text);
                CHECK(label && !label->property("capitals").toBool());
                CHECK(std::abs(label->mapToItem(item, QPointF(0, label->height() / 2)).y() - item->height() / 2) <=
                      0.5);
                delete root;
            }
        }

        // The pixels: as much room above an H as below it, within the one pixel an odd height leaves over.
        for (const int height : {44, 35, 20}) {
            context = QString("%1 pixels, %2 at %3").arg(family).arg(height).arg(ratio);
            QQmlComponent component(window.engine());
            component.setData(
                QString(
                    "import QtQuick\nimport Cafe.Ui\nItem { width: 100; height: %1; ControlLabel { anchors.fill: parent; text: 'H'; color: 'white'; font.pixelSize: %2 } }")
                    .arg(height)
                    .arg(height == 44   ? 16
                         : height == 35 ? 14
                                        : 12)
                    .toUtf8(),
                QUrl());
            auto *item = qobject_cast<QQuickItem *>(component.create());
            CHECK(item);
            item->setParentItem(window.contentItem());
            QTest::qWait(50);
            const QImage image = window.grabWindow();
            int first = -1, last = -1;
            const int rows = int(height * ratio);
            for (int y = 0; y < rows; ++y)
                for (int x = 0; x < int(50 * ratio); ++x)
                    if (qGray(image.pixel(x, y)) > 100) {
                        if (first < 0) first = y;
                        last = y;
                        break;
                    }
            context += QString(": rows %1 to %2 of %3").arg(first).arg(last).arg(rows);
            CHECK(first > 0 && std::abs(first - (rows - 1 - last)) <= 1);
            delete item;
        }

        // The baseline is on a pixel wherever the label stands, scrolled there or not. The software renderer always
        // does that, so this also asks for the text renderer that does it on the GPU.
        for (const auto &[y, scrolled] :
             {std::pair(0.0, 0.0), {1.0, 0.0}, {2.0, 0.0}, {3.0, 0.0}, {86.0, 0.0}, {86.0, 1.3}, {300.0, 251.7}}) {
            context = QString("y %1, scrolled %2 at %3").arg(y).arg(scrolled).arg(ratio);
            QQmlComponent component(window.engine());
            component.setData(
                QString(
                    "import QtQuick\nimport Cafe.Ui\nFlickable { width: 200; height: 160; contentHeight: 2000; contentY: %2; property alias label: l; property alias plain: p\n"
                    "Item { y: %1; width: 100; height: 36; ControlLabel { id: l; anchors.fill: parent; text: 'HHH'; color: 'white'; font.pixelSize: 13 } }\n"
                    "Text { id: p; x: 120; y: %1; text: 'HHH' } }")
                    .arg(y)
                    .arg(scrolled)
                    .toUtf8(),
                QUrl());
            auto *item = qobject_cast<QQuickItem *>(component.create());
            CHECK(item);
            item->setParentItem(window.contentItem());
            QTest::qWait(30);
            for (const char *name : {"label", "plain"})
                CHECK(item->property(name).value<QQuickItem *>()->property("renderType").toInt() ==
                      QQuickWindow::NativeTextRendering);
            const QImage image = window.grabWindow();
            const int top = int((y - scrolled) * ratio), rows = int(36 * ratio);
            int last = 0, below = 0;
            for (int row = top; row < top + rows; ++row) {
                int light = 0;
                for (int x = 0; x < int(40 * ratio); ++x) light = std::max(light, qGray(image.pixel(x, row)));
                if (light > 0) last = light;
                else if (last > 0) {
                    below = last;
                    break;
                }
            }
            context += QString(": last row %1").arg(below);
            CHECK(below > 230);
            delete item;
        }

        // Neither the size nor the shortening of a label is any different from a plain Text.
        context = family;
        QQmlComponent component(window.engine());
        component.setData(
            "import QtQuick\nimport Cafe.Ui\nItem {\n"
            "property bool same: a.width === b.width && a.height === b.height && a.implicitWidth === b.implicitWidth && a.implicitHeight === b.implicitHeight && a.truncated && b.truncated\n"
            "property bool wrapped: c.lineCount > 1 && !c.capitals\n"
            "ControlLabel { id: a; width: 60; text: 'A long label'; elide: Text.ElideRight }\n"
            "Text { id: b; width: 60; text: 'A long label'; elide: Text.ElideRight }\n"
            "ControlLabel { id: c; width: 60; text: 'A long label'; wrapMode: Text.WordWrap } }",
            QUrl());
        auto *item = qobject_cast<QQuickItem *>(component.create());
        CHECK(item);
        item->setParentItem(window.contentItem());
        QTest::qWait(20);
        CHECK(item->property("same").toBool() && item->property("wrapped").toBool());
        delete item;
    }
    // Text reads at 4.5 to 1 and what marks a control at 3 to 1, whatever the accent.
    QQmlEngine engine;
    if (const QString qt = qEnvironmentVariable("CAFE_QML_DIR"); !qt.isEmpty()) engine.addImportPath(qt);
    engine.addImportPath(argv[1]);
    QQmlComponent component(&engine);
    component.setData(R"(import QtQuick
import Cafe.Ui
QtObject {
    function worst(pairs) { return Math.min(...pairs.map(pair => Theme.contrast(pair[0], pair[1]))) }
    function check(mode, accent) {
        Preferences.set("mode", mode)
        Preferences.set("accent", accent)
        const surfaces = [Theme.bg, Theme.rail, Theme.bar, Theme.raised, Theme.raised2]
        const text = [Theme.ink, Theme.label, Theme.muted, Theme.danger, Theme.accentText].flatMap(ink => surfaces.map(on => [ink, on]))
        text.push([Theme.accentText, Theme.accentSoft], [Theme.fillInk, Theme.fill], [Theme.danger, Theme.dangerSoft])
        const marks = surfaces.flatMap(on => [[Theme.accent, on], [Theme.controlEdge, on]])
        marks.push([Theme.fillEdge, Theme.bg], [Theme.fillEdge, Theme.bar])
        return Theme.dark === (mode === 1) && worst(text) >= 4.5 && worst(marks) >= 3 ? "" : worst(text) + " text, " + worst(marks) + " marks"
    }
})",
                      QUrl());
    QScopedPointer<QObject> colors(component.create());
    context = component.errorString();
    CHECK(colors);
    for (const int mode : {0, 1})
        for (const char *accent : {"#316ee8", "#7755d4", "#cb427b", "#e67421", "#168663", "#088eaa", "#ffffff",
                                   "#000000", "#ffff00", "#808080", "#5bb4e0"}) {
            QVariant result;
            CHECK(QMetaObject::invokeMethod(colors.data(), "check", Q_RETURN_ARG(QVariant, result),
                                            Q_ARG(QVariant, mode), Q_ARG(QVariant, QString(accent))));
            context = QString("%1 in mode %2: %3").arg(accent).arg(mode).arg(result.toString());
            CHECK(result.toString().isEmpty());
        }
    std::printf("label: ok\n");
    return 0;
}
