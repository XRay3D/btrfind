#include "fsutil.h"

#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstdio>
#include <string>
#include <vector>

namespace bx {
namespace {
struct LinuxDirent64 {
    uint64_t d_ino;
    int64_t d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[];
};

// ACL каталога dirfd/name. /proc/self/fd — потому что dirfd может быть O_PATH.
std::string read_acl(int dirfd, const char* name) {
    char path[PATH_MAX];
    int n;
    if (dirfd == AT_FDCWD || name[0] == '/')
        n = snprintf(path, sizeof path, "%s", name);
    else
        n = snprintf(path, sizeof path, "/proc/self/fd/%d/%s", dirfd, name);
    if (n < 0 || size_t(n) >= sizeof path) return {};
    char buf[4096];
    const char* attr = "system.posix_acl_access";
    ssize_t r = lgetxattr(path, attr, buf, sizeof buf);
    if (r >= 0) return std::string(buf, size_t(r));
    if (errno != ERANGE) return {};
    std::string big(65536, '\0');
    r = lgetxattr(path, attr, big.data(), big.size());
    big.resize(r > 0 ? size_t(r) : 0);
    return big;
}
}  // namespace

int open_beneath(int dirfd, const char* rel, int flags) {
    open_how how{};
    how.flags = uint64_t(flags | O_CLOEXEC);
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS;
    return int(syscall(SYS_openat2, dirfd, rel, &how, sizeof how));
}

bool stat_at(int dirfd, const char* name, FsStat& out) {
    out = FsStat{};
    struct statx sx {};
    if (statx(dirfd, name, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT | AT_STATX_DONT_SYNC,
              STATX_TYPE | STATX_MODE | STATX_UID | STATX_GID | STATX_INO | STATX_SIZE | STATX_MTIME | STATX_BTIME,
              &sx) < 0)
        return errno == ENOENT || errno == ENOTDIR;
    out.exists = true;
    out.a.ino = sx.stx_ino;
    out.a.size = sx.stx_size;
    out.a.mtime = sx.stx_mtime.tv_sec;
    out.a.btime = (sx.stx_mask & STATX_BTIME) ? sx.stx_btime.tv_sec : 0;
    out.a.dir = S_ISDIR(sx.stx_mode);
    out.a.mode = sx.stx_mode;
    out.a.uid = sx.stx_uid;
    out.a.gid = sx.stx_gid;
    if (out.a.dir) out.acl = read_acl(dirfd, name);
    out.dev = {sx.stx_dev_major, sx.stx_dev_minor};
    out.mount_root = (sx.stx_attributes_mask & STATX_ATTR_MOUNT_ROOT) && (sx.stx_attributes & STATX_ATTR_MOUNT_ROOT);
    return true;
}

bool list_dir(int dirfd, const DirEntryCb& cb) {
    // Сначала читаем каталог целиком в собственные буферы вызова, потом зовём обработчик.
    // Обработчик может сам вызывать list_dir (индексация новой вложенной папки при сверке) —
    // общий буфер на поток в этом случае перезаписывался, и разбор уходил в бесконечный цикл.
    struct Item {
        uint64_t ino;
        uint32_t name_off;
        unsigned char type;
    };
    std::vector<uint64_t> mem(32 * 1024 / 8);
    char* buf = reinterpret_cast<char*>(mem.data());
    const size_t sz = mem.size() * 8;
    std::vector<Item> items;
    std::string names;
    if (lseek(dirfd, 0, SEEK_SET) < 0) return false;
    for (;;) {
        const long n = syscall(SYS_getdents64, dirfd, buf, sz);
        if (n < 0) return false;
        if (n == 0) break;
        for (long pos = 0; pos < n;) {
            auto* d = reinterpret_cast<LinuxDirent64*>(buf + pos);
            if (d->d_reclen == 0) return false;  // повреждённые данные — не зацикливаться
            pos += d->d_reclen;
            const char* nm = d->d_name;
            if (nm[0] == '.' && (nm[1] == 0 || (nm[1] == '.' && nm[2] == 0))) continue;
            items.push_back({d->d_ino, uint32_t(names.size()), d->d_type});
            names.append(nm);
            names.push_back('\0');
        }
    }
    for (const Item& it : items) cb(names.data() + it.name_off, it.ino, it.type);
    return true;
}

std::string fd_path(int fd) {
    char lnk[64], out[PATH_MAX];
    snprintf(lnk, sizeof lnk, "/proc/self/fd/%d", fd);
    const ssize_t n = readlink(lnk, out, sizeof out - 1);
    return n > 0 ? std::string(out, size_t(n)) : std::string();
}

}  // namespace bx
