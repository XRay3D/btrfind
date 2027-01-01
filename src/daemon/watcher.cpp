#include "watcher.h"

#include "mounts.h"
#include "reconcile.h"

#include <fcntl.h>
#include <sys/fanotify.h>
#include <unistd.h>

#include <QByteArray>
#include <QSocketNotifier>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <set>
#include <string_view>
#include <utility>

namespace bx {
namespace {

constexpr int kBtrfsFidMin = 0x4d, kBtrfsFidMax = 0x4f;  // FILEID_BTRFS_*: objectid, root_objectid, ...
constexpr int kReadsPerTurn = 8;         // затем — вернуться в цикл событий: запросы клиентов не ждут
constexpr int kUnmountGraceMs = 300;
constexpr size_t kMaxDeferred = 200000;  // больше — дешевле догнать по generation
constexpr uint64_t kMask = FAN_CREATE | FAN_DELETE | FAN_RENAME | FAN_CLOSE_WRITE | FAN_ATTRIB | FAN_ONDIR;

}  // namespace

Watcher::Watcher(Resolver r, QObject* parent) : QObject(parent), resolve_(std::move(r)) {
    deferTimer_ = new QTimer(this);
    deferTimer_->setSingleShot(true);
    deferTimer_->setInterval(500);
    connect(deferTimer_, &QTimer::timeout, this, &Watcher::apply_deferred);
}

Watcher::~Watcher() {
    for (auto& g : groups_) close(g->fan);
}

void Watcher::unwatch(const FsUuid& uuid) {
    std::erase_if(groups_, [&](const std::unique_ptr<Group>& g) {
        if (g->uuid != uuid) return false;
        delete g->sn;
        close(g->fan);
        return true;
    });
}

std::vector<FsUuid> Watcher::lost() const {
    std::vector<FsUuid> r;
    for (auto& g : groups_) {
        std::ifstream f("/proc/self/fdinfo/" + std::to_string(g->fan));
        bool marked = !f;  // /proc недоступен — судить не о чем
        for (std::string line; !marked && std::getline(f, line);) marked = line.starts_with("fanotify sdev:");
        if (!marked) r.push_back(g->uuid);
    }
    return r;
}

bool Watcher::watching(const FsUuid& uuid) const {
    for (auto& g : groups_)
        if (g->uuid == uuid) return true;
    return false;
}

bool Watcher::watch_fs(const FsUuid& uuid, const std::string& device, bool immediate, std::string& err) {
    if (watching(uuid)) return true;
    auto g = std::make_unique<Group>();
    g->uuid = uuid;
    g->fan = fanotify_init(FAN_CLASS_NOTIF | FAN_CLOEXEC | FAN_NONBLOCK | FAN_REPORT_DFID_NAME | FAN_UNLIMITED_QUEUE,
                           O_RDONLY | O_LARGEFILE);
    if (g->fan < 0) {
        err = std::string("fanotify_init: ") + strerror(errno);
        return false;
    }
    // Метка ставится на ФС целиком и живёт, пока та смонтирована; само монтирование больше не нужно —
    // иначе ФС оставалась бы активной и после umount.
    const UniqueFd top(open_btrfs_toplevel(device, err));
    if (!top) {
        close(g->fan);
        return false;
    }
    if (fanotify_mark(g->fan, FAN_MARK_ADD | FAN_MARK_FILESYSTEM, kMask, top.get(), nullptr) < 0) {
        err = std::string("fanotify_mark: ") + strerror(errno);
        close(g->fan);
        return false;
    }
    Group* raw = g.get();
    g->sn = new QSocketNotifier(g->fan, QSocketNotifier::Read, this);
    connect(g->sn, &QSocketNotifier::activated, this, [this, raw, immediate] {
        if (immediate) {
            read_events(*raw, kReadsPerTurn);
            return;
        }
        raw->sn->setEnabled(false);
        QTimer::singleShot(kUnmountGraceMs, raw->sn, [this, raw] {  // контекст — sn: удаляется вместе с группой
            raw->sn->setEnabled(true);
            read_events(*raw, kReadsPerTurn);
        });
    });
    groups_.push_back(std::move(g));
    return true;
}

void Watcher::drain() {
    for (auto& g : groups_)
        for (int n = 0; n < 1000 && !read_events(*g, kReadsPerTurn); ++n) {}
    apply_deferred();
}

bool Watcher::has_deferred(const Volume* v) const {
    return std::any_of(deferred_.begin(), deferred_.end(), [v](const Item& it) { return it.vol == v; });
}

void Watcher::apply_deferred() {
    std::vector<Item> items;
    items.swap(deferred_);
    if (apply(items)) emit changed();
}

bool Watcher::apply(std::vector<Item>& items) {
    // Подряд идущие события одного тома — под одной блокировкой.
    bool any = false;
    size_t i = 0;
    while (i < items.size()) {
        Volume* v = items[i].vol;
        const VolState st = v->state.load();
        size_t j = i;
        while (j < items.size() && items[j].vol == v) ++j;
        if (st == VolState::Removed) {
            i = j;
            continue;
        }
        // До конца загрузки или первого скана события копятся: догон мог начаться раньше них.
        const bool early = st == VolState::Pending || st == VolState::Loading || st == VolState::Scanning;
        Volume::WriteLock lk;
        if (!early) lk = v->write_lock(std::chrono::milliseconds(100));
        if (!lk.owns_lock()) {
            // Индекс занят — не блокировать главный поток; повторим позже.
            for (; i < j; ++i) deferred_.push_back(std::move(items[i]));
            if (deferred_.size() > kMaxDeferred) {
                std::erase_if(deferred_, [v](const Item& it) { return it.vol == v; });
                emit overflow(QByteArray(reinterpret_cast<const char*>(v->uuid.data()), 16));
            }
            if (!deferred_.empty()) deferTimer_->start();
            continue;
        }
        if (v->index.entries.empty()) {
            i = j;
            continue;
        }
        const UniqueFd root = v->open_root();
        if (!root) {
            v->missed = true;
            emit unreachable();
            i = j;
            continue;
        }
        const uint64_t version = v->index.version;
        Reconciler rec(v->index, v->dev, nullptr, root.get());
        // Сверка читает текущее состояние диска, поэтому повтор того же имени в пачке не нужен.
        std::set<std::pair<uint64_t, std::string_view>> seen;
        uint64_t open_ino = 0;
        int dirfd = -1;
        for (; i < j; ++i) {
            Item& it = items[i];
            if (!seen.emplace(it.dir_ino, it.name).second) continue;
            if (dirfd < 0 || open_ino != it.dir_ino) {
                if (dirfd >= 0) close(dirfd);
                dirfd = open_by_handle_at(root.get(), reinterpret_cast<file_handle*>(it.handle.data()),
                                          O_PATH | O_DIRECTORY | O_CLOEXEC);
                open_ino = it.dir_ino;
            }
            if (dirfd < 0) continue;  // каталог уже удалён — его удаление придёт отдельным событием
            const uint32_t dir = v->index.dir_for_ino(it.dir_ino);
            if (dir != kNone) {
                rec.reconcile_name(dir, dirfd, it.name);
                // Вместе с содержимым меняется и дата самого каталога.
                if (seen.emplace(it.dir_ino, ".").second && v->index.alive(dir)) rec.reconcile_name(dir, dirfd, ".");
                ++stats.applied;
                continue;
            }
            // Каталог неизвестен индексу: найти ближайшего известного предка и сверить от него.
            std::string pth = fd_path(dirfd), child;
            uint32_t anc = kNone;
            while (path_within(pth, v->path)) {
                anc = v->index.lookup(pth);
                if (anc != kNone || pth == v->path) break;
                const size_t slash = pth.rfind('/');
                child = pth.substr(slash + 1);
                pth = slash == 0 ? "/" : pth.substr(0, slash);
            }
            const int afd = anc != kNone && !child.empty() ? rec.open_dir(anc) : -1;
            if (afd >= 0) {
                rec.reconcile_name(anc, afd, child);
                close(afd);
            } else {
                ++stats.unknown;
            }
        }
        if (dirfd >= 0) close(dirfd);
        any |= v->index.version != version;
    }
    return any;
}

bool Watcher::read_events(Group& g, int max_reads) {
    alignas(fanotify_event_metadata) static char buf[256 * 1024];
    std::vector<Item> items;
    bool overflowed = false, empty = false;

    for (int k = 0; k < max_reads; ++k) {
        const ssize_t n = read(g.fan, buf, sizeof buf);
        if (n <= 0) {  // EAGAIN — очередь пуста
            empty = true;
            break;
        }
        // Ядро выравнивает события по 4 байта, а в заголовке есть 64-битное поле — читать его только копией.
        for (const char *at = buf, *stop = buf + n; size_t(stop - at) >= sizeof(fanotify_event_metadata);) {
            fanotify_event_metadata md;
            std::memcpy(&md, at, sizeof md);
            if (md.event_len < sizeof md || md.event_len > size_t(stop - at)) break;
            const char* p = at + md.metadata_len;
            const char* end = at + md.event_len;
            at = end;
            ++stats.events;
            if (md.mask & FAN_Q_OVERFLOW) {
                overflowed = true;
                continue;
            }
            std::vector<Item> ev;  // для RENAME: сначала новое имя, потом старое
            while (p + sizeof(fanotify_event_info_header) <= end) {
                const auto* ih = reinterpret_cast<const fanotify_event_info_header*>(p);
                if (ih->len == 0) break;
                const uint8_t t = ih->info_type;
                if (t == FAN_EVENT_INFO_TYPE_DFID_NAME || t == FAN_EVENT_INFO_TYPE_OLD_DFID_NAME ||
                    t == FAN_EVENT_INFO_TYPE_NEW_DFID_NAME) {
                    const auto* fi = reinterpret_cast<const fanotify_event_info_fid*>(ih);
                    const auto* fh = reinterpret_cast<const file_handle*>(fi->handle);
                    if (fh->handle_type >= kBtrfsFidMin && fh->handle_type <= kBtrfsFidMax && fh->handle_bytes >= 16) {
                        uint64_t obj = 0, root = 0;
                        std::memcpy(&obj, fh->f_handle, 8);
                        std::memcpy(&root, fh->f_handle + 8, 8);
                        if (Volume* v = resolve_(g.uuid, root)) {
                            Item it{v, obj, {}, reinterpret_cast<const char*>(fh->f_handle) + fh->handle_bytes};
                            const char* hb = reinterpret_cast<const char*>(fh);
                            it.handle.assign(hb, hb + sizeof(file_handle) + fh->handle_bytes);
                            if (t == FAN_EVENT_INFO_TYPE_NEW_DFID_NAME)
                                ev.insert(ev.begin(), std::move(it));
                            else
                                ev.push_back(std::move(it));
                        }
                    }
                }
                p += ih->len;
            }
            for (auto& it : ev) items.push_back(std::move(it));
        }
    }

    const bool any = apply(items);
    if (overflowed) {
        ++stats.overflows;
        emit overflow(QByteArray(reinterpret_cast<const char*>(g.uuid.data()), 16));
    }
    if (any) emit changed();
    return empty;
}

}  // namespace bx
