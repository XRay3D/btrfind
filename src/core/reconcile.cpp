#include "reconcile.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <unordered_map>
#include <unordered_set>

namespace bx {

int Reconciler::open_unchecked(uint32_t idx) const {
    const std::string p = ix_.path(idx);
    if (p.empty()) return -1;
    const int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    if (rootfd_ < 0) return open(p.c_str(), flags);
    const size_t skip = ix_.root_path == "/" ? 1 : ix_.root_path.size() + 1;
    return open_beneath(rootfd_, idx == 0 || p.size() <= skip ? "." : p.c_str() + skip, flags);
}

int Reconciler::open_dir(uint32_t idx) const {
    const int fd = open_unchecked(idx);
    if (fd < 0) return -1;
    struct stat st {};
    if (fstat(fd, &st) == 0 && st.st_ino == ix_.entries[idx].ino &&
        DevId{gnu_dev_major(st.st_dev), gnu_dev_minor(st.st_dev)} == dev_)
        return fd;
    close(fd);
    return -1;
}

void Reconciler::set_attrs(uint32_t idx, const FsStat& st) {
    ix_.set_attrs(idx, st.a);
    if (st.a.dir) ix_.set_acl(st.a.ino, st.acl);
}

uint32_t Reconciler::add(uint32_t dir, std::string_view name, const FsStat& st) {
    const uint32_t idx = ix_.add(dir, name, st.a);
    if (st.a.dir) ix_.set_acl(st.a.ino, st.acl);
    ++stats.added;
    return idx;
}

void Reconciler::update_self(uint32_t dir, int dirfd) {
    FsStat st;
    if (stat_at(dirfd, ".", st) && st.exists && st.a.dir && st.dev == dev_ && st.a.ino == ix_.entries[dir].ino)
        set_attrs(dir, st);
}

// Поверх каталога больше ничего не смонтировано: снова видно его собственное содержимое.
void Reconciler::unmounted(uint32_t dir) {
    ix_.entries[dir].flags &= uint16_t(~kMountpoint);
    const int fd = open_unchecked(dir);
    if (fd < 0) return;
    FsStat st;
    if (stat_at(fd, ".", st) && st.exists && st.dev == dev_) {
        // inode мог быть неизвестен (каталог впервые увидели уже смонтированным); чужой не принимаем
        const uint64_t known = ix_.entries[dir].ino;
        if (!known && ix_.dir_for_ino(st.a.ino) == kNone) ix_.set_ino(dir, st.a.ino);
        if (ix_.entries[dir].ino == st.a.ino) set_attrs(dir, st);
    }
    close(fd);
    fill_dir(dir);
}

bool Reconciler::is_ancestor(uint32_t a, uint32_t b) const {
    for (uint32_t c = b; c != kNone; c = ix_.entries[c].parent)
        if (c == a) return true;
    return false;
}

uint32_t Reconciler::add_mountpoint(uint32_t dir, std::string_view name, const Attrs& a, uint64_t d_ino) {
    Attrs m = a;
    m.ino = d_ino;  // inode каталога в нашем томе (statx видит корень смонтированной ФС)
    m.dir = true;
    const uint32_t idx = ix_.add(dir, name, m);
    ix_.entries[idx].flags |= kMountpoint;
    ++stats.added;
    return idx;
}

void Reconciler::reconcile_name(uint32_t dir, int dirfd, std::string_view name) {
    if (!ix_.alive(dir) || !ix_.is_dir(dir) || (ix_.entries[dir].flags & kMountpoint)) return;
    if (name == ".") {  // chmod/chown/setfacl самого каталога — от этого зависит, кому видно содержимое
        update_self(dir, dirfd);
        return;
    }
    if (name.empty() || name == ".." || name.find('/') != std::string_view::npos) return;
    const std::string nm(name);
    FsStat st;
    if (!stat_at(dirfd, nm.c_str(), st)) return;  // ошибка доступа и т.п. — индекс не трогаем
    if (!st.exists) {
        const uint32_t child = ix_.find_child_indexed(dir, name);
        if (child != kNone) {
            ix_.remove_subtree(child);
            ++stats.removed;
        }
        return;
    }
    add_or_update(dir, name, st, 0);
}

void Reconciler::add_or_update(uint32_t dir, std::string_view name, const FsStat& st, uint64_t d_ino, uint32_t child) {
    // Подсказка из таблицы могла устареть (запись переименована/перенесена в этой же сверке).
    if (child != kFind && child != kNone &&
        !(ix_.alive(child) && ix_.entries[child].parent == dir && ix_.name(child) == name))
        child = kFind;
    if (child == kFind) child = ix_.find_child_indexed(dir, name);

    if (st.a.dir && !(st.dev == dev_)) {
        if (st.mount_root) {  // точка монтирования другой ФС/подтома
            if (child != kNone && !(ix_.entries[child].flags & kMountpoint)) {
                ix_.remove_children(child);
                ix_.entries[child].flags |= kMountpoint;
            } else if (child == kNone) {
                add_mountpoint(dir, name, st.a, d_ino);
            }
        } else if (child != kNone) {  // вложенный подтом — это отдельный том
            ix_.remove_subtree(child);
            ++stats.removed;
        }
        return;
    }

    if (child != kNone) {
        Entry& e = ix_.entries[child];
        if (e.flags & kMountpoint) {  // ФС отмонтировали — содержимое снова видно
            if (e.ino && e.ino != st.a.ino) {  // под тем же именем уже другой каталог
                e.flags &= uint16_t(~kMountpoint);
                add_or_update(dir, name, st, d_ino, child);
            } else {
                unmounted(child);
            }
            return;
        }
        if (e.ino == st.a.ino && bool(e.flags & kDir) == st.a.dir) {
            set_attrs(child, st);
            ++stats.updated;
            return;
        }
        ix_.remove_subtree(child);
        ++stats.removed;
    }

    if (st.a.dir) {
        const uint32_t moved = ix_.dir_for_ino(st.a.ino);
        if (moved != kNone && moved != 0 && ix_.alive(moved) && !is_ancestor(moved, dir)) {
            ix_.move(moved, dir, name);  // переименование/перенос каталога: поддерево сохраняется
            set_attrs(moved, st);
            ++stats.moved;
            return;
        }
        fill_dir(add(dir, name, st));
    } else {
        add(dir, name, st);
    }
}

void Reconciler::fill_dir(uint32_t root) {
    std::vector<uint32_t> stack{root};
    while (!stack.empty() && !stopped()) {
        const uint32_t idx = stack.back();
        stack.pop_back();
        if (!ix_.alive(idx)) continue;
        const int fd = open_dir(idx);
        if (fd < 0) continue;
        ++stats.dirs_listed;
        // Обычно каталог новый и пустой; если в индексе уже есть дети — не добавлять их повторно.
        std::unordered_set<std::string> existing;
        for (uint32_t c = ix_.entries[idx].first_child; c != kNone; c = ix_.entries[c].next_sibling)
            existing.emplace(ix_.name(c));
        list_dir(fd, [&](const char* nm, uint64_t d_ino, unsigned char) {
            if (stopped()) return;
            FsStat st;
            if (!stat_at(fd, nm, st) || !st.exists) return;
            if (!existing.empty() && existing.count(nm)) return;
            if (st.a.dir && !(st.dev == dev_)) {
                if (st.mount_root) add_mountpoint(idx, nm, st.a, d_ino);
                return;
            }
            const uint32_t c = add(idx, nm, st);
            if (st.a.dir) stack.push_back(c);
        });
        close(fd);
    }
}

void Reconciler::rescan_dirs(const std::vector<uint32_t>& dirs) {
    struct Listing {
        uint32_t dir;
        std::unordered_set<std::string> names;
    };
    std::vector<Listing> listings;

    // Фаза 1: добавления, обновления, переносы.
    for (uint32_t d : dirs) {
        if (stopped()) return;
        if (!ix_.alive(d) || !ix_.is_dir(d) || (ix_.entries[d].flags & kMountpoint)) continue;
        const int fd = open_dir(d);
        if (fd < 0) continue;  // каталог исчез — его удалит сверка родителя
        ++stats.dirs_listed;
        update_self(d, fd);
        // Дети по имени — таблицей (поиск по списку для большого каталога был бы квадратичным).
        std::unordered_map<std::string, uint32_t> children;
        for (uint32_t c = ix_.entries[d].first_child; c != kNone; c = ix_.entries[c].next_sibling)
            children.emplace(ix_.name(c), c);
        Listing l{d, {}};
        const bool ok = list_dir(fd, [&](const char* nm, uint64_t d_ino, unsigned char) {
            if (stopped()) return;
            l.names.emplace(nm);
            FsStat st;
            if (!stat_at(fd, nm, st) || !st.exists) return;
            const auto it = children.find(nm);
            add_or_update(d, nm, st, d_ino, it == children.end() ? kNone : it->second);
        });
        close(fd);
        if (ok && !stopped()) listings.push_back(std::move(l));
    }
    // Фаза 2: удаления — за один проход по детям каждого каталога.
    for (const Listing& l : listings) {
        if (stopped()) return;
        if (!ix_.alive(l.dir)) continue;
        stats.removed += ix_.remove_children_if(l.dir, [&](uint32_t c) { return !l.names.count(std::string(ix_.name(c))); });
    }
}

void Reconciler::apply_changes(int volfd, const ChangeSet& cs) {
    std::vector<uint32_t> dirs;
    std::unordered_set<uint32_t> dir_set;
    for (const auto& in : cs.inodes) {
        if (!in.dir) continue;
        const uint32_t d = ix_.dir_for_ino(in.ino);
        if (d != kNone && dir_set.insert(d).second) dirs.push_back(d);
        // Неизвестный (новый) каталог появится при сверке родителя: его inode тоже изменился.
    }
    rescan_dirs(dirs);

    // Изменённые файлы в неизменённых каталогах (запись содержимого, атрибуты).
    for (const auto& in : cs.inodes) {
        if (stopped()) return;
        if (in.dir) continue;
        std::vector<std::pair<uint32_t, std::string>> targets;
        auto [b, e] = cs.refs.equal_range(in.ino);
        for (auto it = b; it != e; ++it) {
            const uint32_t p = ix_.dir_for_ino(it->second.parent);
            if (p != kNone) targets.emplace_back(p, it->second.name);
        }
        if (b == e && volfd >= 0) {
            for (const std::string& rel : ino_paths(volfd, in.ino)) {
                const std::string abs = (ix_.root_path == "/" ? "" : ix_.root_path) + "/" + rel;
                const size_t slash = abs.rfind('/');
                const uint32_t p = ix_.lookup(abs.substr(0, slash == 0 ? 1 : slash));
                if (p != kNone) targets.emplace_back(p, abs.substr(slash + 1));
            }
        }
        for (auto& [p, name] : targets) {
            if (dir_set.count(p) || !ix_.alive(p)) continue;  // уже сверено целиком
            const int fd = open_dir(p);
            if (fd < 0) continue;
            reconcile_name(p, fd, name);
            close(fd);
        }
    }
}

void Reconciler::set_mountpoint(uint32_t dir, bool on) {
    if (!ix_.alive(dir) || !ix_.is_dir(dir) || dir == 0) return;
    Entry& e = ix_.entries[dir];
    if (on) {
        if (!(e.flags & kMountpoint)) {
            ix_.remove_children(dir);
            ix_.entries[dir].flags |= kMountpoint;
        }
    } else if (e.flags & kMountpoint) {
        unmounted(dir);
    }
}

}  // namespace bx
