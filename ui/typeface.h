#pragma once
#include <QFont>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QQuickWindow>
#include <cstdio>

// Cafe's typeface, from the files in a directory. Before the first window.
inline void useTypeface(const QString &directory) {
    for (const char *weight : {"Regular", "Medium", "SemiBold"})
        if (QFontDatabase::addApplicationFont(directory + "/Inter-" + weight + ".ttf") < 0)
            std::fprintf(stderr, "cafe: cannot load Inter %s\n", weight);
    // Qt Quick's own renderer draws text wherever its item stands. At 1.25 and 1.5 that is often between two
    // pixels, which blurs the bottom of the letters. This one keeps every baseline on a pixel, scrolled or not.
    QQuickWindow::setTextRenderType(QQuickWindow::NativeTextRendering);
    QFont font("Inter");
    font.setHintingPreference(QFont::PreferNoHinting);
    QGuiApplication::setFont(font);
}
