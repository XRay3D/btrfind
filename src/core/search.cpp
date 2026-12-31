#include "search.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <grp.h>
#include <pwd.h>
#include <memory>
#include <parallel/algorithm>
#include <string>
#include <unordered_map>

#ifdef _OPENMP
#include <omp.h>
#endif

namespace bx {

int search_threads() {
#ifdef _OPENMP
    return omp_get_max_threads();
#else
    return 1;
#endif
}

namespace {

// Ленивая проверка видимости записи пользователю: r+x у родителя и x у всех предков.
class Visibility {
public:
    Visibility(const Index& ix, const Access& acc)
        : ix_(ix), acc_(acc), trav_(ix.entries.size()), read_(ix.entries.size()) {}

    bool visible(uint32_t i) {
        const uint32_t p = ix_.entries[i].parent;
        return p != kNone && readable(p) && traversable(p);
    }

private:
    enum : uint8_t { Unknown, Yes, No };

    bool readable(uint32_t d) {
        uint8_t s = read_[d].load(std::memory_order_relaxed);
        if (s == Unknown) {
            s = acc_.allowed(ix_, d, 4) ? Yes : No;
            read_[d].store(s, std::memory_order_relaxed);
        }
        return s == Yes;
    }
    // Циклом, а не рекурсией: вложенность каталогов ничем не ограничена, и стека не хватило бы.
    bool traversable(uint32_t d) {
        uint8_t r = Yes;
        uint32_t top = d;
        for (; top != kNone; top = ix_.entries[top].parent) {
            const uint8_t s = trav_[top].load(std::memory_order_relaxed);
            if (s != Unknown) {
                r = s;
                break;
            }
            if (!acc_.allowed(ix_, top, 1)) {
                r = No;
                trav_[top].store(No, std::memory_order_relaxed);
                break;
            }
        }
        for (uint32_t c = d; c != top; c = ix_.entries[c].parent) trav_[c].store(r, std::memory_order_relaxed);
        return r == Yes;
    }

    const Index& ix_;
    const Access& acc_;
    std::vector<std::atomic<uint8_t>> trav_, read_;
};

class Evaluator {
public:
    Evaluator(const Query& q, const Index& ix) : q_(q), ix_(ix) {}

    uint64_t too_complex = 0;  // имён, на которых регулярное выражение превысило лимит

    bool all(uint32_t i) {
        for (const auto& group : q_.groups) {
            bool any = false;
            for (const Term& t : group)
                if (term(t, i)) {
                    any = true;
                    break;
                }
            if (!any) return false;
        }
        return true;
    }

private:
    std::string_view path(uint32_t i) {
        if (path_for_ != i) {
            path_ = ix_.path(i);
            path_for_ = i;
        }
        return path_;
    }
    std::string_view lpath(uint32_t i) {
        if (lpath_for_ != i) {
            lpath_.clear();
            ix_.append_lpath(i, lpath_);
            lpath_for_ = i;
        }
        return lpath_;
    }
    std::string_view hay(const Term& t, uint32_t i) {
        if (t.path) return t.case_sensitive ? path(i) : lpath(i);
        return t.case_sensitive ? ix_.name(i) : ix_.lname(i);
    }

    bool term(const Term& t, uint32_t i) {
        const Entry& e = ix_.entries[i];
        const bool dir = e.flags & kDir;
        bool r = false;
        switch (t.kind) {
            case Term::Substr: {
                const std::string_view h = hay(t, i);
                r = t.text.empty() || memmem(h.data(), h.size(), t.text.data(), t.text.size()) != nullptr;
                break;
            }
            case Term::Glob:
                r = glob_match(t.text, hay(t, i));
                break;
            case Term::Regex:
                if (t.re) {
                    const auto m = t.re->match(t.path ? path(i) : ix_.name(i));
                    if (m == Regex::Result::TooComplex) {  // неизвестно — не показывать и при отрицании
                        ++too_complex;
                        return false;
                    }
                    r = m == Regex::Result::Yes;
                }
                break;
            case Term::Ext:
                if (!dir) {
                    const std::string_view ln = ix_.lname(i);
                    const size_t dot = ln.rfind('.');
                    if (dot != std::string_view::npos && dot + 1 < ln.size()) {
                        const std::string_view ext = ln.substr(dot + 1);
                        for (const auto& x : t.exts)
                            if (x == ext) {
                                r = true;
                                break;
                            }
                    }
                }
                break;
            case Term::Size:
                r = !dir && e.size >= t.min && e.size <= t.max;
                break;
            case Term::Date:
                r = e.mtime >= t.tmin && e.mtime <= t.tmax;
                break;
            case Term::Created:
                r = e.btime != 0 && e.btime >= t.tmin && e.btime <= t.tmax;
                break;
            case Term::Uid:
                r = e.uid == t.min;
                break;
            case Term::Gid:
                r = e.gid == t.min;
                break;
            case Term::IsFile:
                r = !dir;
                break;
            case Term::IsDir:
                r = dir;
                break;
        }
        return t.negate ? !r : r;
    }

    const Query& q_;
    const Index& ix_;
    std::string path_, lpath_;
    uint32_t path_for_ = kNone, lpath_for_ = kNone;
};

// Самое длинное простое слово (подстрока в имени, не НЕ, не ИЛИ) — по нему идёт memmem по пулу.
const Term* pick_driver(const Query& q) {
    const Term* best = nullptr;
    if (q.no_pool_scan) return nullptr;
    for (const auto& g : q.groups) {
        if (g.size() != 1) continue;
        const Term& t = g[0];
        if (t.kind != Term::Substr || t.negate || t.path || t.ftext.empty()) continue;
        if (!best || t.ftext.size() > best->ftext.size()) best = &t;
    }
    return best;
}

struct Stopper {  // отмена и общий лимит времени
    const std::atomic<bool>* cancel;
    std::chrono::steady_clock::time_point deadline;
    bool limited;
    std::atomic<bool> timed_out{false};

    bool operator()() {
        if ((cancel && cancel->load(std::memory_order_relaxed)) || timed_out.load(std::memory_order_relaxed)) return true;
        if (!limited || std::chrono::steady_clock::now() < deadline) return false;
        timed_out = true;
        return true;
    }
};

void add_totals(Totals& t, const Entry& e) {
    if (e.flags & kDir) {
        ++t.dirs;
    } else {
        ++t.files;
        t.bytes += e.size;
    }
}

void search_volume(const Query& q, const SearchVolume& sv, const Access* access, Stopper& stop, const Term* driver,
                   std::vector<Ref>& out, SearchStats& stats) {
    const Index& ix = *sv.ix;
    std::unique_ptr<Visibility> vis;
    if (access && access->uid != 0) vis = std::make_unique<Visibility>(ix, *access);

    // Всё, что меняется в цикле, — локально в части: соседние ячейки общих массивов делили бы строку кэша.
    struct Part {
        std::vector<Ref> refs;
        Totals totals;
        uint64_t candidates = 0, too_complex = 0;
    };
    const int nchunks = std::max(1, search_threads() * 8);
    std::vector<Part> parts(nchunks);
    const uint32_t poll_mask = q.has_regex ? 63 : 4095;

    auto accept = [&](Evaluator& ev, uint32_t idx, Part& p) {
        ++p.candidates;
        // Видимость — первой: иначе по времени ответа можно угадывать имена в закрытых каталогах.
        if ((vis && !vis->visible(idx)) || !ev.all(idx)) return;
        p.refs.push_back(make_ref(sv.vol, idx));
        add_totals(p.totals, ix.entries[idx]);
    };

    if (driver) {
        const auto& starts = ix.lname_starts;
        const size_t n = starts.size();
        const char* base = ix.lnames.data();
        const std::string& pat = driver->ftext;
#pragma omp parallel for schedule(dynamic, 1)
        for (int c = 0; c < nchunks; ++c) {
            const size_t a = n * c / nchunks, b = n * (c + 1) / nchunks;
            if (a >= b || stop()) continue;
            Evaluator ev(q, ix);
            Part p;
            uint32_t tick = 0;
            const char* s = base + starts[a].off;
            const char* end = b < n ? base + starts[b].off : base + ix.lnames.size();
            while (s < end) {
                const char* hit = static_cast<const char*>(memmem(s, size_t(end - s), pat.data(), pat.size()));
                if (!hit) break;
                const uint32_t off = uint32_t(hit - base);
                const auto it = std::upper_bound(starts.begin() + a, starts.begin() + b, off,
                                                 [](uint32_t v, const NameStart& ns) { return v < ns.off; });
                const size_t k = size_t(it - starts.begin()) - 1;
                const NameStart ns = starts[k];
                const Entry& e = ix.entries[ns.idx];
                if (ns.idx != 0 && e.lname_off == ns.off && !(e.flags & kDeleted)) accept(ev, ns.idx, p);
                s = base + (k + 1 < n ? starts[k + 1].off : ix.lnames.size());
                if ((++tick & poll_mask) == 0 && stop()) break;
            }
            p.too_complex = ev.too_complex;
            parts[c] = std::move(p);
        }
    } else {
        const size_t n = ix.entries.size();
#pragma omp parallel for schedule(dynamic, 1)
        for (int c = 0; c < nchunks; ++c) {
            if (stop()) continue;
            const size_t a = std::max<size_t>(1, n * c / nchunks), b = n * (c + 1) / nchunks;
            Evaluator ev(q, ix);
            Part p;
            uint32_t tick = 0;
            for (size_t i = a; i < b; ++i) {
                if ((++tick & poll_mask) == 0 && stop()) break;
                if (!(ix.entries[i].flags & kDeleted)) accept(ev, uint32_t(i), p);
            }
            p.too_complex = ev.too_complex;
            parts[c] = std::move(p);
        }
    }
    size_t total = out.size();
    for (const Part& p : parts) total += p.refs.size();
    out.reserve(total);
    for (const Part& p : parts) {
        out.insert(out.end(), p.refs.begin(), p.refs.end());
        stats.totals += p.totals;
        stats.candidates += p.candidates;
        stats.too_complex += p.too_complex;
    }
}

}  // namespace

std::vector<Ref> run_search(const Query& q, const std::vector<SearchVolume>& vols, const Access* access,
                            const std::atomic<bool>* cancel, SearchStats* stats, double max_sec) {
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<Ref> out;
    SearchStats st;
    Stopper stop{cancel, t0 + std::chrono::milliseconds(int64_t(max_sec * 1000)), max_sec > 0};
    const Term* driver = q.ok() ? pick_driver(q) : nullptr;
    if (q.ok())
        for (const auto& sv : vols) {
            if (stop()) break;
            search_volume(q, sv, access, stop, driver, out, st);
        }
    st.timed_out = stop.timed_out;
    st.used_pool_scan = driver != nullptr;
    st.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (stats) *stats = st;
    return out;
}

Totals sum_results(const std::vector<Ref>& refs, const std::vector<const Index*>& by_vol, const Ranges& ranges,
                   const Access* access) {
    Totals t;
    std::vector<std::unique_ptr<Visibility>> vis(by_vol.size());
    if (access && access->uid != 0)
        for (size_t v = 0; v < by_vol.size(); ++v)
            if (by_vol[v]) vis[v] = std::make_unique<Visibility>(*by_vol[v], *access);
    for (const auto& [from, to] : ranges)
        for (size_t k = from; k < std::min(to, refs.size()); ++k) {
            const uint32_t v = ref_vol(refs[k]), i = ref_idx(refs[k]);
            const Index* ix = v < by_vol.size() ? by_vol[v] : nullptr;
            if (!ix || !ix->alive(i) || (vis[v] && !vis[v]->visible(i))) continue;
            add_totals(t, ix->entries[i]);
        }
    return t;
}

SortKey sort_key_from(std::string_view s) {
    if (s == "path") return SortKey::Path;
    if (s == "size") return SortKey::Size;
    if (s == "mtime") return SortKey::Mtime;
    if (s == "btime") return SortKey::Btime;
    if (s == "ext" || s == "type") return SortKey::Ext;
    if (s == "owner") return SortKey::Owner;
    if (s == "group") return SortKey::Group;
    if (s == "mode") return SortKey::Mode;
    return SortKey::Name;
}

std::string_view extension_of(std::string_view ln, bool dir) {
    if (dir) return {};
    const size_t dot = ln.rfind('.');
    return (dot == std::string_view::npos || dot == 0 || dot + 1 == ln.size()) ? std::string_view() : ln.substr(dot + 1);
}

namespace {
std::string user_name(uint32_t uid) {
    passwd pw{}, *res = nullptr;
    char buf[4096];
    return getpwuid_r(uid, &pw, buf, sizeof buf, &res) == 0 && res ? std::string(pw.pw_name) : std::to_string(uid);
}
std::string group_name(uint32_t gid) {
    group gr{}, *res = nullptr;
    char buf[4096];
    return getgrgid_r(gid, &gr, buf, sizeof buf, &res) == 0 && res ? std::string(gr.gr_name) : std::to_string(gid);
}
}  // namespace

namespace {
// Первые 8 байт как число: сравнение чисел совпадает с побайтовым сравнением строк.
inline uint64_t prefix8(std::string_view s, size_t at = 0) {
    unsigned char b[8] = {};
    if (at < s.size()) memcpy(b, s.data() + at, std::min<size_t>(8, s.size() - at));
    uint64_t v;
    memcpy(&v, b, 8);
    return __builtin_bswap64(v);
}
struct SortItem {
    uint64_t k1, k2;
    Ref r;
};
}  // namespace

void sort_results(std::vector<Ref>& refs, const std::vector<SearchVolume>& vols, SortKey key, bool desc) {
    uint32_t maxv = 0;
    for (const auto& v : vols) maxv = std::max(maxv, v.vol);
    std::vector<const Index*> ixs(maxv + 1, nullptr);
    for (const auto& v : vols) ixs[v.vol] = v.ix;
    auto E = [&](Ref r) -> const Entry& { return ixs[ref_vol(r)]->entries[ref_idx(r)]; };
    auto LN = [&](Ref r) { return ixs[ref_vol(r)]->lname(ref_idx(r)); };
    const int64_t n = int64_t(refs.size());

    // Ранги: каталогов (сортировка по пути), расширений, владельцев.
    std::vector<std::vector<uint32_t>> dir_rank;
    std::unordered_map<std::string_view, uint32_t> ext_rank;
    std::unordered_map<uint32_t, uint32_t> id_rank;
    const bool owner = key == SortKey::Owner;
    if (key == SortKey::Path) {
        dir_rank.resize(maxv + 1);
        std::vector<Ref> dirs;
        for (const auto& v : vols) dir_rank[v.vol].assign(v.ix->entries.size(), 0);
        for (Ref r : refs) {
            uint32_t& k = dir_rank[ref_vol(r)][E(r).parent];
            if (!k) {
                k = 1;
                dirs.push_back(make_ref(ref_vol(r), E(r).parent));
            }
        }
        std::vector<std::pair<std::string, Ref>> paths(dirs.size());
#pragma omp parallel for schedule(static)
        for (int64_t i = 0; i < int64_t(dirs.size()); ++i) {
            ixs[ref_vol(dirs[i])]->append_lpath(ref_idx(dirs[i]), paths[i].first);
            paths[i].second = dirs[i];
        }
        __gnu_parallel::sort(paths.begin(), paths.end());
        for (size_t i = 0; i < paths.size(); ++i)
            dir_rank[ref_vol(paths[i].second)][ref_idx(paths[i].second)] = uint32_t(i);
    } else if (key == SortKey::Ext) {
#pragma omp parallel
        {
            std::unordered_map<std::string_view, uint32_t> mine;
#pragma omp for schedule(static) nowait
            for (int64_t i = 0; i < n; ++i) mine.emplace(extension_of(LN(refs[i]), E(refs[i]).flags & kDir), 0);
#pragma omp critical
            ext_rank.merge(mine);
        }
        std::vector<std::string_view> v;
        for (const auto& [e, k] : ext_rank) v.push_back(e);
        std::sort(v.begin(), v.end());
        for (size_t i = 0; i < v.size(); ++i) ext_rank[v[i]] = uint32_t(i) + 1;  // 0 — папки
    } else if (owner || key == SortKey::Group) {
        uint32_t last = 0;
        bool have = false;
        for (Ref r : refs) {
            const uint32_t id = owner ? E(r).uid : E(r).gid;
            if (have && id == last) continue;
            id_rank.emplace(id, 0);
            last = id;
            have = true;
        }
        std::vector<std::pair<std::string, uint32_t>> v;
        for (const auto& [id, k] : id_rank) v.emplace_back(owner ? user_name(id) : group_name(id), id);
        std::sort(v.begin(), v.end());
        for (size_t i = 0; i < v.size(); ++i) id_rank[v[i].second] = uint32_t(i);
    }

    // Ключи лежат рядом со ссылкой: большинство сравнений обходится без чтения индекса.
    const bool by_name = key == SortKey::Name;
    std::vector<SortItem> items(static_cast<size_t>(n));
#pragma omp parallel for schedule(static)
    for (int64_t i = 0; i < n; ++i) {
        const Ref r = refs[i];
        const Entry& e = E(r);
        const std::string_view ln = LN(r);
        uint64_t k = 0;
        switch (key) {
            case SortKey::Name: k = prefix8(ln); break;
            case SortKey::Size: k = (e.flags & kDir) ? 0 : e.size; break;
            case SortKey::Mtime: k = uint64_t(e.mtime) ^ (1ull << 63); break;
            case SortKey::Btime: k = uint64_t(e.btime) ^ (1ull << 63); break;
            case SortKey::Mode: k = e.mode & 07777; break;
            case SortKey::Ext: k = (e.flags & kDir) ? 0 : ext_rank.find(extension_of(ln, false))->second; break;
            case SortKey::Owner: k = id_rank.find(e.uid)->second; break;
            case SortKey::Group: k = id_rank.find(e.gid)->second; break;
            case SortKey::Path: k = dir_rank[ref_vol(r)][e.parent]; break;
        }
        items[i] = {k, prefix8(ln, by_name ? 8 : 0), r};
    }
    const size_t skip = by_name ? 16 : 8;  // столько байт имени уже сравнено ключами
    __gnu_parallel::sort(items.begin(), items.end(), [&](const SortItem& a, const SortItem& b) {
        if (a.k1 != b.k1) return a.k1 < b.k1;
        if (a.k2 != b.k2) return a.k2 < b.k2;
        const std::string_view x = LN(a.r), y = LN(b.r);
        const int c = x.substr(std::min(skip, x.size())).compare(y.substr(std::min(skip, y.size())));
        return c != 0 ? c < 0 : a.r < b.r;
    });
#pragma omp parallel for schedule(static)
    for (int64_t i = 0; i < n; ++i) refs[desc ? n - 1 - i : i] = items[i].r;
}

}  // namespace bx
