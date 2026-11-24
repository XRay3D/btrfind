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
#include <QThreadPool>

#include <chrono>
#include <mutex>
#include <shared_mutex>

using namespace Qt::StringLiterals;

namespace bx {
namespace {

Access peer_access(QLocalSocket* s) {
    Access a;
    ucred cr{};
    socklen_t len = sizeof cr;
    if (getsockopt(int(s->socketDescriptor()), SOL_SOCKET, SO_PEERCRED, &cr, &len) < 0) {
        a.uid = UINT32_MAX - 1;  // неизвестный — видит только общедоступное
        return a;
    }
    a.uid = cr.uid;
    a.gids.push_back(cr.gid);
    passwd pw{}, *res = nullptr;
    char buf[4096];
    if (getpwuid_r(cr.uid, &pw, buf, sizeof buf, &res) == 0 && res) {
        int n = 64;
        std::vector<gid_t> g(n);
        if (getgrouplist(pw.pw_name, pw.pw_gid, g.data(), &n) < 0) {
            g.resize(n);
            getgrouplist(pw.pw_name, pw.pw_gid, g.data(), &n);
        }
        for (int i = 0; i < n; ++i) a.gids.push_back(g[i]);
    }
    return a;
}



}  // namespace

// ---------------------------------------------------------------- Session

Session::Session(Daemon& d, QLocalSocket* sock, QObject* parent) : QObject(parent), d_(d), sock_(sock) {
    sock_->setParent(this);
    access_ = peer_access(sock_);
    connect(sock_, &QLocalSocket::readyRead, this, &Session::on_ready_read);
    connect(sock_, &QLocalSocket::disconnected, this, &QObject::deleteLater);
}

Session::~Session() {
    if (cancel_) cancel_->store(true);
}

void Session::push(const QCborMap& m) {
    if (sock_->state() == QLocalSocket::ConnectedState) proto::send(sock_, m);
}

void Session::on_ready_read() {
    reader_.feed(sock_->readAll());
    QCborMap m;
    bool error = false;
    while (reader_.next(m, error)) handle(m);
    if (error) sock_->disconnectFromServer();
}

void Session::handle(const QCborMap& m) {
    const QString op = m.value(u"op"_s).toString();
    if (op == u"search"_s)
        start_search(m);
    else if (op == u"rows"_s)
        send_rows(m);
    else if (op == u"sum"_s)
        send_sum(m);
    else if (op == u"status"_s)
        push(d_.status());
}

void Session::start_search(const QCborMap& m) {
    const qint64 id = m.value(u"id"_s).toInteger();
    latest_id_ = id;
    if (cancel_) cancel_->store(true);  // предыдущий поиск больше не нужен
    cancel_ = std::make_shared<std::atomic<bool>>(false);

    QueryOptions qo;
    qo.case_sensitive = m.value(u"case"_s).toBool();
    qo.regex = m.value(u"regex"_s).toBool();
    qo.match_path = m.value(u"path"_s).toBool();
    const std::string text = m.value(u"q"_s).toString().toStdString();
    const std::string filter = m.value(u"filter"_s).toString().toStdString();  // доп. условия (пресет GUI)
    const SortKey key = sort_key_from(m.value(u"sort"_s).toString().toStdString());
    const bool desc = m.value(u"desc"_s).toBool();
    const Access access = access_;
    auto cancel = cancel_;
    QPointer<Session> self(this);
    Daemon* d = &d_;

    QThreadPool::globalInstance()->start([=] {
        const auto t0 = std::chrono::steady_clock::now();
        QCborMap reply{{u"op"_s, u"result"_s}, {u"id"_s, id}};
        std::vector<Ref> refs;
        std::vector<uint64_t> epochs;
        {
            std::shared_lock vl(d->volumes_mu);
            std::vector<std::shared_lock<std::shared_timed_mutex>> locks;
            std::vector<SearchVolume> svs;
            QCborArray busy;  // тома, индекс которых сейчас недоступен (загрузка, скан, догон)
            epochs.assign(d->volumes.size(), 0);
            for (auto& v : d->volumes) {
                const VolState st = v->state.load();
                if (st == VolState::Removed || st == VolState::Error) continue;
                if (st == VolState::Pending || st == VolState::Loading) {
                    busy.append(QString::fromStdString(v->path));
                    continue;
                }
                // Не ждать долго: пока догон держит индекс, ищем по остальным томам.
                std::shared_lock<std::shared_timed_mutex> lk(v->mu, std::chrono::milliseconds(300));
                if (!lk.owns_lock() || v->index.entries.empty()) {
                    busy.append(QString::fromStdString(v->path));
                    continue;
                }
                locks.push_back(std::move(lk));
                svs.push_back({&v->index, v->id});
                epochs[v->id] = v->index.epoch;
            }
            reply.insert(u"busy"_s, busy);
            Query q = parse_query(text, qo);
            if (q.ok() && !filter.empty()) {
                QueryOptions fo;
                fo.case_sensitive = qo.case_sensitive;
                Query f = parse_query(filter, fo);
                if (!f.ok()) q.error = f.error;
                for (auto& g : f.groups) q.groups.push_back(std::move(g));
            }
            if (!q.ok()) {
                reply.insert(u"error"_s, QString::fromStdString(q.error));
            } else {
                refs = run_search(q, svs, &access, cancel.get(), nullptr);
                if (!cancel->load()) {
                    sort_results(refs, svs, key, desc);
                    std::vector<const Index*> by_vol(d->volumes.size(), nullptr);
                    for (const auto& sv : svs) by_vol[sv.vol] = sv.ix;
                    const Totals t = sum_results(refs, by_vol, 0, refs.size());
                    reply.insert(u"bytes"_s, qint64(t.bytes));
                    reply.insert(u"files"_s, qint64(t.files));
                    reply.insert(u"dirs"_s, qint64(t.dirs));
                }
            }
        }
        if (cancel->load()) return;
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        reply.insert(u"total"_s, qint64(refs.size()));
        reply.insert(u"ms"_s, ms);
        QMetaObject::invokeMethod(
            d,  // контекст — демон (живёт всегда); сессия могла уже закрыться
            [self, id, reply, refs = std::move(refs), epochs = std::move(epochs)]() mutable {
                if (!self || id != self->latest_id_) return;
                self->result_id_ = id;
                self->results_ = std::move(refs);
                self->epochs_ = std::move(epochs);
                self->push(reply);
            },
            Qt::QueuedConnection);
    });
}

void Session::send_sum(const QCborMap& m) {
    // Размер выделенного: диапазоны строк последнего результата [from, to).
    const qint64 id = m.value(u"id"_s).toInteger();
    QCborMap reply{{u"op"_s, u"sum"_s}, {u"id"_s, id},
                   {u"tag"_s, m.value(u"tag"_s)}};
    if (id == result_id_) {
        std::shared_lock vl(d_.volumes_mu);
        std::vector<std::shared_lock<std::shared_timed_mutex>> locks;
        std::vector<const Index*> by_vol(d_.volumes.size(), nullptr);
        for (auto& v : d_.volumes) {
            std::shared_lock<std::shared_timed_mutex> lk(v->mu, std::chrono::milliseconds(100));
            if (!lk.owns_lock()) continue;  // том занят — без него (главный поток не блокируется)
            if (v->id < epochs_.size() && v->index.epoch == epochs_[v->id]) by_vol[v->id] = &v->index;
            locks.push_back(std::move(lk));
        }
        Totals t;
        for (const QCborValue& r : m.value(u"ranges"_s).toArray()) {
            const QCborArray a = r.toArray();
            const Totals p = sum_results(results_, by_vol, size_t(std::max<qint64>(0, a.at(0).toInteger())),
                                         size_t(std::max<qint64>(0, a.at(1).toInteger())));
            t.bytes += p.bytes;
            t.files += p.files;
            t.dirs += p.dirs;
        }
        reply.insert(u"bytes"_s, qint64(t.bytes));
        reply.insert(u"files"_s, qint64(t.files));
        reply.insert(u"dirs"_s, qint64(t.dirs));
    }
    push(reply);
}

void Session::send_rows(const QCborMap& m) {
    const qint64 id = m.value(u"id"_s).toInteger();
    const qint64 from = std::max<qint64>(0, m.value(u"from"_s).toInteger());
    const qint64 count = std::clamp<qint64>(m.value(u"count"_s).toInteger(), 0, 5000);
    QCborMap reply{{u"op"_s, u"rows"_s}, {u"id"_s, id},
                   {u"from"_s, from}};
    QCborArray rows;
    if (id == result_id_) {
        std::shared_lock vl(d_.volumes_mu);
        const qint64 to = std::min<qint64>(from + count, qint64(results_.size()));
        Volume* locked = nullptr;
        std::shared_lock<std::shared_timed_mutex> lk;
        for (qint64 k = from; k < to; ++k) {
            const Ref r = results_[size_t(k)];
            const uint32_t vid = ref_vol(r), idx = ref_idx(r);
            Volume* v = vid < d_.volumes.size() ? d_.volumes[vid].get() : nullptr;
            if (v != locked) {
                lk = v ? std::shared_lock<std::shared_timed_mutex>(v->mu, std::chrono::milliseconds(100))
                       : std::shared_lock<std::shared_timed_mutex>();
                locked = v;
            }
            const Index* ix = v && lk.owns_lock() ? &v->index : nullptr;  // том занят — строка-заглушка
            if (!ix || ix->epoch != epochs_[vid] || idx >= ix->entries.size()) {
                rows.append(QCborArray{QString(), QString(), 0, 0, false, 0, 0, 0, 0});  // запись устарела
                continue;
            }
            const std::string_view nm = ix->name(idx);
            const Entry& e = ix->entries[idx];
            rows.append(QCborArray{QString::fromUtf8(nm.data(), qsizetype(nm.size())),
                                   QString::fromStdString(ix->dir_path(idx)), qint64(e.size), qint64(e.mtime),
                                   bool(e.flags & kDir), qint64(e.btime), qint64(e.mode), qint64(e.uid),
                                   qint64(e.gid)});
        }
    }
    reply.insert(u"rows"_s, rows);
    push(reply);
}

// ---------------------------------------------------------------- Server

Server::Server(Daemon& d, QObject* parent) : QObject(parent), d_(d) {
    changed_timer_.setSingleShot(true);
    changed_timer_.setInterval(300);
    connect(&changed_timer_, &QTimer::timeout, this, [this] {
        const QCborMap m{{u"op"_s, u"changed"_s}};
        for (auto& s : sessions_)
            if (s) s->push(m);
        std::erase_if(sessions_, [](const QPointer<Session>& s) { return s.isNull(); });
    });
    connect(&srv_, &QLocalServer::newConnection, this, [this] {
        while (QLocalSocket* sock = srv_.nextPendingConnection()) sessions_.emplace_back(new Session(d_, sock, this));
    });
}

bool Server::listen(const QString& path, QString& err) {
    if (path.toLocal8Bit().size() >= 108) {  // sizeof(sockaddr_un::sun_path)
        err = u"путь сокета длиннее 107 байт"_s;
        return false;
    }
    QDir().mkpath(QFileInfo(path).absolutePath());
    QLocalServer::removeServer(path);
    srv_.setSocketOptions(QLocalServer::WorldAccessOption);
    if (!srv_.listen(path)) {
        err = srv_.errorString();
        return false;
    }
    return true;
}

void Server::notify_changed() {
    if (!changed_timer_.isActive()) changed_timer_.start();
}

}  // namespace bx
