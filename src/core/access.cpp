#include "access.h"

#include "fsutil.h"

#include <endian.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>

namespace bx {
namespace {

// Формат значения xattr (linux/posix_acl_xattr.h): версия и записи {tag, perm, id}, little-endian.
constexpr uint32_t kAclVersion = 2;
constexpr uint16_t kUserObj = 0x01, kUser = 0x02, kGroupObj = 0x04, kGroup = 0x08, kMask = 0x10, kOther = 0x20;
struct AclEntry {
    uint16_t tag, perm;
    uint32_t id;
};
static_assert(sizeof(AclEntry) == 8);

}  // namespace

bool Access::in_group(uint32_t gid) const { return std::find(gids.begin(), gids.end(), gid) != gids.end(); }

bool Access::allowed(uint32_t mode, uint32_t owner, uint32_t group, std::string_view acl, unsigned bit) const {
    if (uid == 0) return true;
    if (owner == uid) return (mode >> 6) & bit;
    if (acl.empty()) return (in_group(group) ? mode >> 3 : mode) & bit;

    // Порядок как в ядре: владелец, именованный пользователь, группы, остальные.
    uint32_t ver = 0;
    if (acl.size() < 4 || (acl.size() - 4) % sizeof(AclEntry) != 0) return false;  // непонятный ACL — закрыто
    std::memcpy(&ver, acl.data(), 4);
    if (le32toh(ver) != kAclVersion) return false;
    unsigned mask = 7, other = 0, user = 0;
    bool named = false, group_match = false, group_grants = false;
    for (size_t p = 4; p < acl.size(); p += sizeof(AclEntry)) {
        AclEntry e;
        std::memcpy(&e, acl.data() + p, sizeof e);
        const unsigned perm = le16toh(e.perm);
        const uint32_t id = le32toh(e.id);
        switch (le16toh(e.tag)) {
            case kUserObj: break;
            case kUser:
                if (id == uid) {
                    named = true;
                    user = perm;
                }
                break;
            case kGroupObj:
            case kGroup:
                if (in_group(le16toh(e.tag) == kGroupObj ? group : id)) {
                    group_match = true;
                    group_grants |= bool(perm & bit);
                }
                break;
            case kMask: mask = perm; break;
            case kOther: other = perm; break;
            default: return false;
        }
    }
    if (named) return user & mask & bit;
    if (group_match) return group_grants && (mask & bit);
    return other & bit;
}

bool Access::allowed(const Index& ix, uint32_t dir, unsigned bit) const {
    const Entry& e = ix.entries[dir];
    if (!(e.flags & kAcl)) return allowed(e.mode, e.uid, e.gid, {}, bit);
    const auto it = ix.dir_acl.find(e.ino);
    if (it == ix.dir_acl.end()) return uid == 0 || (e.uid == uid && ((e.mode >> 6) & bit));
    return allowed(e.mode, e.uid, e.gid, it->second, bit);
}

bool Access::visible(const Index& ix, uint32_t idx) const {
    if (!ix.alive(idx)) return false;
    uint32_t d = ix.entries[idx].parent;
    if (d == kNone) return false;
    if (uid == 0) return true;
    if (!allowed(ix, d, 4)) return false;
    for (int n = 0; d != kNone; d = ix.entries[d].parent, ++n)
        if (n > kMaxDepth || !allowed(ix, d, 1)) return false;
    return true;
}

bool Access::reaches(const std::string& path) const {
    if (uid == 0) return true;
    int fd = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
    size_t pos = 1;
    while (fd >= 0) {
        while (pos < path.size() && path[pos] == '/') ++pos;
        if (pos >= path.size()) break;  // дошли до самого path
        FsStat st;
        if (!stat_at(fd, ".", st) || !st.exists || !allowed(st.a.mode, st.a.uid, st.a.gid, st.acl, 1)) {
            close(fd);
            return false;
        }
        const size_t end = std::min(path.find('/', pos), path.size());
        const int next = openat(fd, path.substr(pos, end - pos).c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        close(fd);
        fd = next;
        pos = end;
    }
    if (fd < 0) return false;
    close(fd);
    return true;
}

}  // namespace bx
