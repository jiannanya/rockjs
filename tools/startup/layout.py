"""Lay out functions with similar startup use on the same executable pages."""

from collections import Counter, defaultdict
from functools import lru_cache
from math import log2
from statistics import median

# Assign a budget to each application family. Adding scripts to a family should
# improve its coverage without increasing its share of the layout.
WEIGHTS = {
    "startup": 1, "sample": 5, "check": 2, "library": 3, "check-large": 2,
    "service": 4, "runtime": 10, "buffers": 2,
}


def symbols(listing):
    """Extract text symbols and estimate sizes from a sorted nm listing."""
    rows = []
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) == 3:
            rows.append((int(fields[0], 16), fields[1], fields[2]))
    names, sizes = {}, {}
    for index, (address, kind, symbol) in enumerate(rows):
        if kind in ("T", "t") and symbol != "__mh_execute_header":
            names[address] = symbol
            limit = rows[index + 1][0] if index + 1 < len(rows) else address
            sizes[symbol] = max(4, limit - address)
    if "_main" not in sizes:
        raise ValueError("Missing entry point in the Mach-O symbol table")
    return names, sizes


def decode_trace(text, names):
    """Sort the collector's hash table entries by first use, rejecting partial data."""
    header, *lines = text.splitlines()
    count = int(header)
    if not count or len(lines) != count:
        raise ValueError("Incomplete instrumentation data")
    entries = {}
    for line in lines:
        address, frequency, position = line.split()
        pc, calls, index = int(address, 16), int(frequency), int(position)
        if not 0 <= index < count or index in entries or calls < 1:
            raise ValueError("Invalid instrumentation data")
        entries[index] = (names.get(pc), calls)
    trace = {}
    for index in range(count):
        name, calls = entries[index]
        if name is not None:
            trace[name] = trace.get(name, 0) + calls
    if "_main" not in trace:
        raise ValueError("The trace has no CLI entry point")
    return trace


def compact_pages(blocks, address, page_size, weight):
    """Minimize weighted page touches without splitting a common-use block."""
    # A permutation keeps all other blocks at their original addresses. For
    # partial pages we still have to account for their outside neighbors.
    def boundaries():
        starts, prefix, suffix = [], [], [0] * (len(blocks) + 1)
        offset, seen = address % page_size, 0
        for mask, size, _ in blocks:
            starts.append(offset)
            prefix.append(seen)
            seen = seen | mask if offset + size < page_size else mask
            offset = (offset + size) % page_size
            if not offset:
                seen = 0
        for i in reversed(range(len(blocks))):
            if starts[i]:
                mask, size, _ = blocks[i]
                suffix[i] = mask | (suffix[i + 1] if starts[i] + size < page_size else 0)
        return starts, prefix, suffix

    def score(items, offset, seen, tail):
        total = 0
        for mask, size, _ in items:
            seen |= mask
            offset += size
            if offset >= page_size:
                pages, offset = divmod(offset, page_size)
                total += weight(seen) + (pages - 1) * weight(mask)
                seen = mask if offset else 0
        return total + (weight(seen | tail) if offset else 0)

    # Pin the entry block. Limit the search to rotations and reversals of
    # short runs so profiling remains cheap even with thousands of symbols.
    indexes = range(1, len(blocks) - 1)
    starts, prefix, suffix = boundaries()
    for sweep in range(4):
        changed = False
        for i in (reversed(indexes) if sweep % 2 else indexes):
            best, replacement = 0, None
            for end in range(i + 2, min(i + 12, len(blocks)) + 1):
                window = blocks[i:end]
                context = starts[i], prefix[i], suffix[end]
                original = score(window, *context)
                for option in (window[1:] + window[:1], window[-1:] + window[:-1], window[::-1]):
                    gain = original - score(option, *context)
                    if gain > best + 1e-8:
                        best, replacement = gain, option
            if replacement:
                blocks[i:i + len(replacement)] = replacement
                starts, prefix, suffix = boundaries()
                changed = True
        if not changed:
            break
    return [name for _, _, names in blocks for name in names]


def page_order(profiles, sizes, address, page_size, *, compact=False):
    """Use one bit per application to encode the demand for each function."""
    categories = Counter(group for group, _ in profiles)
    masks, signatures = defaultdict(int), defaultdict(int)
    positions = defaultdict(list)
    frequencies = Counter()
    for index, (group, calls) in enumerate(profiles):
        masks[group] |= 1 << index
        for pos, (symbol, count) in enumerate(calls.items()):
            if symbol in sizes:
                signatures[symbol] |= 1 << index
                positions[symbol].append(pos)
                frequencies[symbol] += log2(count + 1)
    if not profiles or signatures["_main"] != (1 << len(profiles)) - 1:
        raise ValueError("Each training run must visit the entry point")

    @lru_cache(maxsize=65536)
    def weight(bits):
        return sum(WEIGHTS[name] * bin(bits & mask).count("1") / categories[name]
                   for name, mask in masks.items())

    # Group functions with identical signatures, ordering each group roughly
    # by first use. Functions that disappear after optimization are omitted.
    groups = defaultdict(list)
    for symbol, signature in signatures.items():
        if symbol != "_main":
            groups[signature].append(symbol)
    for group in groups.values():
        group.sort(key=lambda name: (median(positions[name]), -frequencies[name], name))

    previous = occupants = signatures["_main"]
    offset = (address + sizes["_main"]) % page_size
    blocks = [(previous, sizes["_main"], ["_main"])]
    while groups:
        def cost(signature):
            # Count runs that need one of the neighboring groups but not both.
            # Prefer candidates that also overlap the unfinished page.
            distance = weight(previous ^ signature)
            if offset:
                distance += 1.5 * weight(occupants ^ signature)
            return distance, -weight(signature), signature

        previous = min(groups, key=cost)
        members = groups.pop(previous)
        size = sum(sizes[name] for name in members)
        if previous == blocks[0][0]:
            # Functions reached by every application share the entry block.
            blocks[0] = (previous, size + sizes["_main"], ["_main", *members])
        else:
            blocks.append((previous, size, members))
        offset += size
        occupants = previous if offset >= page_size else occupants | previous
        offset %= page_size
    if compact:
        return compact_pages(blocks, address, page_size, weight)
    return [name for _, _, names in blocks for name in names]
