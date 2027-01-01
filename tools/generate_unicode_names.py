"""Build a sorted Unicode name index using Python's Unicode database."""

import sys
import unicodedata


def generate(out):
    names = []
    cjk_ranges = []
    for cp in range(0x110000):
        name = unicodedata.name(chr(cp), None)
        if name is None:
            continue
        # The bulk of the database consists of algorithmic CJK names.
        if name == f"CJK UNIFIED IDEOGRAPH-{cp:X}":
            if cjk_ranges and cp == cjk_ranges[-1][1] + 1:
                cjk_ranges[-1][1] = cp
            else:
                cjk_ranges.append([cp, cp])
        else:
            names.append((name, cp))
    names.sort()

    # Offsets into one string avoid a pointer relocation per name.
    print(f"// Generated from Unicode {unicodedata.unidata_version}", file=out)
    print(f"constexpr size_t kMaxName = {max(len(n) for n, _ in names)};", file=out)
    print("constexpr CodePointRange kCJKRanges[] = {", file=out)
    for first, last in cjk_ranges:
        print(f"  {{{first}, {last}}},", file=out)
    print("};\nconstexpr char kNames[] =", file=out)
    for name, _ in names:
        print(f'"{name}\\0"', file=out)
    print(";\nconstexpr NameEntry kIndex[] = {", file=out)
    offset = 0
    for name, cp in names:
        print(f"  {{{offset}, {cp}}},", file=out)
        offset += len(name) + 1
    print("};", file=out)


if __name__ == "__main__":
    with open(sys.argv[1], "w", encoding="ascii") as output:
        generate(output)
