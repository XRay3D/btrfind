#include "server.h"

#include "daemon.h"
#include "query.h"

#include <grp.h>
#include <pwd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <QCborArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLocalSocket>
#include <QtDebug>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <mutex>
#include <shared_mutex>

using namespace Qt::StringLiterals;

namespace bx {
namespace {

using std::chrono::milliseconds;

constexpr int kMaxSearches = 4;         // одновременно (каждый поиск сам по себе многопоточный)
constexpr int kMaxSearchesPerUser = 2;  // остальное — другим пользователям
constexpr double kMaxSearchSec = 10;
constexpr int kMaxSessions = 256;
constexpr int kMaxSessionsPerUser = 24;
constexpr int kFramesPerTurn = 8;             // запросов одного клиента подряд
constexpr qint64 kMaxBacklog = 8 << 20;       // неотправленных байт; дальше ждём, пока клиент прочитает
constexpr qint64 kReadBuffer = 256 * 1024;
constexpr qsizetype kMaxRowsBytes = 8 << 20;  // путей в одном ответе rows

std::vector<uint32_t> peer_groups(int fd, uid_t uid) {
#ifdef SO_PEERGROUPS
    std::vector<gid_t> g(64);
    for (int attempt = 0; attempt < 3; ++attempt) {
        socklen_t len = socklen_t(g.size() * sizeof(gid_t));
        if (getsockopt(fd, SOL_SOCKET, SO_PEERGROUPS, g.data(), &len) == 0) {
            g.resize(len / sizeof(gid_t));
            return {g.begin(), g.end()};
        }
        if (errno != ERANGE) break;
        g.resize(len / sizeof(gid_t) + 1);
    }
#endif
    passwd pw{}, *res = nullptr;
    char buf[4096];
    if (getpwuid_r(uid, &pw, buf, sizeof buf, &res) != 0 || !res) return {};
    int n = 64;
    std::vector<gid_t> list(n);
    if (getgrouplist(pw.pw_name, pw.pw_gid, list.data(), &n) < 0) {
        list.resize(n);
        if (getgrouplist(pw.pw_name, pw.pw_gid, list.data(), &n) < 0) return {};
    }
    list.resize(n);
    return {list.begin(), list.end()};
}

Access peer_access(QLocalSocket* s) {
    Access a;
    ucred cr{};
    socklen_t len = sizeof cr;
    const int fd = int(s->socketDescriptor());
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) < 0) {
        a.uid = UINT32_MAX - 1;  // неизвестный — видит только общедоступное
        return a;
    }
    a.uid = cr.uid;
    a.gids = peer_groups(fd, cr.uid);  // группы самого процесса, а не из /etc/group
    a.gids.push_back(cr.gid);
    return a;
}

std::vector<Volume*> all_volumes(Daemon& d) {
    const std::shared_lock lk(d.volumes_mu);
    std::vector<Volume*> r;
    r.reserve(d.volumes.size());
    for (auto& v : d.volumes) r.push_back(v.get());  // тома живут до конца работы демона
    return r;
}

struct SearchReply {
    QCborMap map;
    std::vector<Ref> refs;
    std::vector<uint64_t> epochs;
    bool ok = false;
};

SearchReply do_search(Daemon& d, const std::string& text, const std::string& filter, const QueryOptions& qo,
                      SortKey key, bool desc, const Access& access, const std::atomic<bool>& cancel) {
    SearchReply r;
    // Разбор (в том числе компиляция регулярного выражения) — до захвата индексов.
    Query q = parse_query(text, qo);
    if (q.ok() && !filter.empty()) {
        QueryOptions fo;
        fo.case_sensitive = qo.case_sensitive;
        Query f = parse_query(filter, fo);
        if (!f.ok()) q.error = f.error;
        q.has_regex |= f.has_regex;
        for (auto& g : f.groups) q.groups.push_back(std::move(g));
    }
    if (!q.ok()) {
        r.map.insert(u"error"_s, QString::fromStdString(q.error));
        return r;
    }
    const std::vector<Volume*> vols = all_volumes(d);
    std::vector<Volume::ReadLock> locks;
    std::vector<SearchVolume> svs;
    QCborArray busy;  // тома, индекс которых сейчас недоступен (загрузка, скан, догон)
    r.epochs.assign(vols.size(), 0);
    for (Volume* v : vols) {
        if (cancel) return r;
        const VolState st = v->state.load();
        if (st == VolState::Removed || st == VolState::Error || !access.reaches(v->path)) continue;
        // Не ждать долго: пока догон держит индекс, ищем по остальным томам.
        Volume::ReadLock lk;
        if (st != VolState::Pending && st != VolState::Loading) lk = v->read_lock(milliseconds(300));
        if (!lk.owns_lock() || v->index.entries.empty()) {
            busy.append(QString::fromStdString(v->path));
            continue;
        }
        locks.push_back(std::move(lk));
        svs.push_back({&v->index, v->id});
        r.epochs[v->id] = v->index.epoch;
    }
    SearchStats st;
    r.refs = run_search(q, svs, &access, &cancel, &st, kMaxSearchSec);
    if (cancel) return r;
    sort_results(r.refs, svs, key, desc);
    r.map.insert(u"busy"_s, busy);
    r.map.insert(u"bytes"_s, qint64(st.totals.bytes));
    r.map.insert(u"files"_s, qint64(st.totals.files));
    r.map.insert(u"dirs"_s, qint64(st.totals.dirs));
    r.map.insert(u"timeout"_s, st.timed_out);
    r.map.insert(u"skipped"_s, qint64(st.too_complex));
    r.ok = true;
    return r;
}

}  // namespace

// ---------------------------------------------------------------- Session

Session::Session(Daemon& d, Server& server, QLocalSocket* sock, Access access)
    : QObject(&server), d_(d), server_(server), sock_(sock), access_(std::move(access)) {
    sock_->setParent(this);
    sock_->setReadBufferSize(kReadBuffer);
    connect(sock_, &QLocalSocket::readyRead, this, &Session::process);
    connect(sock_, &QLocalSocket::bytesWritten, this, [this] {
        if (sock_->bytesToWrite() > kMaxBacklog) return;
        if (std::exchange(changed_pending_, false)) push_changed();
        process_later();
    });
    connect(sock_, &QLocalSocket::disconnected, this, [this] {
        cancel();
        deleteLater();
    });
    process_later();  // данные могли прийти до подключения сигнала
}

Session::~Session() { cancel(); }

void Session::cancel() {
    if (cancel_) cancel_->store(true);
    pending_.reset();
    pending_sum_.reset();
}

void Session::push(const QCborMap& m) {
    if (sock_->state() == QLocalSocket::ConnectedState) proto::send(sock_, m);
}

void Session::push_changed() {
    if (sock_->bytesToWrite() > kMaxBacklog)
        changed_pending_ = true;
    else
        push(QCborMap{{u"op"_s, u"changed"_s}});
}

void Session::process_later() {
    if (std::exchange(process_scheduled_, true)) return;
    QTimer::singleShot(0, this, [this] {
        process_scheduled_ = false;
        process();
    });
}

void Session::process() {
    for (int n = 0; n < kFramesPerTurn; ++n) {
        // Клиент не читает ответы — не принимать новые запросы; продолжим по bytesWritten.
        if (sock_->state() != QLocalSocket::ConnectedState || sock_->bytesToWrite() > kMaxBacklog) return;
        QCborMap m;
        bool error = false;
        while (!reader_.next(m, error)) {
            if (error) {
                sock_->abort();
                return;
            }
            const QByteArray data = sock_->read(kReadBuffer);
            if (data.isEmpty()) return;
            reader_.feed(data);
        }
        handle(m);
    }
    process_later();  // остальное — после других клиентов
}

void Session::handle(const QCborMap& m) {
    const QString op = m.value(u"op"_s).toString();
    if (op == u"search"_s)
        start_search(m);
    else if (op == u"rows"_s)
        send_rows(m);
    else if (op == u"sum"_s)
        start_sum(m);
    else if (op == u"status"_s)
        push(d_.status(access_));
}

void Session::start_search(const QCborMap& m) {
    Request r;
    r.id = m.value(u"id"_s).toInteger();
    r.options.case_sensitive = m.value(u"case"_s).toBool();
    r.options.regex = m.value(u"regex"_s).toBool();
    r.options.match_path = m.value(u"path"_s).toBool();
    r.text = m.value(u"q"_s).toString().toStdString();
    r.filter = m.value(u"filter"_s).toString().toStdString();  // доп. условия (пресет GUI)
    r.key = sort_key_from(m.value(u"sort"_s).toString().toStdString());
    r.desc = m.value(u"desc"_s).toBool();
    latest_id_ = r.id;
    if (cancel_) cancel_->store(true);  // предыдущий поиск больше не нужен
    const bool queued = pending_.has_value();
    pending_ = std::move(r);
    if (!queued) server_.enqueue(this);
}

void Session::run_pending() {
    if (!pending_) return;
    const Request r = std::move(*pending_);
    pending_.reset();
    cancel_ = std::make_shared<std::atomic<bool>>(false);
    server_.run_search_job(access_.uid, [r, cancel = cancel_, access = access_, d = &d_, server = &server_,
                                         self = QPointer<Session>(this)] {
        const auto t0 = std::chrono::steady_clock::now();
        SearchReply reply = do_search(*d, r.text, r.filter, r.options, r.key, r.desc, access, *cancel);
        if (*cancel) return;
        const std::chrono::duration<double, std::milli> ms = std::chrono::steady_clock::now() - t0;
        reply.map.insert(u"op"_s, u"result"_s);
        reply.map.insert(u"id"_s, r.id);
        reply.map.insert(u"total"_s, qint64(reply.refs.size()));
        reply.map.insert(u"ms"_s, ms.count());
        auto result = std::make_shared<Result>(Result{r.id, std::move(reply.refs), std::move(reply.epochs)});
        QMetaObject::invokeMethod(
            server,  // контекст — сервер (живёт всегда); сессия могла уже закрыться
            [self, id = r.id, ok = reply.ok, map = std::move(reply.map), result = std::move(result)] {
                if (!self || id != self->latest_id_) return;
                if (ok) self->result_ = result;  // при ошибке в запросе прежние строки остаются доступны
                self->push(map);
            },
            Qt::QueuedConnection);
    });
}

void Session::start_sum(const QCborMap& m) {
    // Размер выделенного: диапазоны строк последнего результата [from, to).
    SumRequest r;
    r.id = m.value(u"id"_s).toInteger();
    r.tag = m.value(u"tag"_s).toInteger();
    if (r.id == result_->id) {
        const qint64 size = qint64(result_->refs.size());
        for (const QCborValue& v : m.value(u"ranges"_s).toArray()) {
            const QCborArray a = v.toArray();
            const qint64 from = std::clamp<qint64>(a.at(0).toInteger(), 0, size);
            const qint64 to = std::clamp<qint64>(a.at(1).toInteger(), 0, size);
            if (from < to) r.ranges.emplace_back(size_t(from), size_t(to));
        }
        // Перекрытия слить: работы не больше, чем строк в результате, и ничего не считается дважды.
        std::sort(r.ranges.begin(), r.ranges.end());
        size_t n = 0;
        for (const auto& x : r.ranges) {
            if (n && x.first <= r.ranges[n - 1].second)
                r.ranges[n - 1].second = std::max(r.ranges[n - 1].second, x.second);
            else
                r.ranges[n++] = x;
        }
        r.ranges.resize(n);
    }
    pending_sum_ = std::move(r);
    if (!sum_running_) run_sum();
}

void Session::run_sum() {
    if (!pending_sum_) return;
    const SumRequest r = std::move(*pending_sum_);
    pending_sum_.reset();
    sum_running_ = true;
    server_.sum_pool_.start([r, result = result_, access = access_, d = &d_, server = &server_,
                             self = QPointer<Session>(this)] {
        QCborMap reply{{u"op"_s, u"sum"_s}, {u"id"_s, r.id}, {u"tag"_s, r.tag}};
        if (r.id == result->id) {
            const std::vector<Volume*> vols = all_volumes(*d);
            std::vector<Volume::ReadLock> locks;
            std::vector<const Index*> by_vol(vols.size(), nullptr);
            for (Volume* v : vols) {
                if (v->state == VolState::Removed || v->id >= result->epochs.size() || !access.reaches(v->path)) continue;
                auto lk = v->read_lock(milliseconds(300));
                if (!lk.owns_lock() || v->index.epoch != result->epochs[v->id]) continue;
                by_vol[v->id] = &v->index;
                locks.push_back(std::move(lk));
            }
            const Totals t = sum_results(result->refs, by_vol, r.ranges, &access);
            reply.insert(u"bytes"_s, qint64(t.bytes));
            reply.insert(u"files"_s, qint64(t.files));
            reply.insert(u"dirs"_s, qint64(t.dirs));
        }
        QMetaObject::invokeMethod(
            server,
            [self, reply] {
                if (!self) return;
                self->push(reply);
                self->sum_running_ = false;
                self->run_sum();
            },
            Qt::QueuedConnection);
    });
}

void Session::send_rows(const QCborMap& m) {
    const qint64 id = m.value(u"id"_s).toInteger();
    const qint64 from = std::max<qint64>(0, m.value(u"from"_s).toInteger());
    const qint64 count = std::clamp<qint64>(m.value(u"count"_s).toInteger(), 0, 5000);
    QCborMap reply{{u"op"_s, u"rows"_s}, {u"id"_s, id}, {u"from"_s, from}};
    QCborArray rows;
    if (id == result_->id && from < qint64(result_->refs.size())) {
        const qint64 to = std::min<qint64>(from + count, qint64(result_->refs.size()));
        // Каждый том захватывается не больше одного раза на запрос; занятый — строки-заглушки.
        struct Locked {
            const Index* ix = nullptr;
            Volume::ReadLock lk;
        };
        std::map<uint32_t, Locked> locked;
        qsizetype bytes = 0;
        for (qint64 k = from; k < to; ++k) {
            const Ref r = result_->refs[size_t(k)];
            const uint32_t vid = ref_vol(r), idx = ref_idx(r);
            auto it = locked.find(vid);
            if (it == locked.end()) {
                it = locked.emplace(vid, Locked{}).first;
                Volume* v = d_.volumes[vid].get();
                if (v->state != VolState::Removed && access_.reaches(v->path)) {
                    it->second.lk = v->read_lock(milliseconds(100));
                    if (it->second.lk.owns_lock() && v->index.epoch == result_->epochs[vid]) it->second.ix = &v->index;
                }
            }
            // Права проверяются заново: после поиска каталог могли закрыть.
            const Index* ix = it->second.ix;
            std::string dir;
            if (ix && bytes < kMaxRowsBytes && access_.visible(*ix, idx)) dir = ix->dir_path(idx);
            if (dir.empty()) {
                rows.append(QCborArray{QString(), QString(), 0, 0, false, 0, 0, 0, 0});  // запись устарела
                continue;
            }
            const std::string_view nm = ix->name(idx);
            const Entry& e = ix->entries[idx];
            bytes += qsizetype(dir.size() + nm.size());
            rows.append(QCborArray{QString::fromUtf8(nm.data(), qsizetype(nm.size())), QString::fromStdString(dir),
                                   qint64(e.size), qint64(e.mtime), bool(e.flags & kDir), qint64(e.btime),
                                   qint64(e.mode), qint64(e.uid), qint64(e.gid)});
        }
    }
    reply.insert(u"rows"_s, rows);
    push(reply);
}

// ---------------------------------------------------------------- Server

Server::Server(Daemon& d, QObject* parent) : QObject(parent), d_(d) {
    search_pool_.setMaxThreadCount(kMaxSearches);
    search_pool_.setExpiryTimeout(-1);  // у каждого потока своя команда OpenMP — не пересоздавать её
    sum_pool_.setMaxThreadCount(2);
    changed_timer_.setSingleShot(true);
    changed_timer_.setInterval(300);
    connect(&changed_timer_, &QTimer::timeout, this, [this] {
        for (auto& s : sessions_)
            if (s) s->push_changed();
    });
    connect(&srv_, &QLocalServer::newConnection, this, [this] {
        while (QLocalSocket* sock = srv_.nextPendingConnection()) accept(sock);
    });
    // QLocalServer закрывается сам, если не удалось принять подключение (например, кончились дескрипторы).
    relisten_timer_.setInterval(5000);
    connect(&relisten_timer_, &QTimer::timeout, this, [this] {
        QString err;
        if (!srv_.isListening() && !listen(path_, err)) qWarning().noquote() << u"сокет не открывается:"_s << err;
    });
}

Server::~Server() { shutdown(); }

bool Server::listen(const QString& path, QString& err) {
    if (path.toLocal8Bit().size() >= 108) {  // sizeof(sockaddr_un::sun_path)
        err = u"путь сокета длиннее 107 байт"_s;
        return false;
    }
    path_ = path;
    QDir().mkpath(QFileInfo(path).absolutePath());
    QLocalServer::removeServer(path);
    srv_.setSocketOptions(QLocalServer::WorldAccessOption);
    if (!srv_.listen(path)) {
        err = srv_.errorString();
        return false;
    }
    relisten_timer_.start();
    return true;
}

void Server::accept(QLocalSocket* sock) {
    std::erase_if(sessions_, [](const QPointer<Session>& s) { return s.isNull(); });
    Access a = peer_access(sock);
    const auto same = std::count_if(sessions_.begin(), sessions_.end(),
                                    [&](const QPointer<Session>& s) { return s->uid() == a.uid; });
    if (a.uid != 0 && (sessions_.size() >= size_t(kMaxSessions) || same >= kMaxSessionsPerUser)) {
        sock->abort();
        sock->deleteLater();
        return;
    }
    sessions_.emplace_back(new Session(d_, *this, sock, std::move(a)));
}

void Server::notify_changed() {
    if (!changed_timer_.isActive()) changed_timer_.start();
}

void Server::enqueue(Session* s) {
    queue_.emplace_back(s);
    start_searches();
}

void Server::start_searches() {
    for (auto it = queue_.begin(); it != queue_.end() && running_total_ < kMaxSearches;) {
        const QPointer<Session> s = *it;
        if (s && running_[s->uid()] >= kMaxSearchesPerUser) {
            ++it;  // пропустить вперёд другого пользователя
            continue;
        }
        it = queue_.erase(it);
        if (s) s->run_pending();
    }
}

void Server::run_search_job(uint32_t uid, std::function<void()> job) {
    ++running_[uid];
    ++running_total_;
    search_pool_.start([this, uid, job = std::move(job)] {
        job();
        QMetaObject::invokeMethod(
            this,
            [this, uid] {
                if (--running_[uid] == 0) running_.erase(uid);
                --running_total_;
                start_searches();
            },
            Qt::QueuedConnection);
    });
}

void Server::shutdown() {
    relisten_timer_.stop();
    changed_timer_.stop();
    srv_.close();
    queue_.clear();
    for (auto& s : sessions_)
        if (s) s->cancel();
    search_pool_.waitForDone();
    sum_pool_.waitForDone();
}

}  // namespace bx
