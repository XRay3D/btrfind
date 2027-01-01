#include "volume.h"

#include "fold.h"
#include "reconcile.h"
#include "storage.h"
#include "walk_scan.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <thread>
#include <utility>

namespace bx {
namespace {
double now_sec() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::string fmt(const char* f, auto... args) {
    char b[1024];
    snprintf(b, sizeof b, f, args...);
    return b;
}
}  // namespace

const char* state_name(VolState s) {
    switch (s) {
        case VolState::Pending: return "pending";
        case VolState::Loading: return "loading";
        case VolState::Scanning: return "scanning";
        case VolState::CatchingUp: return "catching-up";
        case VolState::Ready: return "ready";
        case VolState::Error: return "error";
        case VolState::Removed: return "removed";
    }
    return "?";
}

Volume::Volume(uint32_t id_, std::string path_, FsUuid uuid_, uint64_t subvol_, std::string device_, DevId dev_)
    : id(id_), path(std::move(path_)), uuid(uuid_), subvol(subvol_), device(std::move(device_)), dev(dev_) {}

UniqueFd Volume::open_root() const {
    UniqueFd fd(open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    FsStat st;
    FsUuid u{};
    std::string err;
    // Номер устройства после размонтирования может достаться другому подтому — сверяем и ФС.
    if (!fd || !stat_at(fd.get(), ".", st) || !st.exists || st.dev != dev || st.a.ino != BTRFS_FIRST_FREE_OBJECTID ||
        !fs_uuid(fd.get(), u, err) || u != uuid)
        return UniqueFd();
    return fd;
}

Volume::ReadLock Volume::read_lock(std::chrono::milliseconds wait) const {
    using Clock = std::chrono::steady_clock;
    const auto until = Clock::now() + wait;
    while (writers_waiting_.load(std::memory_order_relaxed) > 0 && Clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return ReadLock(mu_, until);
}

Volume::WriteLock Volume::write_lock() {
    ++writers_waiting_;
    WriteLock lk(mu_);
    --writers_waiting_;
    return lk;
}

Volume::WriteLock Volume::write_lock(std::chrono::milliseconds wait) {
    ++writers_waiting_;
    WriteLock lk(mu_, wait);
    --writers_waiting_;
    return lk;
}

bool Volume::set_state(VolState s) {
    VolState cur = state.load();
    while (cur != VolState::Removed)
        if (state.compare_exchange_weak(cur, s)) return true;
    return false;
}

void Volume::replace_index(Index&& nx) {
    {
        const auto lk = write_lock();
        nx.epoch = index.epoch + 1;
        nx.version += index.version;  // номер версии только растёт
        std::swap(index, nx);
    }
    // старый индекс освобождается в nx уже без блокировки
    const Index old = std::move(nx);
}

void Volume::drop() { replace_index(Index{}); }

bool Volume::has_index() const {
    const ReadLock lk(mu_);
    return !index.entries.empty();
}

std::string Volume::state_file(const std::string& dir) const {
    return dir + "/" + uuid_str(uuid) + "-" + std::to_string(subvol) + ".idx";
}

uint64_t Volume::current_generation() const {
    SubvolInfo si;
    std::string err;
    const UniqueFd root = open_root();
    return root && get_subvol_info(root.get(), si, err) ? si.generation : 0;
}

// Номер транзакции, все изменения до которой включительно уже видны в дереве.
uint64_t Volume::settled_generation(int fd) const {
    if (privileged)
        if (const uint64_t t = commit_transaction(fd)) return t;
    SubvolInfo si;
    std::string err;
    const uint64_t g = get_subvol_info(fd, si, err) ? si.generation : 0;
    return g ? g - 1 : 0;  // текущая транзакция ещё может пополниться
}

bool Volume::load(const std::string& dir, std::string& log) {
    const double t0 = now_sec();
    Index nx;
    StoredMeta meta, expect;
    expect.uuid = uuid;
    expect.subvol = subvol;
    std::string err;
    if (!load_index(state_file(dir), nx, meta, expect, err)) {
        log = "индекс не загружен: " + err;
        return false;
    }
    if (nx.root_path != path) {  // том смонтирован в другое место — пути внутри индекса относительные
        nx.root_path = path;
        nx.lroot_path = fold_case(path == "/" ? std::string() : path);
    }
    const uint64_t live = nx.live;
    replace_index(std::move(nx));
    saved_version = index.version;
    generation = meta.generation;
    log = fmt("загружен индекс: %llu записей за %.2f с, generation %llu", (unsigned long long)live,
              now_sec() - t0, (unsigned long long)meta.generation);
    return true;
}

bool Volume::full_scan(std::string& log) {
    const double t0 = now_sec();
    const UniqueFd root = open_root();
    if (!root) {
        log = "том недоступен";
        return false;
    }
    const uint64_t g0 = settled_generation(root.get());
    // Размер только что записанного файла попадает в дерево лишь вместе с данными, и события об этом нет:
    // без сброса в индексе навсегда остался бы 0. Сброшенное позже g0 перепроверит догон после скана.
    if (privileged) syncfs(root.get());
    Index nx;
    std::string err;
    TreeScanStats st;
    const char* method = "ioctl";
    if (scan_subvolume(root.get(), path, 0, nx, st, err)) {
        privileged = true;
        nested = st.nested;
    } else {
        privileged = false;  // без root: обход каталогов
        method = "обход (нет прав на ioctl)";
        WalkStats ws;
        std::string werr;
        if (!walk_scan(path, {}, nx, ws, werr)) {
            log = "скан не удался: " + err + "; " + werr;
            return false;
        }
    }
    const uint64_t live = nx.live;
    replace_index(std::move(nx));
    saved_version = kNeverSaved;
    generation = g0;
    log = fmt("полный скан (%s): %llu записей за %.2f с", method, (unsigned long long)live, now_sec() - t0);
    if (privileged) {  // изменения, случившиеся во время скана
        std::string clog;
        catch_up(clog);
        log += "; " + clog;
    }
    return true;
}

bool Volume::catch_up(std::string& log) {
    if (!privileged) return full_scan(log);
    const double t0 = now_sec();
    const UniqueFd root = open_root();
    if (!root) {
        log = "том недоступен";
        return false;
    }
    const uint64_t g0 = settled_generation(root.get());
    const uint64_t since = generation;
    ChangeSet cs;
    std::string err;
    if (!collect_changes(root.get(), since, cs, err)) {
        if (errno == EPERM || errno == EACCES) {
            privileged = false;
            return full_scan(log);
        }
        log = "догон не удался: " + err;
        return false;
    }
    Reconciler::Stats rs;
    {
        const auto lk = write_lock();
        Reconciler rec(index, dev, stop, root.get());
        rec.apply_changes(root.get(), cs);
        rs = rec.stats;
        if (rec.stopped()) {  // демон останавливается — generation не продвигаем, догон повторится при запуске
            log = "догон прерван остановкой демона";
            return false;
        }
    }
    generation = g0;
    log = fmt("догон с generation %llu: изменённых inode %zu, +%llu −%llu ↻%llu перенесено %llu, %.3f с",
              (unsigned long long)since, cs.inodes.size(), (unsigned long long)rs.added,
              (unsigned long long)rs.removed, (unsigned long long)rs.updated, (unsigned long long)rs.moved,
              now_sec() - t0);
    return true;
}

bool Volume::compact() {
    const auto lk = write_lock();
    if (!index.needs_compaction()) return false;
    index.compact();
    return true;
}

bool Volume::save(const std::string& dir, uint64_t gen, std::string& log) {
    const double t0 = now_sec();
    StoredMeta meta;
    meta.uuid = uuid;
    meta.subvol = subvol;
    meta.generation = gen;
    std::string err;
    const ReadLock lk(mu_);
    if (!save_index(state_file(dir), index, meta, err)) {
        log = "сохранение не удалось: " + err;
        return false;
    }
    saved_version = index.version;
    log = fmt("сохранено: %llu записей, generation %llu, %.2f с", (unsigned long long)index.live,
              (unsigned long long)gen, now_sec() - t0);
    return true;
}

}  // namespace bx
