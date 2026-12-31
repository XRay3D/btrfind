#include "display.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QLocale>
#include <QMutexLocker>
#include <QStandardPaths>
#include <QTextDocument>

#ifdef BTRFIND_HAVE_KIO
#include <KConfig>
#include <KConfigGroup>
#include <KFormat>
#else
#include <QSettings>
#endif

#include <dirent.h>
#include <fts.h>
#include <sys/stat.h>

using namespace Qt::StringLiterals;

namespace bx {
namespace {

constexpr int kMaxQueue = 1000;             // при быстрой прокрутке старые запросы уже не нужны
constexpr qsizetype kMaxCache = 50000;
constexpr qint64 kContentTtlMs = 60 * 1000;  // размер содержимого меняется и без изменения mtime папки

QString symbolic(mode_t m) {
    QString s(10, u'-');
    if (S_ISDIR(m)) s[0] = u'd';
    else if (S_ISLNK(m)) s[0] = u'l';
    else if (S_ISSOCK(m)) s[0] = u's';
    else if (S_ISFIFO(m)) s[0] = u'p';
    else if (S_ISCHR(m)) s[0] = u'c';
    else if (S_ISBLK(m)) s[0] = u'b';
    const char16_t* rwx = u"rwxrwxrwx";
    for (int i = 0; i < 9; ++i)
        if (m & (0400 >> i)) s[i + 1] = rwx[i];
    if (m & S_ISUID) s[3] = (m & S_IXUSR) ? u's' : u'S';
    if (m & S_ISGID) s[6] = (m & S_IXGRP) ? u's' : u'S';
    if (m & S_ISVTX) s[9] = (m & S_IXOTH) ? u't' : u'T';
    return s;
}

QString count_text(qint64 n) {  // «1 объект, 2 объекта, 5 объектов»
    const qint64 d = n % 10, h = n % 100;
    const QString t = d == 1 && h != 11                             ? QObject::tr("%1 объект")
                      : d >= 2 && d <= 4 && (h < 12 || h > 14)      ? QObject::tr("%1 объекта")
                                                                    : QObject::tr("%1 объектов");
    return t.arg(QLocale().toString(n));
}

qint64 count_entries(const QByteArray& path) {
    DIR* d = opendir(path.constData());
    if (!d) return -1;
    qint64 n = 0;
    while (const dirent* e = readdir(d)) {
        const char* s = e->d_name;
        if (s[0] == '.' && (!s[1] || (s[1] == '.' && !s[2]))) continue;
        ++n;
    }
    closedir(d);
    return n;
}

// Как в Dolphin: видимый размер файлов, без перехода на другие ФС и по ссылкам, не глубже depth.
template <class Stop>
qint64 content_size(QByteArray path, int depth, Stop stop) {
    char* roots[] = {path.data(), nullptr};
    FTS* t = fts_open(roots, FTS_PHYSICAL | FTS_XDEV | FTS_NOCHDIR, nullptr);
    if (!t) return -1;
    qint64 total = -1;
    while (FTSENT* n = fts_read(t)) {
        if (stop()) break;
        if (n->fts_info == FTS_D) {
            if (n->fts_level == 0) total = 0;
            if (n->fts_level > depth) fts_set(t, n, FTS_SKIP);
        } else if (n->fts_info == FTS_DNR && n->fts_level == 0) {
            total = -1;  // саму папку прочитать нельзя
        } else if (n->fts_info == FTS_F && n->fts_statp->st_blocks > 0) {
            total += n->fts_statp->st_size;
        }
    }
    fts_close(t);
    return total;
}

}  // namespace

// ---------------------------------------------------------------- DisplaySettings

DisplaySettings* DisplaySettings::instance() {
    static auto* s = new DisplaySettings(qApp);
    return s;
}

DisplaySettings::DisplaySettings(QObject* parent)
    : QObject(parent), v_(read()),
      file_(QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + u"/dolphinrc"_s) {
    // KConfig заменяет файл целиком (rename), поэтому слежение каждый раз ставится заново.
    reload_.setSingleShot(true);
    reload_.setInterval(200);
    connect(&watcher_, &QFileSystemWatcher::fileChanged, &reload_, qOverload<>(&QTimer::start));
    connect(&reload_, &QTimer::timeout, this, [this] {
        watch();
        const Values v = read();
        if (v == v_) return;
        v_ = v;
        emit changed();
    });
    watch();
}

void DisplaySettings::watch() {
    watcher_.removePath(file_);
    if (QFile::exists(file_)) watcher_.addPath(file_);
}

DisplaySettings::Values DisplaySettings::read() {
    Values v;
#ifdef BTRFIND_HAVE_KIO
    const KConfig cfg(u"dolphinrc"_s, KConfig::NoGlobals);
    const KConfigGroup g = cfg.group(u"ContentDisplay"_s);
    auto str = [&](const char* key) { return g.readEntry(key, QString()); };
    v.relativeDates = g.readEntry("UseShortRelativeDates", v.relativeDates);
    v.depth = g.readEntry("RecursiveDirectorySizeLimit", v.depth);
#else
    const QSettings cfg(QStandardPaths::locate(QStandardPaths::GenericConfigLocation, u"dolphinrc"_s),
                        QSettings::IniFormat);
    auto str = [&](const char* key) { return cfg.value(u"ContentDisplay/"_s + QLatin1StringView(key)).toString(); };
    v.relativeDates = str("UseShortRelativeDates") != u"false"_s;
    if (const int d = str("RecursiveDirectorySizeLimit").toInt(); d > 0) v.depth = d;
#endif
    // Перечисления KConfigXT хранятся по имени, старые записи — числом.
    auto choice = [&](const char* key, std::initializer_list<QStringView> names, int def) {
        const QString s = str(key);
        int i = 0;
        for (QStringView n : names) {
            if (s.compare(n, Qt::CaseInsensitive) == 0 || s == QString::number(i)) return i;
            ++i;
        }
        return def;
    };
    v.dirSize = DirSize(choice("DirectorySizeMode", {u"ContentCount", u"ContentSize", u"None"}, 0));
    v.perm = PermFormat(choice("UsePermissionsFormat", {u"SymbolicFormat", u"NumericFormat", u"CombinedFormat"}, 0));
    v.elide = choice("ElidingMode", {u"Right", u"Middle"}, 1) == 0 ? Qt::ElideRight : Qt::ElideMiddle;
    return v;
}

QString DisplaySettings::date(qint64 secs) const {
    if (secs <= 0) return {};
    const QDateTime t = QDateTime::fromSecsSinceEpoch(secs);
    if (!v_.relativeDates) return QLocale().toString(t, QLocale::ShortFormat);
#ifdef BTRFIND_HAVE_KIO
    return KFormat().formatRelativeDateTime(t, QLocale::ShortFormat);
#else
    const qint64 days = t.date().daysTo(QDate::currentDate());
    const QString time = QLocale().toString(t.time(), QLocale::ShortFormat);
    if (days == 0) return tr("Сегодня, %1").arg(time);
    if (days == 1) return tr("Вчера, %1").arg(time);
    return QLocale().toString(t, QLocale::ShortFormat);
#endif
}

QString DisplaySettings::size(qint64 bytes) {
#ifdef BTRFIND_HAVE_KIO
    return KFormat().formatByteSize(double(bytes));
#else
    return QLocale().formattedDataSize(bytes, 1, QLocale::DataSizeIecFormat);
#endif
}

QString DisplaySettings::permissions(mode_t mode) const {
    const QString octal = QString::number(mode & 07777, 8);
    switch (v_.perm) {
        case PermFormat::Symbolic: return symbolic(mode);
        case PermFormat::Numeric: return octal;
        case PermFormat::Combined: return symbolic(mode) + u" ("_s + octal + u')';
    }
    return {};
}

// ---------------------------------------------------------------- DirSizer

DirSizer* DirSizer::instance() {
    static auto* s = new DirSizer(qApp);
    return s;
}

DirSizer::DirSizer(QObject* parent) : QObject(parent) {
    pool_.setMaxThreadCount(1);  // диск читается последовательно, интерфейс не ждёт
    notify_.setSingleShot(true);
    notify_.setInterval(50);
    connect(&notify_, &QTimer::timeout, this, &DirSizer::updated);
    connect(DisplaySettings::instance(), &DisplaySettings::changed, this, [this] {
        generation_.fetchAndAddRelaxed(1);
        {
            const QMutexLocker lk(&mu_);
            queue_.clear();
        }
        cache_.clear();
    });
}

DirSizer::~DirSizer() {
    generation_.fetchAndAddRelaxed(1);
    {
        const QMutexLocker lk(&mu_);
        queue_.clear();
    }
    pool_.waitForDone();
}

QString DirSizer::text(const QString& path, qint64 mtime) {
    const DisplaySettings* ds = DisplaySettings::instance();
    if (ds->dirSize() == DisplaySettings::DirSize::None || path.isEmpty()) return {};
    const bool content = ds->dirSize() == DisplaySettings::DirSize::Content;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();

    auto it = cache_.find(path);
    const bool fresh = it != cache_.end() && it->stamp && it->mtime == mtime &&
                       (!content || now - it->stamp < kContentTtlMs);
    if (!fresh && (it == cache_.end() || !it->queued)) {
        if (cache_.size() >= kMaxCache) {
            const QMutexLocker lk(&mu_);
            queue_.clear();
            cache_.clear();
            it = cache_.end();
        }
        if (it == cache_.end()) it = cache_.insert(path, {});
        it->mtime = mtime;
        it->queued = true;
        const QMutexLocker lk(&mu_);
        queue_.append({path, content, ds->dirSizeDepth(), generation_.loadRelaxed()});
        if (queue_.size() > kMaxQueue) {
            if (auto old = cache_.find(queue_.takeFirst().path); old != cache_.end()) old->queued = false;
            it = cache_.find(path);
        }
        if (!running_) {
            running_ = true;
            pool_.start([this] { work(); });
        }
    }
    if (it->value < 0) return {};
    return content ? DisplaySettings::size(it->value) : count_text(it->value);
}

void DirSizer::work() {
    for (;;) {
        Job job;
        {
            const QMutexLocker lk(&mu_);
            if (queue_.isEmpty()) {
                running_ = false;
                return;
            }
            job = queue_.takeLast();
        }
        auto stop = [&] { return generation_.loadRelaxed() != job.generation; };
        const QByteArray p = QFile::encodeName(job.path);
        const qint64 v = job.content ? content_size(p, job.depth, stop) : count_entries(p);
        if (!stop()) QMetaObject::invokeMethod(this, [this, job, v] { done(job, v); }, Qt::QueuedConnection);
    }
}

void DirSizer::done(const Job& job, qint64 value) {
    if (job.generation != generation_.loadRelaxed()) return;
    auto it = cache_.find(job.path);
    if (it == cache_.end()) return;
    it->queued = false;
    it->value = value;
    it->stamp = QDateTime::currentMSecsSinceEpoch();
    if (!notify_.isActive()) notify_.start();
}

QString printable(const QString& s) {
    QString r = s;
    for (QChar& c : r) {
        const char16_t u = c.unicode();
        if (u < 0x20)
            c = QChar(char16_t(0x2400 + u));  // ␊, ␉, ␛ …
        else if (u == 0x7f)
            c = QChar(u'\u2421');
        else if ((u >= 0x80 && u < 0xa0) || u == 0x200e || u == 0x200f || u == 0x2028 || u == 0x2029 ||
                 (u >= 0x202a && u <= 0x202e) || (u >= 0x2066 && u <= 0x2069))
            c = QChar::ReplacementCharacter;
    }
    return r;
}

QString rich_text(const QString& s) { return printable(s).toHtmlEscaped(); }

QString plain_tooltip(const QString& s) {
    const QString p = printable(s);
    return Qt::mightBeRichText(p) ? u"<p>%1</p>"_s.arg(p.toHtmlEscaped()) : p;
}

}  // namespace bx
