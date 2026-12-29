"""Regenerate rockjs identifier ranges from Unicode 17.0.0 DerivedCoreProperties.txt."""
import argparse
import hashlib
from pathlib import Path


def codepoints(data):
    groups = {"ID_Start": set(), "ID_Continue": set()}
    for line in data.splitlines():
        record = line.partition("#")[0].strip().split(";")
        if len(record) != 2 or record[1].strip() not in groups:
            continue
        bounds = record[0].strip().split("..")
        start, end = int(bounds[0], 16), int(bounds[-1], 16)
        groups[record[1].strip()].update(range(max(128, start), end + 1))
    return groups


def ranges(points):
    result = []
    for point in sorted(points):
        if result and result[-1][1] + 1 == point:
            result[-1][1] = point
        else:
            result.append([point, point])
    return result


def generate(source):
    raw = source.read_bytes()
    if hashlib.sha256(raw).hexdigest() != "24c7fed1195c482faaefd5c1e7eb821c5ee1fb6de07ecdbaa64b56a99da22c08":
        raise ValueError("expected the Unicode 17.0.0 DerivedCoreProperties.txt release")
    groups = codepoints(raw.decode())
    out = ["// Unicode 17.0.0 DerivedCoreProperties.txt. See LICENSES/Unicode.txt.",
           "#pragma once", "#include <algorithm>", "#include <cstdint>", "namespace rockjs {",
           "struct IdentifierRange { uint32_t first, last; };"]
    for name, points in [("identifierStarts", groups["ID_Start"]),
                         ("identifierExtensions", groups["ID_Continue"] - groups["ID_Start"])]:
        out.append("inline constexpr IdentifierRange " + name + "[] = {")
        entries = [f"{{0x{a:X}, 0x{b:X}}}" for a, b in ranges(points)]
        for index in range(0, len(entries), 5):
            out.append("    " + ", ".join(entries[index:index+5]) + ",")
        out.append("};")
    out.extend(["template<size_t N> bool containsCodepoint(const IdentifierRange (&ranges)[N], uint32_t cp) {",
                "    auto it=std::lower_bound(ranges,ranges+N,cp,[](IdentifierRange r,uint32_t v){return r.last<v;});",
                "    return it!=ranges+N && it->first<=cp;", "}", "} // namespace rockjs"])
    return "\n".join(out) + "\n"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    args.output.write_text(generate(args.source))
