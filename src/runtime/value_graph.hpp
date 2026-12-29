#pragma once
#include "platform/memory_account.hpp"
#include "platform/transient_memory.hpp"
#include "runtime/bigint.hpp"
#include "runtime/elements.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace rockjs {
class SharedBufferBytes;
enum class ElementType;

struct GraphReference {
    size_t index;
};

// A reference addresses a record in this graph. The graph owns its data
// independently of the producing JavaScript heap.
using GraphValue = std::variant<std::monostate, std::nullptr_t, bool, double, std::u16string, BigInt,
                                 GraphReference>;
using GraphProperties = std::pmr::vector<std::pair<std::string, GraphValue>>;

struct GraphObject {
    GraphProperties properties{transientMemory()};
};
struct GraphArray {
    uint32_t length;
    std::pmr::vector<std::pair<uint32_t, GraphValue>> elements{transientMemory()};
};
struct GraphNumericArray {
    // The buffer stores only immediate numbers, which have no owning heap.
    DenseElements::Buffer elements;
    uint32_t length;
};
struct GraphBox {
    GraphValue primitive;
};
struct GraphDate {
    double milliseconds;
};
struct GraphBuffer {
    std::vector<std::byte> bytes;
    std::optional<uint32_t> maximum;
    bool immutable;
};
struct GraphSharedBuffer {
    std::shared_ptr<SharedBufferBytes> storage;
};
struct GraphTypedArray {
    GraphReference buffer;
    ElementType type;
    uint32_t offset, length, byteEnd;
    bool tracksLength;
};
using GraphRecord = std::variant<GraphObject, GraphArray, GraphNumericArray, GraphBox, GraphDate,
                                  GraphBuffer, GraphSharedBuffer, GraphTypedArray>;

struct ValueGraph {
    // Payloads copied into a queue belong to the sender's account until
    // the receiving heap takes over. Shared buffers keep their original charge.
    Reservation copies{activeAccount, 0};
    GraphValue data;
    std::pmr::vector<GraphRecord> records{transientMemory()};
};
} // namespace rockjs
