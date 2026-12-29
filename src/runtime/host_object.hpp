#pragma once
#include "runtime/object_payload.hpp"

namespace rockjs {
struct HostObjectSlots {
    uint32_t type;
    std::shared_ptr<void> data;
    std::vector<Value> references;
};
inline void tracePayload(Marker &marker, HostObjectSlots &object) {
    for (const auto value : object.references)
        marker.mark(value);
}
using HostObject = ObjectWith<Flavor::HostObject, HostObjectSlots>;
} // namespace rockjs
