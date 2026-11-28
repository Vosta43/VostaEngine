#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace ve {

// The editor's entity selection: an ordered set plus the one entity the
// properties panel shows values from and the gizmo rides on. Single-select is
// just a set of one, so panels keep one code path for both cases.
struct EntitySelection {
    std::vector<uint32_t> ids;
    uint32_t active = UINT32_MAX;

    void setSingle(uint32_t id) {
        ids.clear();
        if (id != UINT32_MAX)
            ids.push_back(id);
        active = id;
    }

    void set(const std::vector<uint32_t>& newIds, uint32_t newActive) {
        ids = newIds;
        active = (newActive != UINT32_MAX && contains(newActive))
            ? newActive
            : (ids.empty() ? UINT32_MAX : ids.back());
    }

    void clear() {
        ids.clear();
        active = UINT32_MAX;
    }

    bool contains(uint32_t id) const {
        return std::find(ids.begin(), ids.end(), id) != ids.end();
    }

    bool empty() const { return ids.empty(); }
    size_t size() const { return ids.size(); }
};

}
