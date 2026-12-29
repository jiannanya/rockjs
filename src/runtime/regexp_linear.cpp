#include "runtime/regexp.hpp"
#include <algorithm>

namespace rockjs {
namespace {
using Op = Regex::Op;

bool latin1Dot(unsigned char byte, uint8_t flags) {
    return (flags & Regex::DotAll) || (byte != '\n' && byte != '\r');
}
bool byteInRange(unsigned char byte, uint32_t range) {
    return unsigned(byte) - uint8_t(range) < (range >> 8);
}

bool matchesLatin1Set(const Regex::Set &set, unsigned char byte) {
    return set.latin1Range ? byteInRange(byte, set.latin1Range) : set.ascii[byte];
}

std::bitset<256> acceptedBytes(Op op, const Regex::Inst &inst, std::span<const Regex::Set> sets) {
    if (op == Op::Set)
        return sets[inst.a].ascii;
    std::bitset<256> bytes;
    if (op == Op::Char) {
        if (unsigned(inst.a) < 256)
            bytes.set(unsigned(inst.a));
    } else {
        bytes.set();
        if (!(inst.modes & Regex::DotAll)) {
            bytes.reset('\n');
            bytes.reset('\r');
        }
    }
    return bytes;
}
} // namespace

void Regex::prepareLinearLatin1() {
    auto &program = *automaton;
    if (program.code.size() > 64 || program.hasBackreferences)
        return;
    std::bitset<256> nextBytes;
    bool atEnd = true, mandatoryByte = false, hasRepeat = false;
    for (auto it = program.code.rbegin(); it != program.code.rend(); ++it) {
        const auto &ins = *it;
        if (ins.op == Op::Save || ins.op == Op::Match)
            continue;
        if (ins.modes & IgnoreCase)
            return;
        if (ins.op == Op::Repeat) {
            // Rewinding exposes a byte from the repetition. That byte cannot
            // start the required successor if the two classes are disjoint.
            if (!atEnd && (!mandatoryByte || (nextBytes & acceptedBytes(Op(ins.b), ins, program.sets)).any()))
                return;
            hasRepeat = true;
            mandatoryByte = false;
        } else if (ins.op == Op::Char || ins.op == Op::Set || ins.op == Op::Any) {
            nextBytes = acceptedBytes(ins.op, ins, program.sets);
            mandatoryByte = true;
        } else {
            return;
        }
        atEnd = false;
    }
    program.linearLatin1 = hasRepeat;
    if (!hasRepeat)
        return;
    std::bitset<256> prefix;
    for (size_t i = 0; i < program.code.size(); ++i) {
        const auto &ins = program.code[i];
        if (ins.op == Op::Repeat) {
            const auto repeated = acceptedBytes(Op(ins.b), ins, program.sets);
            // A later start in the same run either fails in the prefix or
            // reaches the same suffix at the end of the repetition.
            if ((prefix & ~repeated).none())
                program.linearPrefixRepeat = uint8_t(i);
            break;
        }
        if (ins.op != Op::Save)
            prefix |= acceptedBytes(ins.op, ins, program.sets);
    }
}

std::optional<RegexMatch> Regex::matchLinearLatin1(std::string_view input, size_t start, RegexScratch &scratch,
                                                   RegexCaptures captures, bool &finished) const {
    const auto &program = *automaton;
    const auto length = input.size();
    const bool keepCaptures = groups && captures != RegexCaptures::Ignore;
    auto &cells = scratch.cells;
    if (keepCaptures)
        cells.resize(2 * size_t(groups + 1));
    // Pathological searches use the general matcher's complete budget handling.
    constexpr size_t workLimit = 1 << 20;
    size_t work = 0;
    finished = true;
    const auto *prefixRepeat = program.linearPrefixRepeat == UINT8_MAX
                                   ? nullptr : &program.code[program.linearPrefixRepeat];
    auto byte = [&](size_t at) { return static_cast<unsigned char>(input[at]); };
    for (size_t begin = start; begin <= length; ++begin) {
        if (!sticky && program.filterFirst) {
            while (begin < length && !program.firstByte[byte(begin)]) {
                if ((++begin & (RegexScratch::pollInterval - 1)) == 0)
                    scratch.poll();
            }
            if (begin == length)
                break;
        }
        auto at = begin;
        auto nextBegin = begin + 1;
        for (const auto &ins : program.code) {
            if (++work > workLimit) {
                finished = false;
                return {};
            }
            if (ins.op == Op::Save) {
                if (keepCaptures)
                    cells[ins.a] = int(at);
                continue;
            }
            if (ins.op == Op::Match) {
                RegexMatch result{begin, at, {}};
                if (captures == RegexCaptures::Copy) {
                    result.captures.reserve(groups);
                    for (int i = 2; i <= groups * 2; i += 2)
                        result.captures.emplace_back(cells[i], cells[i + 1]);
                }
                return result;
            }
            if (ins.op == Op::Repeat) {
                const auto before = at;
                auto consume = [&](auto accepts) {
                    while (at < length) {
                        const auto end = scratch.interruptCheck
                                             ? at + std::min(RegexScratch::pollInterval, length - at) : length;
                        while (at < end && accepts(byte(at)))
                            ++at;
                        if (at < end)
                            break;
                        if (at < length)
                            scratch.poll();
                    }
                };
                const auto atom = Op(ins.b);
                if (atom == Op::Char) {
                    consume([&](unsigned char value) { return value == ins.a; });
                } else if (atom == Op::Set) {
                    const auto &set = program.sets[ins.a];
                    if (set.latin1Range)
                        consume([range = set.latin1Range](unsigned char value) { return byteInRange(value, range); });
                    else
                        consume([&](unsigned char value) { return set.ascii[value]; });
                } else if (ins.modes & DotAll) {
                    at = length;
                } else {
                    consume([&](unsigned char value) { return latin1Dot(value, ins.modes); });
                }
                if (&ins == prefixRepeat)
                    nextBegin = std::max(nextBegin, at);
                else
                    work += at - before;
                continue;
            }
            if (at == length)
                break;
            const auto current = byte(at);
            const bool matches = ins.op == Op::Char ? current == ins.a
                               : ins.op == Op::Set ? matchesLatin1Set(program.sets[ins.a], current)
                                                   : latin1Dot(current, ins.modes);
            if (!matches)
                break;
            ++at;
        }
        if (sticky)
            break;
        begin = nextBegin - 1;
        if ((begin & (RegexScratch::pollInterval - 1)) == 0)
            scratch.poll();
    }
    return {};
}
} // namespace rockjs
