# author: Walter Linhares
# created: 2026-09-05
# modified: 2026-12-27

from pathlib import Path
import urllib.request

UNICODE_VERSION = "16.0.0"
BASE_URL = f"https://www.unicode.org/Public/{UNICODE_VERSION}/ucd"

UCD_FILES = {
    "GraphemeBreakProperty.txt": f"{BASE_URL}/auxiliary/GraphemeBreakProperty.txt",
    "emoji-data.txt": f"{BASE_URL}/emoji/emoji-data.txt",
    "DerivedCoreProperties.txt": f"{BASE_URL}/DerivedCoreProperties.txt",
    "EastAsianWidth.txt": f"{BASE_URL}/EastAsianWidth.txt",
    "DerivedGeneralCategory.txt": f"{BASE_URL}/extracted/DerivedGeneralCategory.txt",
    "GraphemeBreakTest.txt": f"{BASE_URL}/auxiliary/GraphemeBreakTest.txt",
}

GBP_MAP = {
    "Other": 0,
    "CR": 1,
    "LF": 2,
    "Control": 3,
    "Extend": 4,
    "ZWJ": 5,
    "Regional_Indicator": 6,
    "Prepend": 7,
    "SpacingMark": 8,
    "L": 9,
    "V": 10,
    "T": 11,
    "LV": 12,
    "LVT": 13,
}

INCB_MAP = {
    "Consonant": 1,
    "Extend": 2,
    "Linker": 3,
}

GBP_NAMES = [
    "GBP_OTHER",
    "GBP_CR",
    "GBP_LF",
    "GBP_CONTROL",
    "GBP_EXTEND",
    "GBP_ZWJ",
    "GBP_REGIONAL_INDICATOR",
    "GBP_PREPEND",
    "GBP_SPACING_MARK",
    "GBP_L",
    "GBP_V",
    "GBP_T",
    "GBP_LV",
    "GBP_LVT",
]

INCB_NAMES = [
    "INCB_NONE",
    "INCB_CONSONANT",
    "INCB_EXTEND",
    "INCB_LINKER",
]

MAX_CP = 0x10FFFF


def fetch_ucd_files(cache_dir: Path) -> dict[str, Path]:
    cache_dir.mkdir(parents=True, exist_ok=True)
    paths: dict[str, Path] = {}
    for name, url in UCD_FILES.items():
        dst = cache_dir / name
        if not dst.exists():
            print(f"Downloading {url} -> {dst}")
            req = urllib.request.Request(url, headers={"User-Agent": "novus-gen-ucd/1.0"})
            with urllib.request.urlopen(req, timeout=60) as resp:
                dst.write_bytes(resp.read())
        paths[name] = dst
    return paths


def parse_cp_range(token: str) -> tuple[int, int]:
    if ".." in token:
        lo, hi = token.split("..", 1)
        return int(lo, 16), int(hi, 16)
    val = int(token, 16)
    return val, val


def iter_ucd_lines(path: Path):
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        parts = [p.strip() for p in line.split(";")]
        yield parts


def build_codepoint_table(paths: dict[str, Path]):
    total = MAX_CP + 1
    gbp = [0] * total
    incb = [0] * total
    ext_pict = [0] * total
    emoji_pres = [0] * total
    eaw_wide = [0] * total
    gc_zero = [0] * total

    for parts in iter_ucd_lines(paths["GraphemeBreakProperty.txt"]):
        lo, hi = parse_cp_range(parts[0])
        val = GBP_MAP[parts[1]]
        for cp in range(lo, hi + 1):
            gbp[cp] = val

    for parts in iter_ucd_lines(paths["emoji-data.txt"]):
        prop = parts[1]
        if prop not in ("Extended_Pictographic", "Emoji_Presentation"):
            continue
        lo, hi = parse_cp_range(parts[0])
        target = ext_pict if prop == "Extended_Pictographic" else emoji_pres
        for cp in range(lo, hi + 1):
            target[cp] = 1

    for parts in iter_ucd_lines(paths["DerivedCoreProperties.txt"]):
        if len(parts) >= 3 and parts[1] == "InCB":
            val = INCB_MAP.get(parts[2], 0)
            if val != 0:
                lo, hi = parse_cp_range(parts[0])
                for cp in range(lo, hi + 1):
                    incb[cp] = val

    for parts in iter_ucd_lines(paths["EastAsianWidth.txt"]):
        if parts[1] in ("W", "F"):
            lo, hi = parse_cp_range(parts[0])
            for cp in range(lo, hi + 1):
                eaw_wide[cp] = 1

    for parts in iter_ucd_lines(paths["DerivedGeneralCategory.txt"]):
        if parts[1] in ("Mn", "Me", "Cf", "Cc", "Cs"):
            lo, hi = parse_cp_range(parts[0])
            for cp in range(lo, hi + 1):
                gc_zero[cp] = 1

    width = [1] * total
    for cp in range(total):
        is_c0_c1 = (0x00 <= cp <= 0x1F) or (0x7F <= cp <= 0x9F)
        is_hangul_jamo_trail = (0x1160 <= cp <= 0x11FF) or (0xD7B0 <= cp <= 0xD7FF)
        if cp == 0x00AD:
            width[cp] = 1
        elif is_c0_c1 or gc_zero[cp] or is_hangul_jamo_trail:
            width[cp] = 0
        elif eaw_wide[cp] or emoji_pres[cp]:
            width[cp] = 2
        else:
            width[cp] = 1

    tuple_to_idx: dict[tuple[int, int, int, int, int], int] = {}
    unique_tuples: list[tuple[int, int, int, int, int]] = []
    cp_prop_idx = [0] * total
    for cp in range(total):
        key = (gbp[cp], incb[cp], ext_pict[cp], emoji_pres[cp], width[cp])
        idx = tuple_to_idx.get(key)
        if idx is None:
            idx = len(unique_tuples)
            tuple_to_idx[key] = idx
            unique_tuples.append(key)
        cp_prop_idx[cp] = idx

    assert len(unique_tuples) <= 256, f"Too many unique UCD tuples: {len(unique_tuples)}"
    return unique_tuples, cp_prop_idx


def compress_two_stage(cp_prop_idx: list[int]):
    best = None
    for shift in (6, 7, 8):
        block_size = 1 << shift
        assert len(cp_prop_idx) % block_size == 0
        block_map: dict[tuple[int, ...], int] = {}
        stage2: list[int] = []
        stage1: list[int] = []
        for off in range(0, len(cp_prop_idx), block_size):
            blk = tuple(cp_prop_idx[off : off + block_size])
            idx = block_map.get(blk)
            if idx is None:
                idx = len(block_map)
                block_map[blk] = idx
                stage2.extend(blk)
            stage1.append(idx)
        s1_bytes = len(stage1) * (1 if len(block_map) <= 256 else 2)
        total_bytes = s1_bytes + len(stage2)
        cand = (total_bytes, shift, block_size, len(block_map), stage1, stage2)
        if best is None or cand[0] < best[0]:
            best = cand
    assert best is not None
    return best


def format_array_lines(values: list[int], fmt: str, indent: str = "    ", max_col: int = 100):
    lines: list[str] = []
    cur = indent
    for val in values:
        item = fmt.format(val) + ","
        if cur == indent:
            cur += item
        elif len(cur) + 1 + len(item) <= max_col:
            cur += " " + item
        else:
            lines.append(cur)
            cur = indent + item
    if cur != indent:
        lines.append(cur)
    return lines


def write_ucd_tables(repo_root: Path, unique_tuples, cp_prop_idx):
    total_bytes, shift, block_size, n_blocks, stage1, stage2 = compress_two_stage(cp_prop_idx)
    s1_type = "uint8_t" if n_blocks <= 256 else "uint16_t"
    print(
        f"UCD stats: {len(unique_tuples)} unique prop tuples, "
        f"block_size={block_size}, unique_blocks={n_blocks}, total={total_bytes} bytes"
    )

    header_path = repo_root / "src/text/src/ucd_tables.h"
    source_path = repo_root / "src/text/src/ucd_tables.c"
    header_path.parent.mkdir(parents=True, exist_ok=True)

    header = """#pragma once

#include <stdint.h>

typedef enum : uint8_t {
    GBP_OTHER = 0,
    GBP_CR,
    GBP_LF,
    GBP_CONTROL,
    GBP_EXTEND,
    GBP_ZWJ,
    GBP_REGIONAL_INDICATOR,
    GBP_PREPEND,
    GBP_SPACING_MARK,
    GBP_L,
    GBP_V,
    GBP_T,
    GBP_LV,
    GBP_LVT,
} GraphemeBreakProp;

typedef enum : uint8_t {
    INCB_NONE = 0,
    INCB_CONSONANT,
    INCB_EXTEND,
    INCB_LINKER,
} IncbProp;

typedef struct {
    GraphemeBreakProp gbp;
    IncbProp incb;
    uint8_t base_width;
    bool is_extended_pictographic;
    bool has_emoji_presentation;
} UcdProps;

UcdProps ucd_lookup(uint32_t codepoint);
"""
    header_path.write_text(header, encoding="utf-8")

    src_lines: list[str] = [
        '#include "ucd_tables.h"',
        "",
        "constexpr uint32_t UCD_MAX_CP = 0x10FFFFU;",
        f"constexpr uint32_t UCD_BLOCK_SHIFT = {shift}U;",
        f"constexpr uint32_t UCD_BLOCK_SIZE = {block_size}U;",
        f"constexpr uint32_t UCD_BLOCK_MASK = {block_size - 1}U;",
        "",
        f"static const UcdProps UCD_PROPS[{len(unique_tuples)}] = {{",
    ]
    for g, ic, ep, em, w in unique_tuples:
        ep_s = "true" if ep else "false"
        em_s = "true" if em else "false"
        src_lines.append("    {")
        src_lines.append(f"        .gbp = {GBP_NAMES[g]},")
        src_lines.append(f"        .incb = {INCB_NAMES[ic]},")
        src_lines.append(f"        .base_width = {w},")
        src_lines.append(f"        .is_extended_pictographic = {ep_s},")
        src_lines.append(f"        .has_emoji_presentation = {em_s},")
        src_lines.append("    },")
    src_lines.append("};")
    src_lines.append("")
    src_lines.append(f"static const {s1_type} UCD_STAGE1[{len(stage1)}] = {{")
    src_lines.extend(format_array_lines(stage1, "{}"))
    src_lines.append("};")
    src_lines.append("")
    src_lines.append(f"static const uint8_t UCD_STAGE2[{len(stage2)}] = {{")
    src_lines.extend(format_array_lines(stage2, "{}"))
    src_lines.append("};")
    src_lines.append("")
    src_lines.extend(
        [
            "UcdProps ucd_lookup(uint32_t codepoint) {",
            "    if (codepoint > UCD_MAX_CP) {",
            "        return (UcdProps){",
            "            .gbp = GBP_OTHER,",
            "            .incb = INCB_NONE,",
            "            .base_width = 1,",
            "            .is_extended_pictographic = false,",
            "            .has_emoji_presentation = false,",
            "        };",
            "    }",
            "    uint32_t blk = UCD_STAGE1[codepoint >> UCD_BLOCK_SHIFT];",
            "    uint32_t idx = blk * UCD_BLOCK_SIZE + (codepoint & UCD_BLOCK_MASK);",
            "    return UCD_PROPS[UCD_STAGE2[idx]];",
            "}",
            "",
        ]
    )
    source_path.write_text("\n".join(src_lines), encoding="utf-8")


def write_grapheme_test_cases(repo_root: Path, test_file: Path):
    all_bytes: list[int] = []
    all_breaks: list[int] = []
    cases: list[tuple[int, int, int, int]] = []

    for raw in test_file.read_text(encoding="utf-8").splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        tokens = line.split()
        assert tokens[0] == "÷" and tokens[-1] == "÷"
        buf = bytearray()
        breaks: list[int] = [0]
        i = 1
        while i < len(tokens):
            cp = int(tokens[i], 16)
            assert not (0xD800 <= cp <= 0xDFFF)
            buf.extend(chr(cp).encode("utf-8"))
            sep = tokens[i + 1]
            assert sep in ("÷", "×")
            if sep == "÷":
                breaks.append(len(buf))
            i += 2

        bytes_off = len(all_bytes)
        bytes_len = len(buf)
        breaks_off = len(all_breaks)
        break_count = len(breaks)
        all_bytes.extend(buf)
        all_breaks.extend(breaks)
        cases.append((bytes_off, bytes_len, breaks_off, break_count))

    out_path = repo_root / "tests/unit/ucd_grapheme_test_cases.h"
    out_path.parent.mkdir(parents=True, exist_ok=True)
    lines: list[str] = [
        "#pragma once",
        "",
        "#include <stdint.h>",
        "",
        "typedef struct {",
        "    uint32_t bytes_off;",
        "    uint16_t bytes_len;",
        "    uint16_t breaks_off;",
        "    uint8_t break_count;",
        "} UcdGraphemeCase;",
        "",
        f"static const uint8_t UCD_TEST_BYTES[{len(all_bytes)}] = {{",
    ]
    lines.extend(format_array_lines(all_bytes, "0x{:02X}"))
    lines.append("};")
    lines.append("")
    lines.append(f"static const uint16_t UCD_TEST_BREAKS[{len(all_breaks)}] = {{")
    lines.extend(format_array_lines(all_breaks, "{}"))
    lines.append("};")
    lines.append("")
    lines.append(f"static const UcdGraphemeCase UCD_GRAPHEME_CASES[{len(cases)}] = {{")
    for boff, blen, kroff, krcnt in cases:
        lines.append(f"    {{ {boff}U, {blen}U, {kroff}U, {krcnt}U }},")
    lines.append("};")
    lines.append("")
    out_path.write_text("\n".join(lines), encoding="utf-8")
    print(f"Generated {len(cases)} GraphemeBreakTest cases ({len(all_bytes)} bytes)")


def main():
    repo_root = Path(__file__).resolve().parent.parent
    cache_dir = repo_root / "build/ucd_cache"
    paths = fetch_ucd_files(cache_dir)
    unique_tuples, cp_prop_idx = build_codepoint_table(paths)
    write_ucd_tables(repo_root, unique_tuples, cp_prop_idx)
    write_grapheme_test_cases(repo_root, paths["GraphemeBreakTest.txt"])


if __name__ == "__main__":
    main()
