#pragma once
#include <cstddef>
#include <vector>

namespace rockjs {
struct Code;
struct Program;

// An eval script and the functions it creates share layout and source
// references. Reclaim these records as one unit, never as individual bodies.
class DynamicCodePool {
    static constexpr int allocated = -2;
    struct Bin {
        int codeCount, layoutCount;
        bool hasSource;
        int first = -1;
    };
    struct Range {
        int firstCode, firstLayout, source;
        int bin, next = allocated;
    };
    std::vector<Bin> bins;
    std::vector<Range> ranges;

  public:
    struct Start {
        size_t layouts, sources;
        explicit Start(const Program &);
        size_t storageSince(const Program &, int firstCode, size_t sourceBytes) const;
    };
    bool empty() const { return ranges.empty(); }
    int publish(Program &, Start, int code);
    void sweep(Program &);
};

// Reading newTarget.prototype or validating eval bindings may run user code
// and trigger collection before a new function or frame becomes a root.
struct DynamicCodePin {
    Code &code;
    bool prior;
    explicit DynamicCodePin(Code &);
    ~DynamicCodePin();
    DynamicCodePin(const DynamicCodePin &) = delete;
    DynamicCodePin &operator=(const DynamicCodePin &) = delete;
};
} // namespace rockjs
