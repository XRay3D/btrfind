#pragma once
// Сверка индекса с реальной ФС. Все операции идемпотентны и не зависят от порядка событий:
// индекс приводится к тому, что сейчас видит statx/getdents.

#include "btrfs_tree.h"
#include "fsutil.h"
#include "index.h"

#include <atomic>
#include <string>
#include <string_view>
#include <vector>

namespace bx {

class Reconciler {
public:
    struct Stats {
        uint64_t added = 0, removed = 0, moved = 0, updated = 0, dirs_listed = 0;
    };

    // stop — флаг остановки демона: длинная сверка прерывается, индекс остаётся согласованным.
    // rootfd — корень тома: каталоги открываются от него, без прохода по символическим ссылкам.
    Reconciler(Index& ix, DevId dev, const std::atomic<bool>* stop = nullptr, int rootfd = -1)
        : ix_(ix), dev_(dev), stop_(stop), rootfd_(rootfd) {}
    bool stopped() const { return stop_ && stop_->load(std::memory_order_relaxed); }

    // Открыть каталог индекса. Проверяется, что это тот же inode: пока демон (root) идёт по пути,
    // пользователь может подменить папку ссылкой на чужую — её содержимое не должно попасть в индекс.
    int open_dir(uint32_t idx) const;
    // Сверить одно имя в каталоге dir; dirfd открыт на этот каталог. "." — атрибуты самого каталога.
    void reconcile_name(uint32_t dir, int dirfd, std::string_view name);
    // Полная сверка содержимого каталогов: сначала добавления/переносы во всех, потом удаления.
    void rescan_dirs(const std::vector<uint32_t>& dirs);
    // Применить изменения btrfs (collect_changes) — догон после простоя.
    void apply_changes(int volfd, const ChangeSet& cs);
    // Поставить/снять метку точки монтирования (дети скрываются / индексируются заново).
    void set_mountpoint(uint32_t dir, bool on);

    Stats stats;

private:
    static constexpr uint32_t kFind = kNone - 1;  // ребёнка искать по имени
    // child — уже найденный ребёнок с этим именем (kNone — нет), kFind — найти самому.
    void add_or_update(uint32_t dir, std::string_view name, const FsStat& st, uint64_t d_ino, uint32_t child = kFind);
    uint32_t add_mountpoint(uint32_t dir, std::string_view name, const Attrs& a, uint64_t d_ino);
    void fill_dir(uint32_t idx);  // рекурсивно проиндексировать новый каталог
    bool is_ancestor(uint32_t a, uint32_t b) const;
    int open_unchecked(uint32_t idx) const;
    void update_self(uint32_t dir, int dirfd);
    void set_attrs(uint32_t idx, const FsStat& st);
    uint32_t add(uint32_t dir, std::string_view name, const FsStat& st);
    void unmounted(uint32_t dir);

    Index& ix_;
    DevId dev_;
    const std::atomic<bool>* stop_;
    int rootfd_;
};

}  // namespace bx
