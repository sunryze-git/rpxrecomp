// Asks whether to add Cafe to the applications menu. desktop-entry reads the answer from the exit code:
// 10 to add it, 11 to never ask again, anything else to ask at the next start.
#include <QFontDatabase>
#include <QGuiApplication>
#include <QIcon>
#include <QQmlEngine>
#include <QQuickStyle>
#include <QQuickView>
#include <QQuickWindow>

int main(int argc, char **argv) {
    qputenv("QML_DISABLE_DISK_CACHE", "1");
    // It needs no graphics driver, so a broken one is reported by Cafe itself.
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    QGuiApplication app(argc, argv);
    app.setDesktopFileName("cafe");
    app.setWindowIcon(QIcon(":/cafe.png"));
    QFontDatabase::addApplicationFont(":/fonts/Inter-SemiBold.ttf");
    const int font = QFontDatabase::addApplicationFont(":/fonts/Inter-Regular.ttf");
    if (const auto families = QFontDatabase::applicationFontFamilies(font); !families.isEmpty())
        app.setFont(QFont(families.first()));
    QQuickStyle::setStyle("Basic");

    QQuickView view;
    QObject::connect(view.engine(), &QQmlEngine::exit, &app, &QCoreApplication::exit);
    view.setTitle("Cafe");
    view.setSource(QUrl("qrc:/Prompt.qml"));
    if (view.status() != QQuickView::Ready) return 1;
    view.setMinimumSize(view.size());
    view.setMaximumSize(view.size());
    view.show();
    return app.exec();
}
