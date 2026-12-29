#pragma once

namespace rockjs {
struct ProtectedCall {
    int &depth;
    explicit ProtectedCall(int &depth) : depth(depth) {
        ++depth;
    }
    ~ProtectedCall() {
        --depth;
    }
};
} // namespace rockjs
