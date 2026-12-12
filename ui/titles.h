// The titles the host offers: names and icons from their NAND meta directories.
#pragma once
#include "cafe_ui.h"
#include <QAbstractListModel>
#include <QQmlEngine>
#include <QQuickImageProvider>
#include <vector>

class TitleLibrary : public QAbstractListModel {
    Q_OBJECT
    QML_ELEMENT

public:
    enum Role { NameRole = Qt::UserRole + 1, CodeRole, IdRole, IconRole, StandaloneRole };
    Q_ENUM(Role)
    explicit TitleLibrary(QObject *parent = nullptr);
    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    // Reads the titles' meta.xml files. Call before the interface loads.
    static void setTitles(const CafeUiTitle *titles, uint32_t count);
    // The title's iconTex.tga as an image, or a null image.
    static QImage icon(uint64_t id);
    // The title's name: the library's, else its meta.xml in the NAND, else empty.
    static QString name(uint64_t id);

private:
    struct Entry {
        uint64_t id;
        QString name, code, meta;
        bool standalone = false;
    };
    static Entry read(uint64_t id, const QString &meta);
    static std::vector<Entry> &entries();
};

// image://title/<id as hex>
class TitleIcons : public QQuickImageProvider {
public:
    TitleIcons() : QQuickImageProvider(QQuickImageProvider::Image) {}
    QImage requestImage(const QString &id, QSize *size, const QSize &requested) override;
};
