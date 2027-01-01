// The titles the host offers, and the installed ones it could offer once they are compiled: names and
// icons from their NAND meta directories.
#pragma once
#include "../runtime/title_source.h"
#include <QAbstractListModel>
#include <QQmlEngine>
#include <QQuickImageProvider>
#include <vector>

class TitleLibrary : public QAbstractListModel {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString filter READ filter WRITE setFilter NOTIFY filterChanged)
    Q_PROPERTY(int totalCount READ totalCount NOTIFY totalCountChanged)
    // The installed games that Play compiles again.
    Q_PROPERTY(int outdatedGames READ outdatedGames NOTIFY totalCountChanged)

public:
    enum Role { NameRole = Qt::UserRole + 1, CodeRole, IdRole, IconRole, StandaloneRole, DetailRole, StateRole };
    Q_ENUM(Role)
    // Whether a title can start as it is. An outdated one was compiled for another version of Cafe.
    enum class State { Ready, NotCompiled, Outdated };
    Q_ENUM(State)
    explicit TitleLibrary(QObject *parent = nullptr);
    ~TitleLibrary() override;
    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    QString filter() const { return query; }
    void setFilter(const QString &value);
    // What the model has on a title, by role name, or nothing if the library does not list it. Not filtered.
    Q_INVOKABLE QVariantMap find(const QString &titleId) const;
    int totalCount() const { return int(entries().size()); }
    int outdatedGames() const;

    static void setHost(const CafeTitleSource *host);
    // Reads the titles' meta.xml files. Call before the interface loads.
    static void setTitles(const CafeUiTitle *titles, uint32_t count);
    // Has the host read the bundles again, and offers their titles with the installed games that have none.
    static void reload();
    // Whether the library lists the title.
    static bool contains(uint64_t id);
    // Whether the host can start the title now.
    static bool ready(uint64_t id);
    // Whether the title is a program of its own, without a title ID in the NAND.
    static bool standalone(uint64_t id);
    // Whether the NAND holds the title.
    static bool installed(uint64_t id);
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
        QString name, code, detail, meta, icon;
        bool standalone = false;
        State state = State::Ready;
        bool operator==(const Entry &) const = default;
    };
    void rebuildFiltered();
    static QVariant value(const Entry &entry, int role);
    static Entry read(uint64_t id, const QString &meta);
    static Entry offered(const CafeUiTitle &title);
    static void replace(std::vector<Entry> list);
    static std::vector<Entry> &entries();
    static std::vector<TitleLibrary *> &instances();
    QString query;
    std::vector<size_t> visible;
};

// image://title/<id as hex>/<when the file last changed>
class TitleIcons : public QQuickImageProvider {
public:
    TitleIcons() : QQuickImageProvider(QQuickImageProvider::Image) {}
    QImage requestImage(const QString &id, QSize *size, const QSize &requested) override;
};
