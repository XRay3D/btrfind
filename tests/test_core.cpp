// Юнит-тесты ядра: свёртка регистра, glob/regex, разбор запросов, индекс, сверка, поиск, хранилище.
#include "fold.h"
#include "fsutil.h"
#include "index.h"
#include "matcher.h"
#include "query.h"
#include "reconcile.h"
#include "search.h"
#include "storage.h"
#include "walk_scan.h"

#include <QTemporaryDir>
#include <QtTest>

#include <fcntl.h>
#include <grp.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <tuple>

using namespace bx;

namespace {

void touch(const std::string& p, size_t size = 0) {
    std::ofstream f(p);
    f << std::string(size, 'x');
}

std::set<std::string> paths_of(const Index& ix) {
    std::set<std::string> s;
    for (uint32_t i = 1; i < ix.entries.size(); ++i)
        if (ix.alive(i)) s.insert(ix.path(i));
    return s;
}

std::set<std::string> names_found(const Index& ix, const std::string& q, QueryOptions o = {}) {
    const Query qq = parse_query(q, o);
    std::set<std::string> s;
    for (Ref r : run_search(qq, {{&ix, 0}}, nullptr, nullptr, nullptr)) s.insert(std::string(ix.name(ref_idx(r))));
    return s;
}

Attrs file_attrs(uint64_t ino, uint64_t size = 0) {
    Attrs a;
    a.ino = ino;
    a.size = size;
    a.mode = 0100644;
    return a;
}
Attrs dir_attrs(uint64_t ino, uint32_t mode = 040755, uint32_t uid = 0) {
    Attrs a;
    a.ino = ino;
    a.dir = true;
    a.mode = mode;
    a.uid = uid;
    return a;
}

DevId dev_of(const std::string& p) {
    FsStat st;
    stat_at(AT_FDCWD, p.c_str(), st);
    return st.dev;
}

}  // namespace

class TestCore : public QObject {
    Q_OBJECT
private slots:
    void fold() {
        QCOMPARE(fold_case("ReadMe.TXT"), std::string("readme.txt"));
        QCOMPARE(fold_case("Отчёт ДЛЯ Пети.PDF"), std::string("отчёт для пети.pdf"));
        QVERIFY(is_ascii("abc"));
        QVERIFY(!is_ascii("абв"));
    }

    void glob() {
        QVERIFY(glob_match("*.pdf", "report.pdf"));
        QVERIFY(!glob_match("*.pdf", "report.pdf.bak"));
        QVERIFY(glob_match("rep?rt.*", "report.txt"));
        QVERIFY(glob_match("*", ""));
        QVERIFY(glob_match("а?в", "абв"));  // ? = один символ UTF-8
        QVERIFY(glob_match("*a*b*c*", "xxaxxbxxcxx"));
        QVERIFY(!glob_match("*a*b*c", "xxaxxbxxcxx"));
    }

    void regex() {
        std::string err;
        auto re = Regex::compile("^cmake.*\\.txt$", false, err);
        QVERIFY2(re, err.c_str());
        using R = Regex::Result;
        QVERIFY(re->match("CMakeLists.txt") == R::Yes);
        QVERIFY(re->match("CMakeLists.txt.bak") == R::No);
        auto ru = Regex::compile("отчёт", false, err);
        QVERIFY(ru->match("ОТЧЁТ.pdf") == R::Yes);
        auto cs = Regex::compile("ABC", true, err);
        QVERIFY(cs->match("abc") == R::No);
        QVERIFY(!Regex::compile("(", false, err));
        QVERIFY(!err.empty());
    }

    void sizes_and_dates() {
        uint64_t mn, mx;
        QVERIFY(parse_size_filter(">10mb", mn, mx));
        QCOMPARE(mn, 10ull * 1024 * 1024 + 1);
        QVERIFY(parse_size_filter("1kb..5kb", mn, mx));
        QCOMPARE(mn, 1024ull);
        QCOMPARE(mx, 5120ull);
        QVERIFY(parse_size_filter("empty", mn, mx));
        QCOMPARE(mx, 0ull);
        QVERIFY(!parse_size_filter("abc", mn, mx));

        int64_t a, b;
        const time_t now = time(nullptr);
        QVERIFY(parse_date_filter("today", now, a, b));
        QVERIFY(a <= now && b == INT64_MAX);
        QVERIFY(parse_date_filter("2026-01-01", now, a, b));
        QCOMPARE(b - a, int64_t(24 * 3600 - 1));
        QVERIFY(parse_date_filter("2026-01-01..2026-01-31", now, a, b));
        QVERIFY(!parse_date_filter("вчера", now, a, b));
    }

    void query_parse() {
        Query q = parse_query("foo bar", {});
        QCOMPARE(int(q.groups.size()), 2);
        q = parse_query("foo | bar baz", {});
        QCOMPARE(int(q.groups.size()), 2);
        QCOMPARE(int(q.groups[0].size()), 2);
        q = parse_query("\"a b\" !c *.pdf src/main", {});
        QCOMPARE(int(q.groups.size()), 4);
        QCOMPARE(q.groups[0][0].text, std::string("a b"));
        QVERIFY(q.groups[1][0].negate);
        QCOMPARE(int(q.groups[2][0].kind), int(Term::Glob));
        QVERIFY(q.groups[3][0].path);
        q = parse_query("ext:pdf;.DOCX size:>1mb dm:today file: folder:", {});
        QVERIFY(q.ok());
        QCOMPARE(q.groups[0][0].exts, (std::vector<std::string>{"pdf", "docx"}));
        q = parse_query("size:huh", {});
        QVERIFY(!q.ok());
        q = parse_query("regex:([", {});
        QVERIFY(!q.ok());
        QueryOptions ro;
        ro.regex = true;
        q = parse_query("^a.*b$", ro);
        QVERIFY(q.ok());
        QCOMPARE(int(q.groups[0][0].kind), int(Term::Regex));
        QVERIFY(parse_query("   ", {}).match_all());
    }

    void index_ops() {
        Index ix;
        ix.reset("/vol", dir_attrs(256));
        const uint32_t a = ix.add(0, "Docs", dir_attrs(300));
        const uint32_t f = ix.add(a, "Report.PDF", file_attrs(301, 5000));
        const uint32_t b = ix.add(0, "other", dir_attrs(302));
        QCOMPARE(ix.path(f), std::string("/vol/Docs/Report.PDF"));
        QCOMPARE(ix.dir_path(f), std::string("/vol/Docs"));
        QCOMPARE(ix.lookup("/vol/Docs/Report.PDF"), f);
        QCOMPARE(ix.lookup("/vol/nope"), kNone);
        QCOMPARE(ix.find_child(a, "Report.PDF"), f);
        QCOMPARE(ix.dir_for_ino(300), a);
        std::string lp;
        ix.append_lpath(f, lp);
        QCOMPARE(lp, std::string("/vol/docs/report.pdf"));

        ix.move(a, b, "Документы");  // перенос каталога с переименованием: поддерево сохраняется
        QCOMPARE(ix.path(f), std::string("/vol/other/Документы/Report.PDF"));
        QCOMPARE(names_found(ix, "документы"), std::set<std::string>{"Документы"});
        QCOMPARE(names_found(ix, "docs"), std::set<std::string>{});  // старое имя мёртвое

        ix.remove_subtree(b);
        QVERIFY(!ix.alive(f));
        QCOMPARE(ix.live, uint64_t(1));
        QCOMPARE(ix.dir_for_ino(300), kNone);
        QVERIFY(names_found(ix, "report").empty());

        for (int i = 0; i < 100; ++i) ix.add(0, "file" + std::to_string(i), file_attrs(1000 + i));
        ix.compact();
        QCOMPARE(ix.entries.size(), size_t(101));
        QCOMPARE(int(names_found(ix, "file9").size()), 11);
        QCOMPARE(ix.lookup("/vol/file42"), ix.find_child(0, "file42"));
    }

    void empty_index() {
        Index ix;  // том до первого скана
        QCOMPARE(ix.lookup("/home/x"), kNone);
        QCOMPARE(ix.find_child(0, "x"), kNone);
        QCOMPARE(ix.dir_for_ino(256), kNone);
        QVERIFY(!ix.alive(0));
        QVERIFY(run_search(parse_query("x", {}), {{&ix, 0}}, nullptr, nullptr, nullptr).empty());
        Reconciler rec(ix, DevId{});
        rec.reconcile_name(0, AT_FDCWD, "x");
        rec.rescan_dirs({0});
    }

    void builder_orphans() {
        IndexBuilder b;
        b.add(256, "a", dir_attrs(300));
        b.add(300, "x", file_attrs(301));
        b.add(999, "orphan", file_attrs(302));  // родителя нет
        Index ix;
        QCOMPARE(b.finish(ix, "/", dir_attrs(256)), size_t(1));
        QCOMPARE(paths_of(ix), (std::set<std::string>{"/a", "/a/x"}));
    }

    void search_vs_bruteforce() {
        Index ix;
        ix.reset("/r", dir_attrs(256));
        std::mt19937 rng(42);
        const char* parts[] = {"main", "Test", "readme", "Отчёт", "data", "CMake", "lists", ".txt", ".cpp", ".pdf"};
        std::vector<uint32_t> dirs{0};
        for (int i = 0; i < 3000; ++i) {
            std::string n = std::string(parts[rng() % 6]) + std::to_string(rng() % 50) + parts[6 + rng() % 4];
            const uint32_t parent = dirs[rng() % dirs.size()];
            if (ix.find_child(parent, n) != kNone) continue;
            if (rng() % 5 == 0)
                dirs.push_back(ix.add(parent, n, dir_attrs(10000 + i)));
            else
                ix.add(parent, n, file_attrs(10000 + i, rng() % 100000));
        }
        // переименования, чтобы проверить мёртвые имена в пуле
        for (int i = 0; i < 200; ++i) {
            const uint32_t idx = 1 + rng() % (ix.entries.size() - 1);
            if (ix.alive(idx) && !ix.is_dir(idx)) ix.move(idx, ix.entries[idx].parent, "renamed" + std::to_string(i) + ".txt");
        }
        for (const char* q : {"main", "MAIN", "отчёт", "a", ".pdf", "renamed1", "*.cpp", "test !.txt",
                              "main | data", "ext:pdf;txt", "size:>50000", "file: lists", "folder:", "r/test",
                              "regex:^cmake\\d+\\.", "test cpp"}) {
            const Query qq = parse_query(q, {});
            QVERIFY2(qq.ok(), q);
            std::set<uint32_t> got, want;
            for (Ref r : run_search(qq, {{&ix, 0}}, nullptr, nullptr, nullptr)) got.insert(ref_idx(r));
            Query brute = qq;  // полный проход без префильтра по пулу
            brute.no_pool_scan = true;
            for (Ref r : run_search(brute, {{&ix, 0}}, nullptr, nullptr, nullptr)) want.insert(ref_idx(r));
            // и честный перебор для простых подстрок
            if (qq.groups.size() == 1 && qq.groups[0].size() == 1 && qq.groups[0][0].kind == Term::Substr &&
                !qq.groups[0][0].path) {
                std::set<uint32_t> naive;
                for (uint32_t i = 1; i < ix.entries.size(); ++i)
                    if (ix.alive(i) && ix.lname(i).find(qq.groups[0][0].ftext) != std::string_view::npos) naive.insert(i);
                QVERIFY2(naive == want, q);
            }
            QVERIFY2(got == want, q);
        }
        // сортировка по имени
        auto refs = run_search(parse_query("main", {}), {{&ix, 0}}, nullptr, nullptr, nullptr);
        sort_results(refs, {{&ix, 0}}, SortKey::Name, false);
        for (size_t i = 1; i < refs.size(); ++i) QVERIFY(ix.lname(ref_idx(refs[i - 1])) <= ix.lname(ref_idx(refs[i])));
        sort_results(refs, {{&ix, 0}}, SortKey::Path, true);
        sort_results(refs, {{&ix, 0}}, SortKey::Size, false);
        for (size_t i = 1; i < refs.size(); ++i)
            QVERIFY(ix.entries[ref_idx(refs[i - 1])].size <= ix.entries[ref_idx(refs[i])].size);
    }

    void access_filter() {
        Index ix;
        ix.reset("/r", dir_attrs(256, 040755));
        const uint32_t priv = ix.add(0, "private", dir_attrs(300, 040700, 1000));
        ix.add(priv, "secret.txt", file_attrs(301));
        const uint32_t pub = ix.add(0, "public", dir_attrs(302, 040755, 1000));
        ix.add(pub, "secret2.txt", file_attrs(303));
        const Query q = parse_query("secret", {});
        Access other{2000, {2000}};
        QCOMPARE(int(run_search(q, {{&ix, 0}}, &other, nullptr, nullptr).size()), 1);
        Access owner{1000, {1000}};
        QCOMPARE(int(run_search(q, {{&ix, 0}}, &owner, nullptr, nullptr).size()), 2);
        Access root{0, {}};
        QCOMPARE(int(run_search(q, {{&ix, 0}}, &root, nullptr, nullptr).size()), 2);
    }

    void attributes_filters_sorting() {
        QTemporaryDir tmp;
        const std::string R = tmp.path().toStdString();
        mkdir((R + "/dir").c_str(), 0750);
        touch(R + "/b.txt", 30);
        touch(R + "/a.pdf", 10);
        touch(R + "/c.txt", 20);
        chmod((R + "/c.txt").c_str(), 0600);
        Index ix;
        WalkStats ws;
        std::string err;
        QVERIFY(walk_scan(R, {}, ix, ws, err));
        const Entry& c = ix.entries[ix.lookup(R + "/c.txt")];
        QCOMPARE(c.uid, uint32_t(getuid()));
        QCOMPARE(c.mode & 07777, 0600u);
        QVERIFY(S_ISREG(c.mode));
        QVERIFY(S_ISDIR(ix.entries[ix.lookup(R + "/dir")].mode));

        const std::vector<SearchVolume> vols{{&ix, 0}};
        auto names = [&](const std::vector<Ref>& refs) {
            std::vector<std::string> v;
            for (Ref r : refs) v.emplace_back(ix.name(ref_idx(r)));
            return v;
        };
        auto all = run_search(parse_query("", {}), vols, nullptr, nullptr, nullptr);
        sort_results(all, vols, SortKey::Ext, false);  // папки первыми, затем по расширению
        QCOMPARE(names(all), (std::vector<std::string>{"dir", "a.pdf", "b.txt", "c.txt"}));
        sort_results(all, vols, SortKey::Mode, false);
        QCOMPARE(names(all).front(), std::string("c.txt"));  // 0600 — наименьшие права
        sort_results(all, vols, SortKey::Owner, false);
        sort_results(all, vols, SortKey::Btime, true);
        QCOMPARE(int(all.size()), 4);

        // итоги: размер только файлов
        std::vector<const Index*> by_vol{&ix};
        const Totals t = sum_results(all, by_vol, {{0, all.size()}});
        QCOMPARE(t.bytes, uint64_t(60));
        QCOMPARE(t.files, uint64_t(3));
        QCOMPARE(t.dirs, uint64_t(1));
        QCOMPARE(sum_results(all, by_vol, {{1, 2}}).files + sum_results(all, by_vol, {{1, 2}}).dirs, uint64_t(1));

        // фильтры по владельцу и дате создания
        const std::string me = std::to_string(getuid());
        QCOMPARE(int(run_search(parse_query("owner:" + me + " .txt", {}), vols, nullptr, nullptr, nullptr).size()), 2);
        QCOMPARE(int(run_search(parse_query("owner:999999 .txt", {}), vols, nullptr, nullptr, nullptr).size()), 0);
        QVERIFY(!parse_query("owner:нет_такого_пользователя", {}).ok());
        QVERIFY(parse_query("group:" + std::to_string(getgid()), {}).ok());
        const bool has_btime = ix.entries[ix.lookup(R + "/a.pdf")].btime != 0;
        if (has_btime)  // ФС с временем создания (btrfs, ext4, xfs, tmpfs)
            QCOMPARE(int(run_search(parse_query("dc:today", {}), vols, nullptr, nullptr, nullptr).size()), 4);
        QCOMPARE(int(run_search(parse_query("dc:<2000-01-01", {}), vols, nullptr, nullptr, nullptr).size()), 0);
    }

    void rescan_with_new_subtree() {
        // Догон: пока демон не работал, в каталоге появилась новая папка с содержимым.
        // Сверка каталога индексирует её изнутри обхода — раньше это зацикливало list_dir.
        QTemporaryDir tmp;
        const std::string R = tmp.path().toStdString();
        for (int i = 0; i < 3; ++i) touch(R + "/old_" + std::to_string(i) + ".txt");
        Index ix;
        WalkStats ws;
        std::string err;
        QVERIFY(walk_scan(R, {}, ix, ws, err));
        for (int d = 0; d < 5; ++d) {
            const std::string nd = R + "/new_dir_" + std::to_string(d);
            mkdir(nd.c_str(), 0755);
            mkdir((nd + "/inner").c_str(), 0755);
            for (int i = 0; i < 200; ++i) touch(nd + "/inner/f_with_a_long_name_" + std::to_string(i) + ".dat");
            // после новой папки в выдаче каталога идут ещё записи — их разбор шёл по перезаписанному буферу
            for (int i = 0; i < 100; ++i) touch(R + "/added_" + std::to_string(d) + "_" + std::to_string(i) + ".txt");
        }
        Reconciler rec(ix, dev_of(R));
        rec.rescan_dirs({0});
        Index fresh;
        QVERIFY(walk_scan(R, {}, fresh, ws, err));
        QCOMPARE(paths_of(ix), paths_of(fresh));

        // Пока демона не было, каталог переименовали, а под старым именем создали новый:
        // запись «x» из индекса должна стать «y» со своим содержимым, новый «x» — отдельной записью.
        mkdir((R + "/x").c_str(), 0755);
        touch(R + "/x/keep.txt");
        Index ix2;
        QVERIFY(walk_scan(R, {}, ix2, ws, err));
        QVERIFY(rename((R + "/x").c_str(), (R + "/y").c_str()) == 0);
        mkdir((R + "/x").c_str(), 0755);
        Reconciler rec2(ix2, dev_of(R));
        rec2.rescan_dirs({0});
        Index fresh2;
        QVERIFY(walk_scan(R, {}, fresh2, ws, err));
        QCOMPARE(paths_of(ix2), paths_of(fresh2));
        QVERIFY(ix2.lookup(R + "/y/keep.txt") != kNone);
    }

    void walk_and_reconcile() {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const std::string R = tmp.path().toStdString();
        mkdir((R + "/a").c_str(), 0755);
        mkdir((R + "/a/sub").c_str(), 0755);
        touch(R + "/a/sub/deep.txt");
        touch(R + "/a/one.txt", 10);
        touch(R + "/two.txt");

        Index ix;
        WalkStats ws;
        std::string err;
        QVERIFY2(walk_scan(R, {}, ix, ws, err), err.c_str());
        QCOMPARE(paths_of(ix), (std::set<std::string>{R + "/a", R + "/a/sub", R + "/a/sub/deep.txt", R + "/a/one.txt",
                                                       R + "/two.txt"}));
        Reconciler rec(ix, dev_of(R));
        auto reconcile = [&](const std::string& dir, const std::string& name) {
            const uint32_t d = ix.lookup(dir);
            QVERIFY(d != kNone);
            const int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY);
            rec.reconcile_name(d, fd, name);
            close(fd);
        };

        // перенос каталога с содержимым: событие RENAME (сначала новое имя, потом старое)
        const uint32_t sub = ix.lookup(R + "/a/sub");
        QVERIFY(rename((R + "/a/sub").c_str(), (R + "/moved").c_str()) == 0);
        reconcile(R, "moved");
        reconcile(R + "/a", "sub");
        QCOMPARE(ix.lookup(R + "/moved"), sub);  // та же запись — поддерево сохранено
        QVERIFY(ix.lookup(R + "/moved/deep.txt") != kNone);
        QCOMPARE(rec.stats.moved, uint64_t(1));

        // создание, изменение размера, удаление, O_TMPFILE-имя
        touch(R + "/new.txt", 5);
        reconcile(R, "new.txt");
        QCOMPARE(ix.entries[ix.lookup(R + "/new.txt")].size, uint64_t(5));
        touch(R + "/new.txt", 50);
        reconcile(R, "new.txt");
        QCOMPARE(ix.entries[ix.lookup(R + "/new.txt")].size, uint64_t(50));
        unlink((R + "/two.txt").c_str());
        reconcile(R, "two.txt");
        reconcile(R, "#123456");
        QCOMPARE(ix.lookup(R + "/two.txt"), kNone);

        // новый каталог с содержимым (перенесён извне) — обходится целиком
        mkdir((R + "/fresh").c_str(), 0755);
        mkdir((R + "/fresh/x").c_str(), 0755);
        touch(R + "/fresh/x/y.txt");
        reconcile(R, "fresh");
        QVERIFY(ix.lookup(R + "/fresh/x/y.txt") != kNone);

        // догон «вслепую»: изменения без событий, потом полная сверка каталогов
        touch(R + "/a/late.txt");
        unlink((R + "/a/one.txt").c_str());
        rec.rescan_dirs({ix.lookup(R), ix.lookup(R + "/a")});
        Index fresh;
        QVERIFY(walk_scan(R, {}, fresh, ws, err));
        QCOMPARE(paths_of(ix), paths_of(fresh));

        // сохранение и загрузка
        StoredMeta meta;
        meta.subvol = 257;
        meta.generation = 12345;
        const std::string file = R + "/index.bin";
        QVERIFY2(save_index(file, ix, meta, err), err.c_str());
        Index loaded;
        StoredMeta got;
        QVERIFY2(load_index(file, loaded, got, meta, err), err.c_str());
        QCOMPARE(got.generation, uint64_t(12345));
        QCOMPARE(paths_of(loaded), paths_of(ix));
        QCOMPARE(loaded.dir_for_ino(ix.entries[sub].ino), sub);
        StoredMeta wrong = meta;
        wrong.subvol = 1;
        QVERIFY(!load_index(file, loaded, got, wrong, err));
    }

    void directory_chmod_is_applied() {
        // fanotify сообщает о chmod каталога именем "." — права должны попасть в индекс.
        QTemporaryDir tmp;
        const std::string R = tmp.path().toStdString();
        mkdir((R + "/d").c_str(), 0755);
        touch(R + "/d/secret.txt");
        Index ix;
        WalkStats ws;
        std::string err;
        QVERIFY(walk_scan(R, {}, ix, ws, err));
        ix.entries[0].mode = 040755;  // сам QTemporaryDir закрыт (0700)
        const Access other{getuid() + 1, {getgid() + 1}};
        const Query q = parse_query("secret", {});
        QCOMPARE(int(run_search(q, {{&ix, 0}}, &other, nullptr, nullptr).size()), 1);
        chmod((R + "/d").c_str(), 0700);
        const int fd = open((R + "/d").c_str(), O_PATH | O_DIRECTORY);  // как в наблюдателе
        Reconciler rec(ix, dev_of(R));
        rec.reconcile_name(ix.lookup(R + "/d"), fd, ".");
        close(fd);
        QCOMPARE(ix.entries[ix.lookup(R + "/d")].mode & 07777, 0700);
        QCOMPARE(int(run_search(q, {{&ix, 0}}, &other, nullptr, nullptr).size()), 0);
        const uint32_t f = ix.lookup(R + "/d/secret.txt");
        QVERIFY(!other.visible(ix, f));
        QVERIFY((Access{getuid(), {}}).visible(ix, f));
    }

    void acl() {
        // u::rwx u:1500:r-x u:1501:--- g::--- g:2500:r-x m::r-x o::---   (mode при этом 0750)
        auto entry = [](std::string& s, uint16_t tag, uint16_t perm, uint32_t id) {
            s.append(reinterpret_cast<const char*>(&tag), 2);
            s.append(reinterpret_cast<const char*>(&perm), 2);
            s.append(reinterpret_cast<const char*>(&id), 4);
        };
        auto make = [&](uint16_t mask, uint16_t other) {
            std::string a("\x02\0\0\0", 4);
            entry(a, 0x01, 7, UINT32_MAX);
            entry(a, 0x02, 5, 1500);
            entry(a, 0x02, 0, 1501);
            entry(a, 0x04, 0, UINT32_MAX);
            entry(a, 0x08, 5, 2500);
            entry(a, 0x10, mask, UINT32_MAX);
            entry(a, 0x20, other, UINT32_MAX);
            return a;
        };
        const std::string a = make(5, 5);
        auto can = [&](uint32_t uid, std::vector<uint32_t> g, const std::string& x) {
            return Access{uid, std::move(g)}.allowed(040755, 1000, 2000, x, 4);
        };
        QVERIFY(can(1000, {2000}, a));    // владелец
        QVERIFY(can(1500, {}, a));        // именованный пользователь
        QVERIFY(!can(1501, {2500}, a));   // явный запрет важнее группы
        QVERIFY(!can(3000, {2000}, a));   // группа-владелец закрыта, хотя mode (маска) её «разрешает»
        QVERIFY(can(3000, {2500}, a));
        QVERIFY(can(3000, {2000, 2500}, a));
        QVERIFY(can(3000, {9}, a));       // остальные
        QVERIFY(!can(1500, {}, make(1, 0)));  // маска отнимает r
        QVERIFY(!can(3000, {9}, make(5, 0)));
        QVERIFY(!can(3000, {9}, std::string("мусор")));

        // Сохраняется вместе с индексом и переживает сжатие.
        Index ix;
        ix.reset("/r", dir_attrs(256));
        const uint32_t d = ix.add(0, "d", dir_attrs(300, 040750, 1000));
        ix.add(d, "x.txt", file_attrs(301));
        ix.set_acl(300, make(5, 0));
        ix.remove_subtree(ix.add(0, "gone", file_attrs(302)));
        ix.compact();
        QTemporaryDir tmp;
        const std::string file = tmp.path().toStdString() + "/i";
        std::string err;
        StoredMeta m;
        QVERIFY(save_index(file, ix, m, err));
        Index l;
        QVERIFY2(load_index(file, l, m, m, err), err.c_str());
        auto found = [&](const Access& acc) {
            return int(run_search(parse_query("x.txt", {}), {{&l, 0}}, &acc, nullptr, nullptr).size());
        };
        QCOMPARE(found({1500, {}}), 1);
        QCOMPARE(found({3000, {0}}), 0);
        QCOMPARE(l.dir_acl.size(), size_t(1));
        l.set_acl(300, {});
        QCOMPARE(found({1500, {}}), 0);
        QVERIFY(l.dir_acl.empty());
    }

    void deep_tree_does_not_crash() {
        Index ix;
        ix.reset("/r", dir_attrs(256));
        uint32_t p = 0;
        for (int i = 0; i < 400000; ++i) p = ix.add(p, "d", dir_attrs(1000 + i));
        const uint32_t leaf = ix.add(p, "uniqueleaf", file_attrs(5));
        const Access user{1000, {1000}};
        QCOMPARE(int(run_search(parse_query("uniqueleaf", {}), {{&ix, 0}}, &user, nullptr, nullptr).size()), 1);
        QVERIFY(ix.path(leaf).empty());       // путь непредставим — не выдавать за другой
        QVERIFY(!user.visible(ix, leaf));
        ix.remove_subtree(ix.find_child(0, "d"));
        QCOMPARE(ix.live, uint64_t(1));
    }

    void swapped_directory_is_not_indexed() {
        // Папку подменили ссылкой на чужую с такой же подпапкой: её содержимое не должно попасть в индекс.
        QTemporaryDir tmp;
        const std::string R = tmp.path().toStdString();
        for (const char* d : {"/mine", "/mine/sub", "/victim", "/victim/sub"}) mkdir((R + d).c_str(), 0755);
        Index ix;
        WalkStats ws;
        std::string err;
        QVERIFY(walk_scan(R, {}, ix, ws, err));
        const uint32_t sub = ix.lookup(R + "/mine/sub");
        touch(R + "/victim/sub/private.txt");
        QVERIFY(rename((R + "/mine").c_str(), (R + "/old").c_str()) == 0);
        QVERIFY(symlink((R + "/victim").c_str(), (R + "/mine").c_str()) == 0);
        const int root = open(R.c_str(), O_RDONLY | O_DIRECTORY);
        for (int fd : {-1, root}) {
            Reconciler rec(ix, dev_of(R), nullptr, fd);
            QCOMPARE(rec.open_dir(sub), -1);
            rec.rescan_dirs({sub});
            QCOMPARE(ix.entries[sub].first_child, kNone);
        }
        Reconciler rec(ix, dev_of(R), nullptr, root);
        const int ok = rec.open_dir(ix.lookup(R + "/victim/sub"));
        QVERIFY(ok >= 0);
        close(ok);
        const int self = rec.open_dir(0);
        QVERIFY(self >= 0);
        close(self);
        close(root);
    }

    void reaches_checks_every_ancestor() {
        QTemporaryDir tmp;
        const std::string R = tmp.path().toStdString();
        mkdir((R + "/vol").c_str(), 0755);
        const Access me{uint32_t(getuid()), {uint32_t(getgid())}}, other{uint32_t(getuid()) + 1, {}};
        QVERIFY(me.reaches(R + "/vol"));
        QVERIFY(!other.reaches(R + "/vol"));  // QTemporaryDir — 0700
        QVERIFY(other.reaches("/"));
        QVERIFY(!me.reaches(R + "/nope/vol"));
        QVERIFY((Access{0, {}}).reaches(R + "/nope/vol"));
    }

    void runaway_regex_is_bounded() {
        Index ix;
        ix.reset("/r", dir_attrs(256));
        for (int i = 0; i < 20000; ++i) ix.add(0, "some_rather_long_file_name_" + std::to_string(i) + ".dat", file_attrs(1000 + i));
        QueryOptions o;
        o.regex = true;
        SearchStats st;
        const Query bad = parse_query("(.|.)*(.|.)*\\d\\d\\d$", o);
        run_search(bad, {{&ix, 0}}, nullptr, nullptr, &st, 0.3);
        QVERIFY(st.timed_out || st.too_complex > 0);
        QVERIFY2(st.ms < 1500, qPrintable(QString::number(st.ms)));
        QVERIFY(!parse_query(std::string(kMaxQueryBytes + 1, 'a'), {}).ok());
        std::string many;
        for (size_t i = 0; i <= kMaxTerms; ++i) many += "a ";
        QVERIFY(!parse_query(many, {}).ok());
    }

    void big_directory_lookup() {
        Index ix;
        ix.reset("/r", dir_attrs(256));
        std::mt19937 rng(7);
        std::map<std::string, uint32_t> want;
        const uint32_t other = ix.add(0, "other", dir_attrs(300));
        const uint32_t big = ix.add(0, "big", dir_attrs(301));
        for (int i = 0; i < 30000; ++i) {
            const std::string n = "f" + std::to_string(rng() % 3000);
            const uint32_t c = ix.find_child_indexed(big, n);
            const auto it = want.find(n);
            QCOMPARE(c, it == want.end() ? kNone : it->second);
            if (c == kNone) {
                want[n] = ix.add(big, n, file_attrs(1000 + i));
            } else if (rng() % 3 == 0) {
                ix.move(c, other, "m" + std::to_string(i));
                want.erase(n);
            } else if (rng() % 3 == 0) {
                const std::string nn = n + "_r";
                if (want.count(nn)) continue;
                ix.move(c, big, nn);
                want.erase(n);
                want[nn] = c;
            } else {
                ix.remove_subtree(c);
                want.erase(n);
            }
        }
        std::set<uint32_t> listed, expect;
        uint32_t prev = kNone;
        for (uint32_t c = ix.entries[big].first_child; c != kNone; c = ix.entries[c].next_sibling) {
            QCOMPARE(ix.entries[c].prev_sibling, prev);
            prev = c;
            listed.insert(c);
        }
        for (const auto& [n, c] : want) expect.insert(c);
        QVERIFY(listed == expect);
    }

    void sort_orders() {
        // Ключи сортировки сокращены до 8 байт имени — порядок обязан совпасть с полным сравнением.
        Index ix;
        ix.reset("/r", dir_attrs(256));
        std::mt19937 rng(3);
        const char* parts[] = {"a", "aa", "common_prefix_", "common_prefix_2", "отчёт", ".txt", ".pdf", "z", "", "9"};
        std::vector<uint32_t> dirs{0};
        for (int i = 0; i < 4000; ++i) {
            std::string n = std::string(parts[rng() % 10]) + parts[rng() % 10] + parts[rng() % 10];
            if (n.empty()) n = "e";
            const bool dir = rng() % 8 == 0;
            Attrs a = dir ? dir_attrs(1000 + i) : file_attrs(1000 + i, rng() % 5);
            a.mtime = int64_t(rng() % 7) - 3;  // и до 1970 года
            const uint32_t idx = ix.add(dirs[rng() % dirs.size()], n, a);
            if (dir) dirs.push_back(idx);
        }
        auto key = [&](Ref r, SortKey k) -> std::tuple<int64_t, std::string, std::string, Ref> {
            const Entry& e = ix.entries[ref_idx(r)];
            const bool d = e.flags & kDir;
            const std::string ln(ix.lname(ref_idx(r)));
            std::string dir;
            ix.append_lpath(e.parent, dir);
            switch (k) {
                case SortKey::Size: return {d ? 0 : int64_t(e.size), "", ln, r};
                case SortKey::Mtime: return {e.mtime, "", ln, r};
                case SortKey::Ext: return {d ? 0 : 1, std::string(extension_of(ln, d)), ln, r};
                default: return {0, "", ln, r};
            }
        };
        const std::vector<SearchVolume> vols{{&ix, 0}};
        const auto all = run_search(parse_query("", {}), vols, nullptr, nullptr, nullptr);
        for (SortKey k : {SortKey::Name, SortKey::Size, SortKey::Mtime, SortKey::Ext})
            for (bool desc : {false, true}) {
                auto got = all, want = all;
                sort_results(got, vols, k, desc);
                std::sort(want.begin(), want.end(), [&](Ref a, Ref b) { return desc ? key(b, k) < key(a, k) : key(a, k) < key(b, k); });
                QVERIFY(got == want);
            }
        auto byPath = all;
        sort_results(byPath, vols, SortKey::Path, false);
        auto lp = [&](Ref r) {
            std::string p;
            ix.append_lpath(ix.entries[ref_idx(r)].parent, p);
            return p;
        };
        for (size_t i = 1; i < byPath.size(); ++i) QVERIFY(lp(byPath[i - 1]) <= lp(byPath[i]));
    }
};

QTEST_GUILESS_MAIN(TestCore)
#include "test_core.moc"
