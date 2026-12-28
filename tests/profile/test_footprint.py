"""Block trace reader and cache model. Run from the test scratch folder."""
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import footprint_report as fp


def record(tag, a, b, c, words=()):
    return tag + struct.pack(f"<3I{len(words)}I", a, b, c, *words)


def make(path, vblanks, blocks, compiles=0, pieces=1):
    """blocks: pc -> (code address, bytes, guest instructions). Physical = virtual."""
    data = record(b"XPTR", 1, 7, len(vblanks))
    total = 0
    for i, pcs in enumerate(vblanks):
        step = max(len(pcs) // pieces, 1)
        parts = [pcs[j:j + step] for j in range(0, len(pcs), step)] or [[]]
        for j, part in enumerate(parts):
            data += record(b"SEG ", 100 + i, len(part), int(j == len(parts) - 1), part)
        total += len(pcs)
    rows = []
    for pc, (code, size, ops) in blocks.items():
        rows += [pc, code, code, code + size - 1, size, ops]
    data += record(b"BLK ", len(blocks), 0, 0, rows)
    data += record(b"END ", total, compiles, 0)
    path.write_bytes(data)
    return data


def run(path):
    trace = fp.parse(path)
    trace["disc"] = ""
    return fp.analyse(trace)


def expect_error(data, text):
    path = Path("bad.trc")
    path.write_bytes(data)
    try:
        fp.parse(path)
    except ValueError as error:
        assert text in str(error), error
    else:
        raise AssertionError(f"accepted a trace that should fail: {text}")


# Two one-line blocks, entered in turn. Pieces of a vblank join up.
base = 0x10000
blocks = {0x80010000: (base, 20, 2), 0x80010100: (base + 64, 30, 3), 0x80010200: (base + 4096, 8, 1)}
good = make(Path("small.trc"), [[0x80010000, 0x80010100] * 50] * 3, blocks, pieces=4)
r = run(Path("small.trc"))
assert [row["entries"] for row in r["rows"]] == [100, 100, 100]
assert r["rows"][0] == dict(vsync=100, entries=100, lost=False, blocks=2, unknown=0, code=50,
                            lines=2, pages=1, ops=5, fetched=100)
assert r["table"] == 3 and r["run_blocks"] == 2 and r["run_bytes"] == 50 and r["run_ops"] == 5
assert r["cover"][0.5] == 20 and r["cover"][0.9] == 50
# After the first vblank everything is cached in every layout.
for key, _ in fp.SCENARIOS:
    assert r["sims"][key][1:] == (0, 0, 0), (key, r["sims"][key])
assert r["sims"]["real"][0] == 100

# Damaged files are rejected.
expect_error(good[:-16], "cut short")
expect_error(good[:-4], "cut short")
expect_error(good[:-3], "not a block trace")
expect_error(good + record(b"END ", 0, 0, 0), "after the end")
expect_error(good.replace(b"XPTR", b"XPTS"), "version 1")
expect_error(good[:16] + record(b"JUNK", 0, 0, 0), "unknown record")
wrong = bytearray(good)
wrong[-12:-8] = struct.pack("<I", 299)
expect_error(bytes(wrong), "entry count")

# Five one-line blocks a page apart share one instruction cache set, which
# has four ways. Entered in turn, every entry misses it. They sit in
# separate L2 sets, so the L2 cache holds them all.
pcs = [0x80020000 + 0x100 * i for i in range(5)]
blocks = {pc: (base + 4096 * i, 16, 4) for i, pc in enumerate(pcs)}
make(Path("conflict.trc"), [pcs * 40] * 3, blocks)
r = run(Path("conflict.trc"))
assert r["sims"]["real"] == (200, 200, 0, 0), r["sims"]["real"]
# Packed together they fit in three lines of one set each.
assert r["sims"]["packed"] == (200, 0, 0, 0), r["sims"]["packed"]
assert r["rows"][0]["pages"] == 5 and r["rows"][0]["lines"] == 5 and r["span"] == 4096 * 4

# The same five blocks 32 KiB apart also share one set of a four-way
# 128 KiB L2 cache, but two sets of an eight-way one.
blocks = {pc: (base + 32768 * i, 16, 4) for i, pc in enumerate(pcs)}
make(Path("l2.trc"), [pcs * 40] * 3, blocks)
r = run(Path("l2.trc"))
assert r["sims"]["real"] == (200, 200, 0, 200), r["sims"]["real"]

# A block that re-enters itself costs fetches but no misses, and an entry
# to a PC with no compiled block is counted apart.
blocks = {0x80030000: (base, 100, 10)}
make(Path("self.trc"), [[0x80030000] * 9 + [0x80039999]] * 2, blocks, compiles=2)
r = run(Path("self.trc"))
assert r["rows"][1]["unknown"] == 1 and r["rows"][1]["blocks"] == 2 and r["rows"][1]["lines"] == 4
assert r["sims"]["real"] == (36, 0, 0, 0) and r["compiles"] == 2
assert any("compiled while tracing" in line for line in fp.warnings(r))

# The trace written by the recorder test decodes.
recorded = Path("trace.trc")
if recorded.exists():
    r = run(recorded)
    assert len(r["rows"]) == 8 and r["lost"] == 1 and r["compiles"] == 1 and r["table"] == 3
    assert r["rows"][0]["entries"] == 3000 and r["rows"][2]["lost"]
print("Footprint report checks passed")
