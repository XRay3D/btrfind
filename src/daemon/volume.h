#pragma once
// Том = один подтом btrfs, смонтированный в path: его индекс, состояние и операции обновления.

#include "btrfs_tree.h"
#include "fsutil.h"
#include "index.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

namespace bx {

enum class VolState : int { Pending, Loading, Scanning, CatchingUp, Ready, Error, Removed };
const char* state_name(VolState s);

class Volume {
public:
    Volume(uint32_t id, std::string path, FsUuid uuid, uint64_t subvol, std::string device, DevId dev);
    Volume(const Volume&) = delete;
    Volume& operator=(const Volume&) = delete;

    const uint32_t id;
    const std::string path;  // точка монтирования (или путь вложенного подтома)
    const FsUuid uuid;
    const uint64_t subvol;
    const std::string device;
    const DevId dev;

    // Корень подтома открывается только на время работы: постоянно открытый каталог не дал бы
    // размонтировать том («устройство занято»). Пусто — том отмонтирован или закрыт другим монтированием.
    UniqueFd open_root() const;
    std::atomic<bool> missed{false};  // изменения пропущены: корень не открылся, нужен догон

    Index index;  // защищён read_lock()/write_lock()
    using ReadLock = std::shared_lock<std::shared_timed_mutex>;
    using WriteLock = std::unique_lock<std::shared_timed_mutex>;
    // С таймаутом: поиск и события не ждут бесконечно, пока догон/скан держит индекс.
    // Читатели уступают ждущему писателю, иначе поток поисков не дал бы индексу обновиться.
    ReadLock read_lock(std::chrono::milliseconds wait) const;
    WriteLock write_lock();
    WriteLock write_lock(std::chrono::milliseconds wait);

    const std::atomic<bool>* stop = nullptr;  // флаг остановки демона (прерывает догон)
    std::atomic<VolState> state{VolState::Pending};
    bool set_state(VolState s);  // false — том уже отмонтирован (Removed — навсегда)
    std::atomic<uint64_t> generation{0};  // все изменения до этой транзакции отражены в индексе
    std::atomic<bool> privileged{true};   // доступны ioctl дерева (root)
    static constexpr uint64_t kNeverSaved = UINT64_MAX;
    std::atomic<uint64_t> saved_version{kNeverSaved};  // index.version при последнем сохранении
    std::vector<NestedSubvol> nested;     // вложенные подтома из последнего скана

    std::string state_file(const std::string& dir) const;
    uint64_t current_generation() const;

    // Выполняются в рабочем потоке; индекс подменяется/меняется под эксклюзивной блокировкой.
    bool load(const std::string& dir, std::string& log);
    bool full_scan(std::string& log);
    bool catch_up(std::string& log);
    bool compact();  // если накопилось много удалённых; true — номера записей изменились
    bool save(const std::string& dir, uint64_t gen, std::string& log);
    void drop();  // освободить память отмонтированного тома
    bool has_index() const;

private:
    uint64_t settled_generation(int fd) const;
    void replace_index(Index&& nx);

    mutable std::shared_timed_mutex mu_;
    mutable std::atomic<int> writers_waiting_{0};
};

}  // namespace bx
