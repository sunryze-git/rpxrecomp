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
    Q_PROPERTY(QString filter READ filter WRITE setFilter NOTIFY filterChanged)
    Q_PROPERTY(int totalCount READ totalCount NOTIFY totalCountChanged)

public:
    enum Role { NameRole = Qt::UserRole + 1, CodeRole, IdRole, IconRole, StandaloneRole, DetailRole };
    Q_ENUM(Role)
    explicit TitleLibrary(QObject *parent = nullptr);
    ~TitleLibrary() override;
    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    QString filter() const { return query; }
    void setFilter(const QString &value);
    int totalCount() const { return int(entries().size()); }

    static void setHost(const CafeUiHost *host);
    // Reads the titles' meta.xml files. Call before the interface loads.
    static void setTitles(const CafeUiTitle *titles, uint32_t count);
    // Has the host load the titles built since, and offers them. The next library page lists them.
    static void reload();
    // Whether the library lists the title.
    static bool contains(uint64_t id);
    static int count();
    // The title's iconTex.tga as an image, or a null image.
    static QImage icon(uint64_t id);
    // The title's name: the library's, else its meta.xml in the NAND, else empty.
    static QString name(uint64_t id);

signals:
    void filterChanged();
    void totalCountChanged();

private:
    struct Entry {
        uint64_t id;
        QString name, code, detail, meta;
        bool standalone = false;
    };
    void rebuildFiltered();
    static Entry read(uint64_t id, const QString &meta);
    static std::vector<Entry> &entries();
    static std::vector<TitleLibrary *> &instances();
    QString query;
    std::vector<size_t> visible;
};

// image://title/<id as hex>
class TitleIcons : public QQuickImageProvider {
public:
    TitleIcons() : QQuickImageProvider(QQuickImageProvider::Image) {}
    QImage requestImage(const QString &id, QSize *size, const QSize &requested) override;
};
