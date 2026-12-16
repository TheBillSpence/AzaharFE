// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version

#pragma once

#include <unordered_map>
#include "common/common_types.h"

namespace Vulkan {

// A normalized key is idempotent. Each original key therefore belongs to one group,
// including the normalized key itself. Keep disk IDs stable and use the first available
// legacy module of a group for both precompiled pipelines and live draws.
class FragmentPrograms {
public:
    void Link(u64 key, u64 stored_id) {
        if (key == stored_id) {
            return;
        }
        const auto [primary, inserted] = aliases.try_emplace(key, stored_id);
        if (!inserted && primary->second != stored_id) {
            const u64 id = primary->second;
            aliases.try_emplace(stored_id, id);
        }
    }

    u64 Resolve(u64 id) const {
        if (!aliases.empty()) {
            if (const auto it = aliases.find(id); it != aliases.end()) {
                return it->second;
            }
        }
        return id;
    }

    void Clear() {
        aliases.clear();
    }

private:
    std::unordered_map<u64, u64> aliases;
};

} // namespace Vulkan
