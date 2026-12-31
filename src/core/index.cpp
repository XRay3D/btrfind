#include "index.h"

#include "fold.h"

#include <algorithm>
#include <functional>

namespace bx {

// ---------------------------------------------------------------- Index

void Index::reset(std::string root, const Attrs& ra) {
    const uint64_t next_epoch = epoch + 1;
    *this = Index{};
    epoch = next_epoch;
    root_path = std::move(root);
    lroot_path = fold_case(root_path == "/" ? std::string() : root_path);
    Entry e{};
    e.ino = ra.ino;
    e.size = ra.size;
    e.mtime = ra.mtime;
    e.parent = e.first_child = e.next_sibling = e.prev_sibling = kNone;
    e.btime = ra.btime;
    e.flags = kDir;
    e.mode = uint16_t(ra.mode);
    e.uid = ra.uid;
    e.gid = ra.gid;
    entries.push_back(e);
    push_name("", 0, entries[0]);
    dir_by_ino[ra.ino] = 0;
    live = 1;
}

uint32_t Index::push_name(std::string_view name, uint32_t idx, Entry& e) {
    e.name_off = uint32_t(names.size());
    e.name_len = uint16_t(name.size());
    names.insert(names.end(), name.begin(), name.end());
    names.push_back('\0');

    thread_local std::string folded;
    folded.clear();
    fold_case_append(name, folded);
    e.lname_off = uint32_t(lnames.size());
    e.lname_len = uint16_t(folded.size());
    lnames.insert(lnames.end(), folded.begin(), folded.end());
    lnames.push_back('\0');
    lname_starts.push_back({e.lname_off, idx});
    return e.name_off;
}

namespace {
constexpr int kBigDir = 256;  // с такого числа детей поиск по имени идёт через таблицу
size_t name_hash(std::string_view s) { return std::hash<std::string_view>{}(s); }
}  // namespace

void Index::link(uint32_t idx, uint32_t parent) {
    Entry& e = entries[idx];
    const uint32_t first = entries[parent].first_child;
    e.parent = parent;
    e.prev_sibling = kNone;
    e.next_sibling = first;
    if (first != kNone) entries[first].prev_sibling = idx;
    entries[parent].first_child = idx;
    if (!big_.empty())
        if (auto it = big_.find(parent); it != big_.end()) it->second.emplace(name_hash(name(idx)), idx);
}

void Index::unlink(uint32_t idx) {
    Entry& e = entries[idx];
    const uint32_t p = e.parent;
    if (p == kNone) return;
    if (!big_.empty())
        if (auto it = big_.find(p); it != big_.end()) {
            auto [b, end] = it->second.equal_range(name_hash(name(idx)));
            for (; b != end; ++b)
                if (b->second == idx) {
                    it->second.erase(b);
                    break;
                }
        }
    if (e.prev_sibling != kNone)
        entries[e.prev_sibling].next_sibling = e.next_sibling;
    else
        entries[p].first_child = e.next_sibling;
    if (e.next_sibling != kNone) entries[e.next_sibling].prev_sibling = e.prev_sibling;
    e.parent = e.next_sibling = e.prev_sibling = kNone;
}

uint32_t Index::add(uint32_t parent, std::string_view name, const Attrs& a) {
    const uint32_t idx = uint32_t(entries.size());
    Entry e{};
    e.ino = a.ino;
    e.size = a.size;
    e.mtime = a.mtime;
    e.parent = e.first_child = e.next_sibling = e.prev_sibling = kNone;
    e.btime = a.btime;
    e.flags = a.dir ? kDir : 0;
    e.mode = uint16_t(a.mode);
    e.uid = a.uid;
    e.gid = a.gid;
    if (a.dir && a.ino) dir_by_ino[a.ino] = idx;  // 0 — inode точки монтирования ещё неизвестен
    entries.push_back(e);
    push_name(name, idx, entries.back());
    if (parent != kNone) link(idx, parent);
    ++live;
    ++version;
    return idx;
}

void Index::kill_subtree(uint32_t idx) {
    std::vector<uint32_t> stack{idx};
    while (!stack.empty()) {
        const uint32_t n = stack.back();
        stack.pop_back();
        Entry& e = entries[n];
        if (e.flags & kDeleted) continue;
        e.flags |= kDeleted;
        --live;
        dead_bytes += e.name_len + e.lname_len + 2u;
        if (e.flags & kDir) {
            auto it = dir_by_ino.find(e.ino);
            if (it != dir_by_ino.end() && it->second == n) {
                dir_by_ino.erase(it);
                dir_acl.erase(e.ino);
            }
            big_.erase(n);
        }
        for (uint32_t c = e.first_child; c != kNone; c = entries[c].next_sibling) stack.push_back(c);
    }
}

void Index::remove_subtree(uint32_t idx) {
    if (idx == 0 || !alive(idx)) return;
    unlink(idx);
    kill_subtree(idx);
    ++version;
}

void Index::remove_children(uint32_t dir) {
    for (uint32_t c = entries[dir].first_child; c != kNone;) {
        const uint32_t next = entries[c].next_sibling;
        kill_subtree(c);
        c = next;
    }
    entries[dir].first_child = kNone;
    big_.erase(dir);
    ++version;
}

void Index::move(uint32_t idx, uint32_t new_parent, std::string_view new_name) {
    if (idx == 0 || !alive(idx)) return;
    unlink(idx);
    if (name(idx) != new_name) {
        dead_bytes += entries[idx].name_len + entries[idx].lname_len + 2u;
        push_name(new_name, idx, entries[idx]);
    }
    link(idx, new_parent);
    ++version;
}

void Index::set_attrs(uint32_t idx, const Attrs& a) {
    Entry& e = entries[idx];
    const bool changed = e.size != a.size || e.mtime != a.mtime || e.btime != a.btime || e.mode != uint16_t(a.mode) ||
                         e.uid != a.uid || e.gid != a.gid;
    e.size = a.size;
    e.mtime = a.mtime;
    e.btime = a.btime;
    e.mode = uint16_t(a.mode);
    e.uid = a.uid;
    e.gid = a.gid;
    if (changed) ++version;
}

void Index::set_ino(uint32_t dir, uint64_t ino) {
    Entry& e = entries[dir];
    if (e.ino == ino || !ino) return;
    if (auto it = dir_by_ino.find(e.ino); it != dir_by_ino.end() && it->second == dir) dir_by_ino.erase(it);
    e.ino = ino;
    dir_by_ino[ino] = dir;
    ++version;
}

void Index::set_acl(uint64_t ino, std::string_view acl) {
    const uint32_t d = dir_for_ino(ino);
    if (d == kNone) return;
    Entry& e = entries[d];
    if (acl.empty()) {
        if (!(e.flags & kAcl)) return;
        e.flags &= uint16_t(~kAcl);
        dir_acl.erase(ino);
    } else {
        std::string& cur = dir_acl[ino];
        if ((e.flags & kAcl) && cur == acl) return;
        e.flags |= kAcl;
        cur = acl;
    }
    ++version;
}

uint32_t Index::find_child(uint32_t parent, std::string_view nm) const {
    if (parent >= entries.size()) return kNone;
    for (uint32_t c = entries[parent].first_child; c != kNone; c = entries[c].next_sibling)
        if (name(c) == nm) return c;
    return kNone;
}

uint32_t Index::find_child_indexed(uint32_t parent, std::string_view nm) {
    if (parent >= entries.size()) return kNone;
    auto it = big_.find(parent);
    if (it == big_.end()) {
        int steps = 0;
        uint32_t c = entries[parent].first_child;
        for (; c != kNone && steps < kBigDir; c = entries[c].next_sibling, ++steps)
            if (name(c) == nm) return c;
        if (c == kNone) return kNone;
        it = big_.emplace(parent, NameTable{}).first;
        for (c = entries[parent].first_child; c != kNone; c = entries[c].next_sibling)
            it->second.emplace(name_hash(name(c)), c);
    }
    auto [b, e] = it->second.equal_range(name_hash(nm));
    for (; b != e; ++b)
        if (name(b->second) == nm) return b->second;
    return kNone;
}

uint32_t Index::dir_for_ino(uint64_t ino) const {
    auto it = dir_by_ino.find(ino);
    return it == dir_by_ino.end() ? kNone : it->second;
}

uint32_t Index::lookup(std::string_view p) const {
    if (entries.empty()) return kNone;  // том ещё не проиндексирован
    std::string_view rest;
    if (root_path == "/") {
        if (p.empty() || p[0] != '/') return kNone;
        rest = p.substr(1);
    } else {
        if (p.substr(0, root_path.size()) != root_path) return kNone;
        rest = p.substr(root_path.size());
        if (!rest.empty() && rest[0] != '/') return kNone;
        if (!rest.empty()) rest.remove_prefix(1);
    }
    uint32_t cur = 0;
    while (!rest.empty()) {
        const size_t slash = rest.find('/');
        const std::string_view comp = rest.substr(0, slash);
        rest = slash == std::string_view::npos ? std::string_view() : rest.substr(slash + 1);
        if (comp.empty()) continue;
        cur = find_child(cur, comp);
        if (cur == kNone) return kNone;
    }
    return cur;
}

bool Index::chain_of(uint32_t i, uint32_t* chain, int& n) const {
    n = 0;
    for (uint32_t c = i; c != 0 && c != kNone; c = entries[c].parent) {
        if (n == kMaxDepth) return false;
        chain[n++] = c;
    }
    return true;
}

std::string Index::path(uint32_t i) const {
    if (i == 0) return root_path;
    uint32_t chain[kMaxDepth];
    int n = 0;
    if (!chain_of(i, chain, n)) return {};
    std::string p = root_path == "/" ? std::string() : root_path;
    for (int k = n - 1; k >= 0; --k) {
        p += '/';
        p += name(chain[k]);
    }
    return p;
}

std::string Index::dir_path(uint32_t i) const {
    const uint32_t p = entries[i].parent;
    return p == kNone ? root_path : path(p);
}

void Index::append_lpath(uint32_t i, std::string& out) const {
    uint32_t chain[kMaxDepth];
    int n = 0;
    if (!chain_of(i, chain, n)) return;
    out += lroot_path;
    for (int k = n - 1; k >= 0; --k) {
        out += '/';
        out += lname(chain[k]);
    }
}

bool Index::needs_compaction() const {
    const uint64_t dead_entries = entries.size() - live;
    return (dead_bytes > (1u << 20) && dead_bytes * 4 > names.size() + lnames.size()) ||
           (dead_entries > 10000 && dead_entries * 4 > entries.size());
}

void Index::compact() {
    std::vector<uint32_t> remap(entries.size(), kNone);
    uint32_t n = 0;
    for (uint32_t i = 0; i < entries.size(); ++i)
        if (!(entries[i].flags & kDeleted)) remap[i] = n++;

    Index nx;
    nx.root_path = root_path;
    nx.lroot_path = lroot_path;
    nx.epoch = epoch + 1;
    nx.version = version + 1;
    nx.entries.reserve(n);
    nx.names.reserve(names.size() - dead_bytes / 2);
    nx.lnames.reserve(lnames.size() - dead_bytes / 2);
    nx.lname_starts.reserve(n);
    nx.dir_by_ino.reserve(dir_by_ino.size());
    auto rm = [&](uint32_t v) { return v == kNone ? kNone : remap[v]; };

    for (uint32_t i = 0; i < entries.size(); ++i) {
        const Entry& o = entries[i];
        if (o.flags & kDeleted) continue;
        const uint32_t ni = uint32_t(nx.entries.size());
        Entry e = o;
        e.parent = rm(o.parent);
        e.first_child = rm(o.first_child);
        e.next_sibling = rm(o.next_sibling);
        e.prev_sibling = rm(o.prev_sibling);
        if ((o.flags & kDir) && o.ino) nx.dir_by_ino[o.ino] = ni;
        nx.entries.push_back(e);
        Entry& ne = nx.entries.back();
        ne.name_off = uint32_t(nx.names.size());
        nx.names.insert(nx.names.end(), names.begin() + o.name_off, names.begin() + o.name_off + o.name_len + 1);
        ne.lname_off = uint32_t(nx.lnames.size());
        nx.lnames.insert(nx.lnames.end(), lnames.begin() + o.lname_off,
                         lnames.begin() + o.lname_off + o.lname_len + 1);
        nx.lname_starts.push_back({ne.lname_off, ni});
    }
    nx.live = n;
    nx.dir_acl = std::move(dir_acl);
    *this = std::move(nx);
}

size_t Index::memory_bytes() const {
    return entries.capacity() * sizeof(Entry) + names.capacity() + lnames.capacity() +
           lname_starts.capacity() * sizeof(NameStart) +
           dir_by_ino.bucket_count() * sizeof(void*) + dir_by_ino.size() * 32;
}

size_t Index::dir_count() const {
    size_t n = 0;
    for (const Entry& e : entries)
        if ((e.flags & (kDir | kDeleted)) == kDir) ++n;
    return n;
}

// ---------------------------------------------------------------- IndexBuilder

void IndexBuilder::add(uint64_t parent_ino, std::string_view name, const Attrs& a) {
    const uint16_t len = uint16_t(std::min<size_t>(name.size(), UINT16_MAX));
    recs_.push_back(Rec{parent_ino, a, uint32_t(names_.size()), len});
    names_.insert(names_.end(), name.begin(), name.begin() + len);
}

void IndexBuilder::append(IndexBuilder&& o) {
    const uint32_t base = uint32_t(names_.size());
    names_.insert(names_.end(), o.names_.begin(), o.names_.end());
    // Без точного reserve: он отменил бы рост вдвое, и каждая часть скана копировала бы всё собранное.
    for (Rec r : o.recs_) {
        r.name_off += base;
        recs_.push_back(r);
    }
    for (auto& a : o.acls_) acls_.push_back(std::move(a));
    o.recs_ = {};
    o.names_ = {};
    o.acls_ = {};
}

size_t IndexBuilder::finish(Index& ix, std::string root_path, const Attrs& ra) {
    ix.reset(std::move(root_path), ra);
    ix.entries.reserve(recs_.size() + 1);
    ix.lname_starts.reserve(recs_.size() + 1);
    ix.names.reserve(names_.size() + recs_.size() + 1);
    ix.lnames.reserve(names_.size() + recs_.size() + 1);
    ix.dir_by_ino.reserve(recs_.size() / 6 + 16);

    // 1) записи без связей
    for (const Rec& r : recs_)
        ix.add(kNone, std::string_view(names_.data() + r.name_off, r.name_len), r.a);

    // 2) связи по номеру inode родителя
    size_t orphans = 0;
    for (size_t k = 0; k < recs_.size(); ++k) {
        const uint32_t idx = uint32_t(k + 1);
        const uint32_t p = ix.dir_for_ino(recs_[k].parent_ino);
        if (p != kNone && p != idx)
            ix.link(idx, p);
        else
            ++orphans;
    }
    // 3) всё недостижимое от корня — удалить
    if (orphans) {
        std::vector<char> seen(ix.entries.size(), 0);
        std::vector<uint32_t> stack{0};
        while (!stack.empty()) {
            const uint32_t n = stack.back();
            stack.pop_back();
            seen[n] = 1;
            for (uint32_t c = ix.entries[n].first_child; c != kNone; c = ix.entries[c].next_sibling)
                stack.push_back(c);
        }
        for (uint32_t i = 0; i < ix.entries.size(); ++i)
            if (!seen[i] && !(ix.entries[i].flags & kDeleted)) {
                ix.entries[i].parent = kNone;
                ix.kill_subtree(i);
            }
    }
    for (const auto& [ino, acl] : acls_) ix.set_acl(ino, acl);
    recs_ = {};
    names_ = {};
    acls_ = {};
    return orphans;
}

}  // namespace bx
