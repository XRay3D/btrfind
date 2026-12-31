#pragma once
// Кому что видно: права, владелец и POSIX ACL — так же, как решает ядро.

#include "index.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace bx {

// Права пользователя, от имени которого ищем. uid 0 видит всё.
struct Access {
    uint32_t uid = 0;
    std::vector<uint32_t> gids;

    // acl — значение system.posix_acl_access ("" — ACL нет). bit: 4 = r, 1 = x.
    bool allowed(uint32_t mode, uint32_t owner, uint32_t group, std::string_view acl, unsigned bit) const;
    bool allowed(const Index& ix, uint32_t dir, unsigned bit) const;
    // Видна ли запись: r+x у родителя, x у всех предков внутри тома. Для отдельных строк, без кэша.
    bool visible(const Index& ix, uint32_t idx) const;
    // x у всех каталогов над path (сам path не проверяется). Индекс тома начинается с его корня,
    // поэтому каталоги над точкой монтирования или вложенным подтомом проверяются здесь, по диску.
    bool reaches(const std::string& path) const;

private:
    bool in_group(uint32_t gid) const;
};

}  // namespace bx
