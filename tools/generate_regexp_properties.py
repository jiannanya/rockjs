"""Generate ECMAScript RegExp code-point properties from the Unicode 17.0.0 UCD."""
import argparse
from collections import defaultdict
from pathlib import Path


UNICODE_MAX = 0x10FFFF
BINARY_PROPERTIES = """
    ASCII ASCII_Hex_Digit Alphabetic Any Assigned Bidi_Control Bidi_Mirrored
    Case_Ignorable Cased Changes_When_Casefolded Changes_When_Casemapped
    Changes_When_Lowercased Changes_When_NFKC_Casefolded Changes_When_Titlecased
    Changes_When_Uppercased Dash Default_Ignorable_Code_Point Deprecated Diacritic
    Emoji Emoji_Component Emoji_Modifier Emoji_Modifier_Base Emoji_Presentation
    Extended_Pictographic Extender Grapheme_Base Grapheme_Extend Hex_Digit
    IDS_Binary_Operator IDS_Trinary_Operator ID_Continue ID_Start Ideographic
    Join_Control Logical_Order_Exception Lowercase Math Noncharacter_Code_Point
    Pattern_Syntax Pattern_White_Space Quotation_Mark Radical Regional_Indicator
    Sentence_Terminal Soft_Dotted Terminal_Punctuation Unified_Ideograph
    Uppercase Variation_Selector White_Space XID_Continue XID_Start
""".split()


def records(path):
    with path.open(encoding="utf-8") as data:
        for line in data:
            content = line.partition("#")[0].strip()
            if content:
                yield [part.strip() for part in content.split(";")]


def intervals(path):
    for code, value, *_ in records(path):
        first, separator, last = code.partition("..")
        lo = int(first, 16)
        yield value, (lo, int(last, 16) if separator else lo)


def merge(ranges):
    output = []
    for first, last in sorted(ranges):
        if output and first <= output[-1][1] + 1:
            output[-1] = output[-1][0], max(last, output[-1][1])
        else:
            output.append((first, last))
    return tuple(output)


def difference(ranges, excluded):
    index = 0
    for first, last in ranges:
        while index < len(excluded) and excluded[index][1] < first:
            index += 1
        cursor, start = index, first
        while cursor < len(excluded) and excluded[cursor][0] <= last:
            lower, upper = excluded[cursor]
            if lower > start:
                yield start, lower - 1
            start = max(start, upper + 1)
            if start > last:
                break
            cursor += 1
        if start <= last:
            yield start, last


def canonical_aliases(root, name):
    return {row[1]: row[1:] for row in records(root / "PropertyValueAliases.txt")
            if row[0] == name}


def categories(root):
    data = defaultdict(list)
    for category, bounds in intervals(root / "DerivedGeneralCategory.txt"):
        data[category].append(bounds)
    for initial in "CLMNPSZ":
        data[initial] = [bounds for category, ranges in data.items()
                         if len(category) == 2 and category[0] == initial
                         for bounds in ranges]
    data["LC"] = data["Ll"] + data["Lu"] + data["Lt"]
    return data


def scripts(root, aliases):
    by_name = {name: code for code, names in aliases.items() for name in names}
    primary = {code: [] for code in aliases}
    for name, bounds in intervals(root / "Scripts.txt"):
        primary[by_name[name]].append(bounds)
    primary["Zzzz"] = list(difference(((0, UNICODE_MAX),),
                                      merge(r for ranges in primary.values() for r in ranges)))
    overrides = list(intervals(root / "ScriptExtensions.txt"))
    explicit = merge(bounds for _, bounds in overrides)
    extension = {code: list(difference(merge(ranges), explicit))
                 for code, ranges in primary.items()}
    for names, bounds in overrides:
        for code in names.split():
            extension[code].append(bounds)
    return primary, extension


def binary_properties(root, general_categories):
    data = defaultdict(list)
    for file in ("DerivedCoreProperties.txt", "PropList.txt", "DerivedNormalizationProps.txt",
                 "DerivedBinaryProperties.txt", "emoji-data.txt"):
        for name, bounds in intervals(root / file):
            if name in BINARY_PROPERTIES:
                data[name].append(bounds)
    data["Any"] = [(0, UNICODE_MAX)]
    data["ASCII"] = [(0, 127)]
    data["Assigned"] = list(difference(((0, UNICODE_MAX),), merge(general_categories["Cn"])))
    if missing := set(BINARY_PROPERTIES) - set(data):
        raise ValueError(f"Missing binary property data {sorted(missing)}")
    return data


def string_properties(root):
    ranges, strings = defaultdict(list), defaultdict(list)
    for file in ("emoji-sequences.txt", "emoji-zwj-sequences.txt"):
        for codes, name, *_ in records(root / file):
            if ".." in codes:
                lo, hi = codes.split("..")
                ranges[name].append((int(lo, 16), int(hi, 16)))
            else:
                units = tuple(int(value, 16) for value in codes.split())
                if len(units) == 1:
                    ranges[name].append((units[0], units[0]))
                else:
                    strings[name].append(units)
    return ranges, strings


def append_integer(output, value):
    while value >= 128:
        output.append((value & 127) | 128)
        value >>= 7
    output.append(value)


def generate(root):
    if not (root / "DerivedCoreProperties.txt").read_text(encoding="utf-8").startswith(
            "# DerivedCoreProperties-17.0.0.txt"):
        raise ValueError("use the Unicode 17.0.0 UCD files")
    gc_data = categories(root)
    gc_aliases = canonical_aliases(root, "gc")
    script_aliases = canonical_aliases(root, "sc")
    script_data, extension_data = scripts(root, script_aliases)
    binary_data = binary_properties(root, gc_data)
    binary_aliases = {row[1]: row for row in records(root / "PropertyAliases.txt")
                      if row[1] in binary_data}
    binary_aliases["White_Space"].remove("WSpace")
    binary_aliases.update({name: [name] for name in ("Any", "ASCII", "Assigned")})
    if set(binary_aliases) != set(binary_data):
        raise ValueError("missing ECMAScript binary property aliases")

    encoded, entries, spans = [], {}, []

    def span(points):
        points = merge(points)
        if points not in entries:
            entries[points] = len(spans)
            spans.append((len(encoded), len(points)))
            previous = 0
            for first, last in points:
                append_integer(encoded, first - previous)
                append_integer(encoded, last - first)
                previous = last + 1
        return entries[points]

    def aliases(data, names):
        return sorted((name, span(data[code])) for code in sorted(names) for name in names[code])

    category_rows = aliases(gc_data, gc_aliases)
    binary_rows = aliases(binary_data, binary_aliases)
    script_rows = sorted(
        (name, span(script_data[code]), span(extension_data[code]))
        for code in sorted(script_aliases) for name in script_aliases[code])
    emoji_points, emoji_strings = string_properties(root)
    emoji_rows, sequences = [], []
    for name in sorted(emoji_points.keys() | emoji_strings.keys()):
        points = span(emoji_points[name])
        words = sorted(set(emoji_strings[name]))
        emoji_rows.append((name, points, len(sequences), len(words)))
        for word in words:
            append_integer(sequences, len(word))
            for point in word:
                append_integer(sequences, point)
    if len(encoded) > 65535 or len(spans) > 65535 or len(sequences) > 65535:
        raise ValueError("generated properties exceed the table index width")
    print("// Generated by tools/generate_regexp_properties.py from the Unicode 17.0.0 UCD.")
    print("// See LICENSES/Unicode.txt.")
    print("constexpr uint8_t propertyRanges[] = {")
    for first in range(0, len(encoded), 18):
        print("    " + ", ".join(f"{byte}" for byte in encoded[first:first + 18]) + ",")
    print("};\nconstexpr RangeSlice propertySlices[] = {")
    for first in range(0, len(spans), 6):
        print("    " + ", ".join(f"{{{start}, {n}}}" for start, n in spans[first:first + 6]) + ",")
    print("};")
    for table, rows in (("generalCategoryAliases", category_rows), ("binaryPropertyAliases", binary_rows)):
        print(f"constexpr Alias {table}[] = {{")
        for name, identifier in rows:
            print(f'    {{u"{name}", {identifier}}},')
        print("};")
    print("constexpr ScriptAlias scriptAliases[] = {")
    for name, primary, extension in script_rows:
        print(f'    {{u"{name}", {primary}, {extension}}},')
    print("};\nconstexpr uint8_t emojiSequences[] = {")
    for first in range(0, len(sequences), 18):
        print("    " + ", ".join(f"{byte}" for byte in sequences[first:first + 18]) + ",")
    print("};\nconstexpr StringProperty emojiProperties[] = {")
    for name, points, start, count in emoji_rows:
        print(f'    {{u"{name}", {points}, {start}, {count}}},')
    print("};")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ucd_directory", type=Path)
    args = parser.parse_args()
    generate(args.ucd_directory)


if __name__ == "__main__":
    main()
