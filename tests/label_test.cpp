// Where the labels of controls stand: their capitals in the middle, on one baseline whatever the text says,
// and nothing else about the control changed.
#include "preferences.h"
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

#define CHECK(...) \
    do { \
        if (!(__VA_ARGS__)) { \
            std::fprintf(stderr, "label_test:%d: %s (%s)\n", __LINE__, #__VA_ARGS__, qPrintable(context)); \
            std::exit(1); \
        } \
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
    QGuiApplication app(argc, argv);
    QQuickStyle::setStyle("Basic");
    for (const char *face : {"FiraSans", "IBMPlexSans"})
        for (const char *weight : {"Regular", "Medium", "SemiBold"})
            CHECK(QFontDatabase::addApplicationFont(QString("../ui/fonts/%1-%2.ttf").arg(face, weight)) >= 0);
    CafeUiHost host{};
    host.setting = [](void *, const char *, double) {};
    Preferences::setHost(&host);
    qmlRegisterSingletonType<Preferences>("Cafe.Ui", 1, 0, "Preferences", [](QQmlEngine *, QJSEngine *) -> QObject * { return new Preferences; });

    const struct { const char *name, *source; } controls[] = {
        {"button", "CafeButton { text: label }"},
        {"small button", "CafeButton { text: label; implicitHeight: 35 }"},
        {"picker", "Picker { label: 'Pick'; model: [root.label]; currentIndex: 0 }"},
        {"segmented", "Segmented { label: 'Pick'; model: [root.label]; currentIndex: 0 }"},
        {"chip", "Rectangle { width: 200; height: 20; ControlLabel { anchors.centerIn: parent; text: root.label; font.pixelSize: 12 } }"},
        {"row", "Item { width: 200; height: 61; ControlLabel { anchors.verticalCenter: parent.verticalCenter; text: root.label; font.pixelSize: 16 } }"},
    };
    // Descenders, accents and letters that come from another font.
    const QString latin[] = {"H", "Settings", "gypsy", QString::fromUtf8("Éçğ Ñ"), "12 of 40", "100%", "2", QString::fromUtf8("H ゲーム"), QString::fromUtf8("ゲーム2 HD"), QString::fromUtf8("Игра 2")};
    for (const char *family : {"Fira Sans", "IBM Plex Sans"}) {
        // Qt Quick does not hint the glyphs it draws on the GPU. The software renderer here would.
        QFont base(family);
        base.setHintingPreference(QFont::PreferNoHinting);
        app.setFont(base);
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
                component.setData(QString("import QtQuick\nimport Cafe.Ui\nItem { id: root; property string label; property Item control: item; %1 }")
                                      .arg(QString(control.source).replace("{", "{ id: item;").replace("ControlLabel { id: item;", "ControlLabel {")).toUtf8(), QUrl());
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
                const auto font = label->property("font").value<QFont>();
                CHECK(QFontInfo(font).family() == family);
                // Within half a device pixel of the middle, on a whole one.
                const double stands = baseline(label, item), cap = QFontMetricsF(font).capHeight();
                CHECK(cap > 0.6 * font.pixelSize() && std::abs(stands - (item->height() + cap) / 2) <= 0.5 / ratio + 1e-6);
                CHECK(std::abs(stands * ratio - std::round(stands * ratio)) < 1e-6);
                delete root;
            }
            // A script without capitals keeps its line box, with or without digits, as Text does it.
            for (const QString &text : {QString::fromUtf8("ゲーム"), QString::fromUtf8("ゲーム2"), QString::fromUtf8("لعبة"), QString::fromUtf8("لعبة 2")}) {
                QQuickItem *root = make(text), *item = root->property("control").value<QQuickItem *>();
                QQuickItem *label = find(item, text);
                CHECK(label && !label->property("capitals").toBool());
                CHECK(std::abs(label->mapToItem(item, QPointF(0, label->height() / 2)).y() - item->height() / 2) <= 0.5);
                delete root;
            }
        }

        // The pixels: as much room above an H as below it, within the one pixel an odd height leaves over.
        for (const int height : {44, 35, 20}) {
            context = QString("%1 pixels, %2 at %3").arg(family).arg(height).arg(ratio);
            QQmlComponent component(window.engine());
            component.setData(QString("import QtQuick\nimport Cafe.Ui\nItem { width: 100; height: %1; ControlLabel { anchors.fill: parent; text: 'H'; color: 'white'; font.pixelSize: %2 } }")
                                  .arg(height).arg(height == 44 ? 16 : height == 35 ? 14 : 12).toUtf8(), QUrl());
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

        // Neither the size nor the shortening of a label is any different from a plain Text.
        context = family;
        QQmlComponent component(window.engine());
        component.setData("import QtQuick\nimport Cafe.Ui\nItem {\n"
                          "property bool same: a.width === b.width && a.height === b.height && a.implicitWidth === b.implicitWidth && a.implicitHeight === b.implicitHeight && a.truncated && b.truncated\n"
                          "property bool wrapped: c.lineCount > 1 && !c.capitals\n"
                          "ControlLabel { id: a; width: 60; text: 'A long label'; elide: Text.ElideRight }\n"
                          "Text { id: b; width: 60; text: 'A long label'; elide: Text.ElideRight }\n"
                          "ControlLabel { id: c; width: 60; text: 'A long label'; wrapMode: Text.WordWrap } }", QUrl());
        auto *item = qobject_cast<QQuickItem *>(component.create());
        CHECK(item);
        item->setParentItem(window.contentItem());
        QTest::qWait(20);
        CHECK(item->property("same").toBool() && item->property("wrapped").toBool());
        delete item;
    }
    std::printf("label: ok\n");
    return 0;
}
