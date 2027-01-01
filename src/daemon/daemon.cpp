#include "daemon.h"

#include "access.h"
#include "reconcile.h"
#include "server.h"
#include "watcher.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <QCborArray>
#include <QCoreApplication>
#include <QDir>
#include <QSocketNotifier>
#include <QtDebug>

#include <algorithm>
#include <mutex>
#include <set>
#include <utility>

using namespace Qt::StringLiterals;

namespace bx {
namespace {

using std::chrono::milliseconds;

// Индекс пишется целиком (сотни мегабайт), а догон после сбоя стоит доли секунды, поэтому
// сохраняем, только когда накопилось много изменений или давно не сохраняли.
constexpr uint64_t kSaveMinChanges = 20000;
constexpr auto kSaveMaxAge = std::chrono::hours(6);

}  // namespace

Daemon::Daemon(Options o, QObject* parent) : QObject(parent), o_(std::move(o)) {
    maint_.setMaxThreadCount(1);
    maint_.setExpiryTimeout(-1);
}

Daemon::~Daemon() {
    maint_.waitForDone();
    if (mounts_fd_ >= 0) close(mounts_fd_);
}

void Daemon::log(Volume* v, const std::string& msg) {
    if (v)
        qInfo().noquote() << u"[%1]"_s.arg(QString::fromStdString(v->path)) << QString::fromStdString(msg);
    else
        qInfo().noquote() << QString::fromStdString(msg);
}

bool Daemon::start() {
    if (geteuid() != 0)
        log(nullptr, "предупреждение: демон запущен не от root — индексация обходом каталогов, без живых обновлений "
                     "и догона");
    if (o_.save) QDir().mkpath(QString::fromStdString(o_.state_dir));

    watcher_ = new Watcher([this](const FsUuid& u, uint64_t s) { return find_volume(u, s); }, this);
    server_ = new Server(*this, this);
    connect(watcher_, &Watcher::changed, server_, &Server::notify_changed);
    connect(watcher_, &Watcher::unreachable, this, [this] {
        if (!mounts_timer_.isActive()) mounts_timer_.start();
    });
    connect(watcher_, &Watcher::overflow, this, [this](const QByteArray& u) {
        log(nullptr, "переполнение очереди fanotify — догон изменений");
        for (auto& v : volumes)
            if (std::equal(v->uuid.begin(), v->uuid.end(), u.begin())) schedule(v.get(), Task::CatchUp);
    });

    QString err;
    if (!server_->listen(o_.socket, err)) {
        log(nullptr, "не удалось открыть сокет " + o_.socket.toStdString() + ": " + err.toStdString());
        return false;
    }
    log(nullptr, "сокет: " + o_.socket.toStdString());

    // Изменения таблицы монтирования: poll(/proc/self/mountinfo) -> POLLPRI.
    mounts_fd_ = open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC);
    if (mounts_fd_ >= 0) {
        mounts_sn_ = new QSocketNotifier(mounts_fd_, QSocketNotifier::Exception, this);
        connect(mounts_sn_, &QSocketNotifier::activated, this, [this] { mounts_timer_.start(); });
    }
    mounts_timer_.setSingleShot(true);
    mounts_timer_.setInterval(500);
    connect(&mounts_timer_, &QTimer::timeout, this, &Daemon::mounts_changed);

    save_timer_.setInterval(o_.save_interval_min * 60 * 1000);
    connect(&save_timer_, &QTimer::timeout, this, [this] { maintain(false); });
    save_timer_.start();
    mounts_ = read_mountinfo();
    discover();
    return true;
}

Volume* Daemon::find_volume(const FsUuid& uuid, uint64_t subvol) {
    for (auto& v : volumes)
        if (v->subvol == subvol && v->uuid == uuid && v->state != VolState::Removed) return v.get();
    return nullptr;
}

Volume* Daemon::add_volume(const std::string& path, bool from_mount) {
    const UniqueFd root(open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!root) return nullptr;
    const int fd = root.get();
    FsStat st;
    SubvolInfo si;
    FsUuid uuid{};
    std::string err;
    if (!stat_at(fd, ".", st) || st.a.ino != BTRFS_FIRST_FREE_OBJECTID || !get_subvol_info(fd, si, err) ||
        !fs_uuid(fd, uuid, err) || find_volume(uuid, si.treeid) || (!from_mount && si.snapshot))
        // Вложенные снимки (Timeshift, snapper) не индексируем: каждый — полная копия системы.
        return nullptr;
    std::string device;
    size_t best = 0;
    for (const auto& m : mounts_)
        if (m.fstype == "btrfs" && path_within(path, m.mountpoint) && m.mountpoint.size() >= best) {
            device = m.source;  // самое глубокое btrfs-монтирование, содержащее путь
            best = m.mountpoint.size();
        }
    Volume* v;
    {
        std::unique_lock lk(volumes_mu);
        volumes.push_back(std::make_unique<Volume>(uint32_t(volumes.size()), path, uuid, si.treeid, device, st.dev));
        v = volumes.back().get();
        v->stop = &stopping_;
        slots_.push_back({.from_mount = from_mount});
    }
    log(v, "том: подтом '" + si.name + "' (id " + std::to_string(si.treeid) + "), ФС " + uuid_str(uuid));
    watch(v);  // до скана: изменения во время него не потеряются
    schedule(v, Task::Init);
    return v;
}

void Daemon::watch(Volume* v) {
    if (geteuid() != 0 || watcher_->watching(v->uuid) || watch_failed_.count(v->uuid)) return;
    std::string err;
    // Системную ФС на ходу не размонтируют — её события обрабатываем без задержки.
    const UniqueFd sys(open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    FsUuid sys_uuid{};
    const bool system = fs_uuid(sys.get(), sys_uuid, err) && sys_uuid == v->uuid;
    if (watcher_->watch_fs(v->uuid, v->device, system, err)) {
        log(nullptr, "живые изменения: fanotify на ФС " + uuid_str(v->uuid) + " (" + v->device + ")");
    } else {
        watch_failed_.insert(v->uuid);
        log(nullptr, "fanotify недоступен на ФС " + uuid_str(v->uuid) + ": " + err + " — только догон при запуске");
    }
}

void Daemon::discover() {
    for (const auto& m : mounts_) {
        if (m.fstype != "btrfs") continue;
        // Временные служебные монтирования (Timeshift монтирует верхний подтом в /run/timeshift/…
        // на время копирования) не индексируем; съёмные носители в /run/media — индексируем.
        if (path_within(m.mountpoint, "/run") && !path_within(m.mountpoint, "/run/media")) continue;
        bool known = false;
        for (auto& v : volumes)
            if (v->path == m.mountpoint && v->state != VolState::Removed) known = true;
        if (!known) add_volume(m.mountpoint, true);
    }
}

void Daemon::schedule(Volume* v, Task t, uint64_t save_gen) {
    if (stopping_ || v->state == VolState::Removed) return;
    Slot& slot = slots_[v->id];
    if (slot.busy) {
        if (t == Task::CatchUp) slot.catch_up_again = true;
        return;
    }
    slot.busy = true;
    const std::string dir = o_.state_dir;
    const bool use_saved = o_.save;
    maint_.start([this, v, t, dir, use_saved, save_gen] {
        if (stopping_) return;
        std::string msg;
        bool ok = false, renumbered = false;
        if (v->state == VolState::Removed) {
            v->drop();
        } else if (t == Task::Save) {
            renumbered = v->compact();
            ok = !use_saved || v->save(dir, save_gen, msg);
            if (ok && use_saved) v->generation = save_gen;
            if (renumbered) msg += msg.empty() ? "индекс сжат" : " (после сжатия)";
        } else {
            bool have = false;
            if (t == Task::CatchUp) {
                have = v->has_index();
            } else if (use_saved) {
                v->set_state(VolState::Loading);
                std::string lmsg;
                have = v->load(dir, lmsg);
                log(v, lmsg);
            }
            if (have) {
                v->set_state(VolState::CatchingUp);
                ok = v->catch_up(msg);
                if (!ok && !stopping_) log(v, msg + " — сканирую заново");
            }
            if (!ok && !stopping_) {
                v->set_state(VolState::Scanning);
                ok = v->full_scan(msg);
            }
        }
        QMetaObject::invokeMethod(
            this, [this, v, t, ok, renumbered, msg] { task_done(v, t, ok, renumbered, msg); }, Qt::QueuedConnection);
    });
}

void Daemon::task_done(Volume* v, Task t, bool ok, bool renumbered, const std::string& msg) {
    Slot& slot = slots_[v->id];
    slot.busy = false;
    if (!msg.empty()) log(v, msg);
    if (v->state == VolState::Removed) {
        maint_.start([v] { v->drop(); });
        return;
    }
    if (t == Task::Save) {
        slot.saved_at = std::chrono::steady_clock::now();  // и при ошибке: не повторять запись каждые 10 минут
        if (renumbered) server_->notify_changed();
    } else if (ok) {
        after_ready(v);
    } else {
        v->set_state(VolState::Error);
    }
    if (std::exchange(slot.catch_up_again, false)) schedule(v, Task::CatchUp);
}

void Daemon::after_ready(Volume* v) {
    v->set_state(VolState::Ready);
    if (!apply_mountpoints(v)) mounts_timer_.start();
    if (v->privileged) add_nested(v);
    server_->notify_changed();
    if (o_.save && v->saved_version == Volume::kNeverSaved) schedule(v, Task::Save, v->generation);
}

bool Daemon::apply_mountpoints(Volume* v) {
    // Точки монтирования внутри тома, для которых этот том — самый глубокий владелец.
    std::vector<std::pair<std::string, uint64_t>> found;  // путь и inode, если это может быть bind того же каталога
    for (const auto& m : mounts_) {
        if (m.mountpoint == v->path || !path_within(m.mountpoint, v->path)) continue;
        const Volume* owner = nullptr;
        for (auto& o : volumes)
            if (o->state != VolState::Removed && o->path != m.mountpoint && path_within(m.mountpoint, o->path) &&
                (!owner || o->path.size() > owner->path.size()))
                owner = o.get();
        if (owner != v) continue;
        FsStat st;
        const bool same_dev =
            m.fstype == "btrfs" && stat_at(AT_FDCWD, m.mountpoint.c_str(), st) && st.exists && st.dev == v->dev;
        found.emplace_back(m.mountpoint, same_dev ? st.a.ino : 0);
    }
    const UniqueFd root = v->open_root();
    if (!root) return false;
    const auto lk = v->write_lock(milliseconds(100));
    if (!lk.owns_lock()) return false;  // главный поток не должен ждать конца догона
    std::set<std::string> inside;
    Reconciler rec(v->index, v->dev, nullptr, root.get());
    for (const auto& [mp, ino] : found) {
        const uint32_t idx = v->index.lookup(mp);
        // Bind-монтирование того же каталога того же подтома (systemd ProtectSystem/ReadWritePaths,
        // ручной bind ro) показывает то же содержимое — ничего не скрывает.
        if (ino && idx != kNone && v->index.entries[idx].ino == ino) continue;
        inside.insert(mp);
        if (idx != kNone) rec.set_mountpoint(idx, true);
    }
    for (uint32_t i = 1; i < v->index.entries.size(); ++i) {
        const Entry& e = v->index.entries[i];
        if ((e.flags & (kMountpoint | kDeleted)) == kMountpoint && !inside.count(v->index.path(i)))
            rec.set_mountpoint(i, false);  // отмонтировали — содержимое снова индексируется
    }
    return true;
}

void Daemon::add_nested(Volume* v) {
    std::vector<RootRef> refs;
    std::string err;
    {
        const UniqueFd root = v->open_root();
        if (!root || !root_refs(root.get(), v->subvol, refs, err)) return;
    }
    for (const auto& r : refs) {
        if (find_volume(v->uuid, r.child_id)) continue;
        std::string path;
        {
            const auto lk = v->read_lock(milliseconds(1000));
            if (!lk.owns_lock()) return;
            const uint32_t d = v->index.dir_for_ino(r.dirid);
            if (d == kNone) continue;
            path = v->index.path(d);
        }
        path = (path == "/" ? "" : path) + "/" + r.name;
        if (Volume* nv = add_volume(path, false)) log(nv, "вложенный подтом");
    }
}

void Daemon::maintain(bool final) {
    // Номер транзакции берём до разбора событий: всё, что в неё попало, к концу разбора уже в индексе.
    // Минус один — текущая транзакция ещё может пополниться.
    std::vector<uint64_t> gen(volumes.size());
    for (auto& v : volumes) {
        gen[v->id] = v->generation;
        if (v->state != VolState::Ready || !v->privileged || !watcher_->watching(v->uuid)) continue;
        if (const uint64_t g = v->current_generation()) gen[v->id] = std::max(gen[v->id], g - 1);
    }
    watcher_->drain();
    const std::vector<FsUuid> lost = watcher_->lost();  // перемонтированы — события могли пропасть
    for (auto& v : volumes) {
        const Slot& slot = slots_[v->id];
        if (v->state != VolState::Ready || (slot.busy && !final)) continue;
        // Часть событий ещё не применена или пропущена — их покроет догон с прежнего номера.
        const bool behind = slot.busy || slot.catch_up_again || v->missed || watcher_->has_deferred(v.get()) ||
                            std::find(lost.begin(), lost.end(), v->uuid) != lost.end();
        const uint64_t g = behind ? v->generation.load() : gen[v->id];
        uint64_t version = 0, live = 0;
        bool sparse = false;
        {
            const auto lk = v->read_lock(milliseconds(final ? 5000 : 50));
            if (!lk.owns_lock()) continue;
            version = v->index.version;
            live = v->index.live;
            sparse = v->index.needs_compaction();
        }
        const uint64_t saved = v->saved_version;
        const bool changed = version != saved;
        if (final) {
            std::string msg;
            if (!o_.save || !changed) continue;
            v->compact();
            if (v->save(o_.state_dir, g, msg)) v->generation = g;
            log(v.get(), msg);
            continue;
        }
        const bool due = saved == Volume::kNeverSaved || version - saved > std::max(kSaveMinChanges, live / 50) ||
                         (changed && std::chrono::steady_clock::now() - slot.saved_at > kSaveMaxAge);
        if (sparse || (o_.save && due)) schedule(v.get(), Task::Save, g);
    }
}

void Daemon::retire(Volume* v) {
    log(v, "том отмонтирован");
    v->state = VolState::Removed;
    if (!slots_[v->id].busy) maint_.start([v] { v->drop(); });  // занятый освободит task_done
    const bool last = std::none_of(volumes.begin(), volumes.end(), [&](const std::unique_ptr<Volume>& o) {
        return o->uuid == v->uuid && o->state != VolState::Removed;
    });
    if (last) {
        watcher_->unwatch(v->uuid);
        watch_failed_.erase(v->uuid);
    }
}

void Daemon::mounts_changed() {
    mounts_ = read_mountinfo();
    // ФС могли размонтировать и тут же смонтировать снова: таблица монтирования та же, а метки fanotify
    // уже нет, и изменения между ними пропущены. Такие тома открываются заново — с догоном.
    const std::vector<FsUuid> lost = watcher_->lost();
    bool nested_lost = false;
    for (auto& v : volumes) {
        if (v->state == VolState::Removed) continue;
        bool still = std::find(lost.begin(), lost.end(), v->uuid) == lost.end() && v->open_root();
        if (still && slots_[v->id].from_mount)
            still = std::any_of(mounts_.begin(), mounts_.end(), [&](const MountInfo& m) {
                return m.mountpoint == v->path && m.fstype == "btrfs";
            });
        if (!still) {
            nested_lost |= !slots_[v->id].from_mount;
            retire(v.get());
        } else if (v->missed.exchange(false)) {
            schedule(v.get(), Task::CatchUp);
        }
    }
    discover();
    std::vector<Volume*> ready;  // add_nested добавляет тома — обходить volumes нельзя
    for (auto& v : volumes)
        if (v->state == VolState::Ready) ready.push_back(v.get());
    for (Volume* v : ready) {
        if (!apply_mountpoints(v)) mounts_timer_.start();
        if (nested_lost && v->privileged) add_nested(v);  // вложенный подтом могли переименовать
    }
    server_->notify_changed();
}

void Daemon::shutdown() {
    save_timer_.stop();
    server_->shutdown();  // поиски держат индексы — завершить их первыми
    stopping_ = true;     // идущий догон прервётся, не дожидаясь конца
    maint_.waitForDone();
    QCoreApplication::sendPostedEvents(this);  // итоги завершившихся задач
    maintain(true);
}

QCborMap Daemon::status(const Access& access) {
    QCborArray vols;
    for (auto& v : volumes) {
        if (!access.reaches(v->path)) continue;
        uint64_t entries = 0;
        if (const auto lk = v->read_lock(milliseconds(0)); lk.owns_lock()) entries = v->index.live;
        vols.append(QCborMap{{u"path"_s, QString::fromStdString(v->path)},
                             {u"subvol"_s, qint64(v->subvol)},
                             {u"uuid"_s, QString::fromStdString(uuid_str(v->uuid))},
                             {u"entries"_s, qint64(entries)},
                             {u"state"_s, QString::fromLatin1(state_name(v->state))},
                             {u"generation"_s, qint64(v->generation.load())},
                             {u"live"_s, watcher_->watching(v->uuid)}});
    }
    return QCborMap{{u"op"_s, u"status"_s},
                    {u"version"_s, QString::fromLatin1(BTRFIND_VERSION)},
                    {u"volumes"_s, vols},
                    {u"events"_s, qint64(watcher_->stats.events)}};
}

}  // namespace bx
