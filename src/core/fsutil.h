#pragma once
// Низкоуровневые операции с ФС: чтение каталога через getdents64 и statx -> Attrs.

#include "index.h"

#include <sys/types.h>
#include <unistd.h>

#include <cstdint>
#include <functional>
#include <string>
#include <utility>

namespace bx {

// Дескриптор, закрываемый сам.
class UniqueFd {
public:
    explicit UniqueFd(int fd = -1) : fd_(fd) {}
    UniqueFd(UniqueFd&& o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
    UniqueFd& operator=(UniqueFd&& o) noexcept {
        std::swap(fd_, o.fd_);
        return *this;
    }
    ~UniqueFd() {
        if (fd_ >= 0) close(fd_);
    }
    explicit operator bool() const { return fd_ >= 0; }
    int get() const { return fd_; }

private:
    int fd_;
};

struct DevId {
    uint32_t major = 0, minor = 0;
    bool operator==(const DevId&) const = default;
};

struct FsStat {
    bool exists = false;
    Attrs a;
    DevId dev;
    std::string acl;          // каталоги: system.posix_acl_access ("" — нет)
    bool mount_root = false;  // корень смонтированной ФС (точка монтирования)
};

// statx(dirfd, name) без следования по ссылкам. false — ошибка (errno), exists=false при ENOENT/ENOTDIR.
bool stat_at(int dirfd, const char* name, FsStat& out);

// Открыть каталог rel внутри dirfd, не проходя ни по одной символической ссылке и не выходя наружу.
int open_beneath(int dirfd, const char* rel, int flags);

// Вызывает cb(name, d_ino, d_type) для каждой записи каталога, кроме "." и "..".
using DirEntryCb = std::function<void(const char* name, uint64_t ino, unsigned char type)>;
bool list_dir(int dirfd, const DirEntryCb& cb);

// Путь, на который указывает дескриптор (readlink /proc/self/fd/N).
std::string fd_path(int fd);

}  // namespace bx
