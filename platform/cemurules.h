#pragma once
#include <QList>
#include <QMap>
#include <QString>

// The rules.txt of a Cemu graphic pack, read as Cemu does: what the pack is, and the choices it offers. One preset of
// each category is chosen. It gives values to the variables that the pack's code patches use.
struct CemuRules {
    using Values = QMap<QString, double>;
    struct Preset {
        QString name, condition;
        bool standard = false; // The pack's default.
        Values values;
    };
    struct Category {
        QString name; // Empty in a pack that has only one kind of presets.
        QList<int> presets;
    };
    // What a set of choices comes to.
    struct Choice {
        QList<int> chosen;   // A preset for each category.
        QList<int> standard; // The one that the pack prefers, for each category.
        QList<bool> visible; // For each preset, whether its condition allows it.
        Values values;
        int refresh_hz = 0; // Or 0 for the usual one.
    };

    QString name, titles;
    QList<Preset> presets;
    QList<Category> categories;
    // Whether the pack also changes textures or the final picture, which Cafe leaves out.
    bool textures = false, output = false;

    // Returns what is wrong with the file, or nothing.
    QString read(const QByteArray &text);
    // Settles the wanted presets, one for each category. One that is not in its category, or that a condition
    // hides, makes place for the default. Returns what is wrong, or nothing.
    QString choose(const QList<int> &wanted, Choice &choice) const;

private:
    Values defaults;
    QString refresh;
    bool conditional = true; // Packs before version 5 know no conditions and no defaults for variables.
};
