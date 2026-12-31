#include "resultmodel.h"

#include "client.h"
#include "display.h"
#include "icons.h"

#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sys/stat.h>

#include <QFont>
#include <QFile>
#include <QMimeData>
#include <QUrl>

using namespace Qt::StringLiterals;

namespace bx {
namespace {

QString user_name(quint32 uid) {
    static QHash<quint32, QString> cache;
    auto it = cache.constFind(uid);
    if (it != cache.constEnd()) return *it;
    passwd pw{}, *res = nullptr;
    char buf[4096];
    const QString n = getpwuid_r(uid, &pw, buf, sizeof buf, &res) == 0 && res ? QString::fromLocal8Bit(pw.pw_name)
                                                                              : QString::number(uid);
    cache.insert(uid, n);
    return n;
}

QString group_name(quint32 gid) {
    static QHash<quint32, QString> cache;
    auto it = cache.constFind(gid);
    if (it != cache.constEnd()) return *it;
    group gr{}, *res = nullptr;
    char buf[4096];
    const QString n = getgrgid_r(gid, &gr, buf, sizeof buf, &res) == 0 && res ? QString::fromLocal8Bit(gr.gr_name)
                                                                              : QString::number(gid);
    cache.insert(gid, n);
    return n;
}

}  // namespace

ResultModel::ResultModel(Client* client, QObject* parent) : QAbstractTableModel(parent), client_(client) {
    connect(client_, &Client::rows, this, &ResultModel::onRows);
    // Имя не меняется, поэтому плитка эскизов не перерисовывается.
    auto refresh = [this](int first, int last) {
        if (total_ > 0) emit dataChanged(index(0, first), index(int(total_) - 1, last), {Qt::DisplayRole});
    };
    connect(DisplaySettings::instance(), &DisplaySettings::changed, this, [refresh] { refresh(Size, DiskSize); });
    connect(DirSizer::instance(), &DirSizer::updated, this, [refresh] { refresh(Size, Size); });
}

void ResultModel::setResult(qint64 id, qint64 total) {
    beginResetModel();
    id_ = id;
    total_ = std::min<qint64>(total, INT_MAX);
    pages_.clear();
    lru_.clear();
    pending_.clear();
    stale_.clear();
    endResetModel();
}

void ResultModel::refreshResult(qint64 id, qint64 total) {
    total = std::min<qint64>(total, INT_MAX);
    id_ = id;
    pending_.clear();
    if (total > total_) {
        beginInsertRows({}, int(total_), int(total) - 1);
        total_ = total;
        endInsertRows();
    } else if (total < total_) {
        beginRemoveRows({}, int(total), int(total_) - 1);
        total_ = total;
        endRemoveRows();
    }
    // Последние просмотренные страницы оставить как «устаревшие» и перезапросить, остальные забыть.
    const QList<int> keep = lru_.mid(std::max<qsizetype>(0, lru_.size() - 16));
    for (auto it = pages_.begin(); it != pages_.end();)
        it = keep.contains(it.key()) && qint64(it.key()) * kPage < total_ ? std::next(it) : pages_.erase(it);
    lru_.clear();
    stale_.clear();
    for (int p : keep)
        if (pages_.contains(p)) {
            lru_.append(p);
            stale_.insert(p);
            pending_.insert(p);
            client_->requestRows(id_, qint64(p) * kPage, kPage);
        }
}

void ResultModel::clear() { setResult(-1, 0); }

int ResultModel::rowCount(const QModelIndex& parent) const { return parent.isValid() ? 0 : int(total_); }
int ResultModel::columnCount(const QModelIndex& parent) const { return parent.isValid() ? 0 : ColumnCount; }

const ResultModel::Row* ResultModel::row(int r) const {
    const int page = r / kPage;
    auto it = pages_.find(page);
    if (it == pages_.end()) {
        if (!pending_.contains(page)) {
            pending_.insert(page);
            client_->requestRows(id_, qint64(page) * kPage, kPage);
        }
        return nullptr;
    }
    if (lru_.isEmpty() || lru_.last() != page) {
        lru_.removeOne(page);
        lru_.append(page);
    }
    const int k = r % kPage;
    return k < it->size() ? &(*it)[k] : nullptr;
}

void ResultModel::onRows(qint64 id, qint64 from, const QCborArray& rows) {
    if (id != id_) return;
    const int page = int(from / kPage);
    pending_.remove(page);
    stale_.remove(page);
    QVector<Row> v;
    v.reserve(rows.size());
    bool outdated = false;
    for (const QCborValue& rv : rows) {
        const QCborArray a = rv.toArray();
        Row x;
        x.name = a.at(0).toString();
        x.dir = a.at(1).toString();
        x.size = a.at(2).toInteger();
        x.mtime = a.at(3).toInteger();
        x.isdir = a.at(4).toBool();
        x.btime = a.at(5).toInteger();  // старый демон этих полей не присылает — будут нули
        x.mode = quint32(a.at(6).toInteger());
        x.uid = quint32(a.at(7).toInteger());
        x.gid = quint32(a.at(8).toInteger());
        outdated |= x.name.isEmpty();
        v.push_back(std::move(x));
    }
    pages_.insert(page, std::move(v));
    lru_.removeOne(page);  // без повторов: иначе страница вытеснялась бы, пока она на экране
    lru_.append(page);
    while (lru_.size() > 200) pages_.remove(lru_.takeFirst());  // ~50 тыс. строк в памяти
    const int first = page * kPage;
    const int last = std::min<int>(first + kPage, int(total_)) - 1;
    if (last >= first) {
        emit dataChanged(index(first, 0), index(last, ColumnCount - 1));
        emit rowsLoaded(first, last);
    }
    if (outdated) emit rowsOutdated();
}

void ResultModel::loadStat(const Row& x) const {
    struct statx sx {};
    const QByteArray p = QFile::encodeName(x.dir == u"/"_s ? u'/' + x.name
                                                                     : x.dir + u'/' + x.name);
    if (statx(AT_FDCWD, p.constData(), AT_SYMLINK_NOFOLLOW | AT_STATX_DONT_SYNC, STATX_ATIME | STATX_BLOCKS, &sx) == 0) {
        x.atime = (sx.stx_mask & STATX_ATIME) ? qint64(sx.stx_atime.tv_sec) : 0;
        x.disk = (sx.stx_mask & STATX_BLOCKS) ? qint64(sx.stx_blocks) * 512 : 0;
    } else {
        x.atime = x.disk = 0;  // нет доступа или файла уже нет
    }
}

QString ResultModel::fullPath(int r) const {
    const Row* x = row(r);
    if (!x || x->name.isEmpty()) return {};
    return x->dir == u"/"_s ? u'/' + x->name : x->dir + u'/' + x->name;
}

QVariant ResultModel::data(const QModelIndex& idx, int role) const {
    if (!idx.isValid()) return {};
    const Row* x = row(idx.row());
    const DisplaySettings* ds = DisplaySettings::instance();
    if (!x) return role == Qt::DisplayRole && idx.column() == Name ? u"…"_s : QVariant();
    switch (role) {
        case Qt::DisplayRole:
            switch (idx.column()) {
                case Name: return x->name;
                case Path: return x->dir;
                case FullPath: return fullPath(idx.row());
                case Size:
                    return x->isdir ? DirSizer::instance()->text(fullPath(idx.row()), x->mtime)
                                    : x->name.isEmpty() ? QString() : DisplaySettings::size(x->size);
                case Modified: return ds->date(x->mtime);
                case Created: return ds->date(x->btime);
                case Extension: {
                    const qsizetype dot = x->name.lastIndexOf(u'.');
                    return x->isdir || dot <= 0 ? QString() : x->name.mid(dot + 1);
                }
                case Type: return x->name.isEmpty() ? QString() : type_for(x->name, x->isdir);
                case Owner: return x->mode ? user_name(x->uid) : QString();
                case Group: return x->mode ? group_name(x->gid) : QString();
                case Permissions: return x->mode ? ds->permissions(x->mode) : QString();
                case Accessed:
                    if (x->atime < 0) loadStat(*x);
                    return ds->date(x->atime);
                case DiskSize:
                    if (x->disk < 0) loadStat(*x);
                    return x->isdir ? QString() : DisplaySettings::size(x->disk);
            }
            break;
        case Qt::DecorationRole:
            if (idx.column() == Name && !x->name.isEmpty()) return icon_for(x->name, x->isdir);
            break;
        case Qt::TextAlignmentRole:
            if (idx.column() == Size || idx.column() == DiskSize) return int(Qt::AlignRight | Qt::AlignVCenter);
            break;
        case Qt::FontRole:
            if (idx.column() == Permissions) {
                static const QFont mono(u"monospace"_s);
                return mono;
            }
            break;
        case Qt::ToolTipRole:
            return plain_tooltip(fullPath(idx.row()));
        case FullPathRole:
            return fullPath(idx.row());
        case IsDirRole:
            return x->isdir;
        case DirRole:
            return x->dir;
        case MtimeRole:
            return x->mtime;
        case NameRole:
            return x->name;
    }
    return {};
}

QString ResultModel::columnTitle(int c) {
    switch (c) {
        case Name: return tr("Имя");
        case Path: return tr("Путь");
        case Size: return tr("Размер");
        case Modified: return tr("Изменён");
        case Created: return tr("Создан");
        case Extension: return tr("Расширение");
        case Type: return tr("Тип");
        case Owner: return tr("Владелец");
        case Group: return tr("Группа");
        case Permissions: return tr("Права");
        case Accessed: return tr("Открыт");
        case DiskSize: return tr("На диске");
        case FullPath: return tr("Полный путь");
    }
    return {};
}

QString ResultModel::sortKey(int c) {
    switch (c) {
        case Name: return u"name"_s;
        case Path:
        case FullPath: return u"path"_s;
        case Size: return u"size"_s;
        case Modified: return u"mtime"_s;
        case Created: return u"btime"_s;
        case Extension:
        case Type: return u"ext"_s;
        case Owner: return u"owner"_s;
        case Group: return u"group"_s;
        case Permissions: return u"mode"_s;
    }
    return {};
}

bool ResultModel::sortable(int c) { return !sortKey(c).isEmpty(); }

QVariant ResultModel::headerData(int section, Qt::Orientation o, int role) const {
    if (o != Qt::Horizontal) return {};
    if (role == Qt::DisplayRole) return columnTitle(section);
    if (role == Qt::ToolTipRole && !sortable(section))
        return tr("Читается с диска для видимых строк; сортировка по этому столбцу недоступна");
    return {};
}

Qt::ItemFlags ResultModel::flags(const QModelIndex& idx) const {
    return idx.isValid() ? Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsDragEnabled : Qt::NoItemFlags;
}

QStringList ResultModel::mimeTypes() const { return {u"text/uri-list"_s}; }

QMimeData* ResultModel::mimeData(const QModelIndexList& indexes) const {
    QList<QUrl> urls;
    QSet<int> seen;
    for (const QModelIndex& i : indexes)
        if (!seen.contains(i.row())) {
            seen.insert(i.row());
            const QString p = fullPath(i.row());
            if (!p.isEmpty()) urls << QUrl::fromLocalFile(p);
        }
    auto* md = new QMimeData;
    md->setUrls(urls);
    return md;
}

void ResultModel::sort(int column, Qt::SortOrder order) {
    if (column < 0 || column >= ColumnCount) return;
    if (!sortable(column)) {
        emit sortUnavailable(column);
        return;
    }
    emit sortRequested(sortKey(column), order == Qt::DescendingOrder);
}

}  // namespace bx
