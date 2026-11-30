#!/usr/bin/env python3
"""tools/xipmodel.py: QUINCE's timed frames through the XIP cache model.

make xip-model runs this (docs/XIPMODEL.md). Three steps:

    xipmodel.py layout SIM.map BOARD.map OUT.layout
        where each of SIMMER's kernel functions sits in the board's
        kernel, for tools/xipmodel.c's map=
    xipmodel.py run --root PECTIN_ROOT --jam QUINCE.JAM --pak PAK0.PAK
                    --plugin xipmodel.so --layout OUT.layout --work DIR
                    [--demo DEMO1] [--sram NAME[+NAME...]]...
        SIMMER with the plugin, QUINCE /TIMEDEMO DEMO on a fresh card;
        each --sram is another cache in the same run with those regions
        in SRAM (the names are report's)
    xipmodel.py report --root PECTIN_ROOT --jam QUINCE.JAM --work DIR
        the misses by data region and by function, and each cache's cost

The cost is cycles beyond a hit, at pectinos's tools/xiplayout.py prices
(SUGARTEST SPEED, unchained): a fill 70, a write-back 56. Those are the
model's, not the board's: the board chains a fill onto the one before it
at 41 when it's the next line and comes soon, so streamed data costs
less there than here.
"""
import argparse
import bisect
import collections
import hashlib
import os
import re
import shutil
import sys
import time

TPA = 0x20000000
FLASH_LO, FLASH_HI = 0x10000000, 0x10400000
SRAM_LO, SRAM_HI = 0x20000000, 0x20082000
PSRAM_LO, PSRAM_HI = 0x11000000, 0x11800000
FILL, WRITEBACK = 70, 56
# A jld or ld map line: address, symbol, object.
MAP_LINE = re.compile(r"0x([0-9a-f]{8})\s+(\S+)\s+(\S+)")
XIPMAP = re.compile(r"xipmap: (\S+) ([0-9a-f]{8}) (\d+)")


# ---- The kernel's layout --------------------------------------------------

def obj_key(path):
    """An object's path as both kernels' maps share it: build/kernel/task/
    task.jo and build/sim/kernel/task/task.o are both task/task."""
    p = re.sub(r"^(?:.*/)?build/(?:(?:sim|kern-[\w-]+)/)?", "", path)
    p = re.sub(r"^kernel/", "", p)
    return p.rsplit(".", 1)[0]


def read_map(lines, sram=False):
    """[(addr, name, object)] of a map's flash symbols, sorted; mapping
    symbols ($t, $d) and local labels left out. With sram, its SRAM
    symbols too: the kernel's SRAM code, which sits above the program."""
    syms = []
    for line in lines:
        m = MAP_LINE.match(line.strip())
        if not m:
            continue
        a, name = int(m.group(1), 16), m.group(2)
        here = FLASH_LO <= a < FLASH_HI or (sram and SRAM_LO <= a < SRAM_HI)
        if here and not name.startswith(("$", ".")):
            syms.append((a & ~1, name, obj_key(m.group(3))))
    syms.sort()
    return syms


def spans(syms):
    """{(name, object): (addr, size)}: a symbol runs to the next higher one."""
    out = {}
    for i, (a, name, obj) in enumerate(syms):
        nxt = next((b for b, _, _ in syms[i + 1:] if b > a), a + 4)
        out.setdefault((name, obj), (a, nxt - a))
    return out


def layout(sim_syms, board_syms):
    """[(simlo, simhi, boardlo)]: each SIMMER function the board has too,
    by name and object, at the board's address."""
    board = spans(board_syms)
    rows = []
    for key, (a, size) in sorted(spans(sim_syms).items(), key=lambda kv: kv[1][0]):
        if key in board:
            rows.append((a, a + size, board[key][0]))
    return rows


# ---- Where the data is -----------------------------------------------------

def read_regions(text):
    """[(lo, hi, name)] from the xipmap: lines, in the order printed: a
    later one wins where two overlap (lib/qxipmap.c)."""
    out = []
    for name, lo, size in XIPMAP.findall(text):
        lo, size = int(lo, 16), int(size)
        if name == "malloc" and lo == 0:
            continue
        out.append((lo, lo + size, group_of(name)))
    return out


def group_of(name):
    """The name a region is reported and --sram'd by: the hunk's unnamed
    blocks are mostly the world's polygons (gl_rsurf.c's glpoly_t), and
    the model cache holds the alias models."""
    if name.startswith("hunk:"):
        return "polygons" if name == "hunk:unknown" else name
    if name.startswith("cache:"):
        return "alias-models"
    return name


class Regions:
    def __init__(self, regions):
        self.regions = regions
        self.memo = {}
        # Below the hunk is the kernel's heap: QUINCE's PSRAM statics
        # (.pbss, lib/qproto.h's QPSRAM) and the kernel's own blocks.
        hunk = [lo for lo, _, name in regions if name.startswith("hunk:") or name == "polygons"]
        self.hunk_lo = min(hunk) if hunk else PSRAM_LO

    def name(self, addr):
        k = addr >> 6
        if k not in self.memo:
            a, best = k << 6, None
            for lo, hi, name in self.regions:
                if lo <= a < hi:
                    best = name
            self.memo[k] = best or ("kernel heap" if a < self.hunk_lo else "other")
        return self.memo[k]

    def ranges(self, group):
        """The PSRAM ranges of one group, those that touch joined. A range
        that a later region overlaps keeps the overlap: --sram is about
        the bytes, and a region printed over another's (a lump inside its
        hunk block) is named for both."""
        rs = sorted((lo, hi) for lo, hi, name in self.regions if name == group)
        if not rs:
            raise SystemExit("xipmodel: no region %r (report lists them)" % group)
        joined = [list(rs[0])]
        for lo, hi in rs[1:]:
            if lo <= joined[-1][1]:
                joined[-1][1] = max(joined[-1][1], hi)
            else:
                joined.append([lo, hi])
        return [tuple(r) for r in joined]


# ---- The program's functions ----------------------------------------------

class Functions:
    def __init__(self, program, kernel):
        """program: [(name, start, size)] at the TPA's offsets (the .JAM's
        table); kernel: [(addr, name, object)] (SIMMER's map)."""
        self.p = sorted((TPA + s, n.split(":")[-1]) for n, s, _ in program)
        self.ps = [a for a, _ in self.p]
        # The program's code ends at its last function's end; the kernel's
        # SRAM code (SIMMER's memcpy, the console's) is above it.
        self.end = max((TPA + s + size for _, s, size in program), default=TPA)
        self.k = kernel
        self.ks = [a for a, _, _ in kernel]

    def name(self, pc):
        if TPA <= pc < self.end:
            i = bisect.bisect_right(self.ps, pc) - 1
            return self.p[i][1] if i >= 0 else "?"
        i = bisect.bisect_right(self.ks, pc) - 1
        return "kernel:" + self.k[i][1] if i >= 0 else "kernel:?"

    def address(self, name):
        for a, n in self.p:
            if n == name:
                return a
        raise SystemExit("xipmodel: the .JAM has no function %s" % name)


def jam_functions(root, jam):
    sys.path.insert(0, os.path.join(root, "tools"))
    import heat
    return heat.read_jam(jam)


# ---- The report -------------------------------------------------------------

def read_counts(text):
    """{cache: {kind: n}}, and the window's line as a dict."""
    caches, window = {}, {}
    for line in text.splitlines():
        w = line.split()
        if w and w[0] == "window":
            window = {"state": w[1]}
            window.update((w[i], int(w[i + 1])) for i in range(2, len(w) - 1, 2))
        elif w and w[0] == "cache":
            caches[w[1]] = {w[i]: int(w[i + 1]) for i in range(2, len(w) - 1, 2)}
    return caches, window


def cost(c):
    return (c["fmiss"] + c["prmiss"] + c["pwmiss"]) * FILL + c["wb"] * WRITEBACK


def fold_lines(lines_text, regions):
    """{region: [accesses, read misses, write misses, lines touched]}."""
    out = collections.defaultdict(lambda: [0, 0, 0, 0])
    for line in lines_text.splitlines():
        a, n, r, w = line.split()
        g = out[regions.name(int(a, 16))]
        g[0] += int(n)
        g[1] += int(r)
        g[2] += int(w)
        g[3] += 1
    return out


def fold_pairs(pairs_text, regions, functions):
    """{function: Counter(region: read misses)}."""
    out = collections.defaultdict(collections.Counter)
    for line in pairs_text.splitlines():
        pc, blk, n = line.split()
        out[functions.name(int(pc, 16))][regions.name(int(blk, 16))] += int(n)
    return out


def report(counts_text, lines_text, pairs_text, regions, functions, frames, mhz=144, top=25):
    caches, window = read_counts(counts_text)
    out = []
    if window.get("state") != "closed":
        out.append("xipmodel: the window never closed (state %s): the counts aren't one timedemo's"
                   % window.get("state"))
    base = caches["base"]
    total_r = max(base["prmiss"], 1)
    per = max(frames, 1)
    out.append("timed frames: %d, %.0f M instructions" % (frames, window.get("insns", 0) / 1e6))
    out.append("base cache: %.2f M PSRAM read misses, %.2f M write, %.2f M flash, %.2f M write-backs"
               % (base["prmiss"] / 1e6, base["pwmiss"] / 1e6, base["fmiss"] / 1e6, base["wb"] / 1e6))
    out.append("  %.0f Mcycles beyond hits, %.0f K a frame (%.2f ms at %d MHz: the model's, not the board's)"
               % (cost(base) / 1e6, cost(base) / per / 1e3, cost(base) / per / (mhz * 1e3), mhz))
    out.append("")
    out.append("%-26s %10s %6s %9s %11s %6s" % ("PSRAM data", "read miss", "share", "write miss",
                                                   "accesses", "missed"))
    by_region = fold_lines(lines_text, regions)
    for g, (n, r, w, _) in sorted(by_region.items(), key=lambda kv: -kv[1][1])[:top]:
        out.append("%-26s %10d %5.1f%% %9d %11d %5.1f%%"
                   % (g, r, 100.0 * r / total_r, w, n, 100.0 * (r + w) / max(n, 1)))
    out.append("")
    out.append("%-26s %10s %6s  %s" % ("read misses by function", "", "share", "its data"))
    by_fn = fold_pairs(pairs_text, regions, functions)
    for f, c in sorted(by_fn.items(), key=lambda kv: -sum(kv[1].values()))[:top]:
        n = sum(c.values())
        tops = ", ".join("%s %d%%" % (g, 100 * k // max(n, 1)) for g, k in c.most_common(3))
        out.append("%-26s %10d %5.1f%%  %s" % (f, n, 100.0 * n / total_r, tops))
    if len(caches) > 1:
        out.append("")
        out.append("what if this data were in SRAM (upper bounds: whatever fits there)")
        for name, c in caches.items():
            saved = cost(base) - cost(c)
            out.append("%-34s %6.0f Mcycles  saves %5.1f%%  %.2f ms a frame  (%d KB in SRAM)"
                       % (name, cost(c) / 1e6, 100.0 * saved / max(cost(base), 1),
                          saved / per / (mhz * 1e3), c.get("lines", 0) * 8 // 1024))
    return "\n".join(out) + "\n"


# ---- Running it ---------------------------------------------------------------

def sha(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def run_key(jam_sha, demo):
    """What jar.sha256 holds: the .JAM and the demo the last run had. The
    regions' addresses are that run's, so a what-if can take them only
    for the same .JAM and the same demo (a demo loads its own map)."""
    return "%s %s" % (jam_sha, demo.upper())


def needs_first_run(stamp, key):
    """Whether --sram needs a run first, for where the data sits."""
    if not os.path.exists(stamp):
        return True
    with open(stamp) as f:
        return f.read() != key


def simmer_run(args, work, plugin_arg):
    sys.path.insert(0, os.path.join(args.root, "tools"))
    import simdrive
    qemu = os.path.join(args.root, "simmer", "qemu", "bin", "qemu-system-arm")
    kernel = os.path.join(args.root, "build", "sim", "pectinos.elf")
    jarcard = os.path.join(args.root, "build", "host", "jarcard")
    tree = os.path.join(work, "tree")
    shutil.rmtree(tree, ignore_errors=True)
    os.makedirs(os.path.join(tree, "ID1"))
    shutil.copyfile(args.pak, os.path.join(tree, "ID1", "PAK0.PAK"))
    card = os.path.join(work, "card.img")
    simdrive.new_card(jarcard, card, [args.jam])
    simdrive.subprocess.run([jarcard, card, "tree", tree, "\\LARDER\\QUINCE"], check=True,
                            stdout=simdrive.subprocess.DEVNULL)
    shutil.rmtree(tree)         # the pak's copy: scratch only
    # -icount shift=3, as pectinos's xiplayout.py runs it: the guest's
    # clock is its instruction count, so a run is the same run each time.
    extra = ["-icount", "shift=3", "-plugin", plugin_arg]
    t0 = time.time()
    try:
        with open(os.path.join(work, "console.log"), "w") as log, \
                simdrive.Sim(qemu, kernel, card, log, extra=extra) as sim:
            sim.boot(wait=600)
            out = sim.run("QUINCE /TIMEDEMO %s" % args.demo,
                          want=[re.compile(r"timedemo: checksum")], wait=3600)
    finally:
        os.remove(card)
    m = re.search(r"timedemo: (\d+) frames", out)
    if not m:
        raise SystemExit("xipmodel: no timedemo line (%s)" % os.path.join(work, "console.log"))
    print("xipmodel: %s, %d frames, %.0f s" % (args.demo, int(m.group(1)), time.time() - t0))
    return out


def cmd_run(args):
    os.makedirs(args.work, exist_ok=True)
    fns = Functions(jam_functions(args.root, args.jam), [])
    prefix = os.path.join(args.work, "q")
    base = ["out=" + prefix, "map=" + os.path.abspath(args.layout),
            "start=%x" % fns.address("qbench_frames_begin"),
            "stop=%x" % fns.address("CL_FinishTimeDemo")]
    stamp = os.path.join(args.work, "jar.sha256")
    want = run_key(sha(args.jam), args.demo)
    if args.sram and needs_first_run(stamp, want):
        # The regions' addresses are the last run's of the same .JAM and
        # demo: the pool and the hunk give the same addresses every run.
        print("xipmodel: a first run, for where the data sits")
        simmer_run(args, args.work, args.plugin + "," + ",".join(base))
        open(stamp, "w").write(want)
    vars_ = []
    if args.sram:
        regions = Regions(read_regions(open(os.path.join(args.work, "console.log")).read()))
        for spec in args.sram:
            name = re.sub(r"[^\w+:.-]", "_", spec)
            path = os.path.abspath(os.path.join(args.work, "sram-%s.ranges" % name))
            with open(path, "w") as f:
                for g in spec.split("+"):
                    for lo, hi in regions.ranges(g):
                        f.write("%x %x\n" % (lo, hi))
            vars_.append("var=%s@%s" % (name, path))
    simmer_run(args, args.work, args.plugin + "," + ",".join(base + vars_))
    open(stamp, "w").write(want)


def cmd_report(args):
    def text(name):
        with open(os.path.join(args.work, name), errors="replace") as f:
            return f.read()
    console = text("console.log")
    m = re.search(r"timedemo: (\d+) frames", console)
    with open(os.path.join(args.root, "build", "sim", "pectinos.map")) as f:
        kernel = read_map(f, sram=True)
    fns = Functions(jam_functions(args.root, args.jam), kernel)
    sys.stdout.write(report(text("q.counts"), text("q.lines"), text("q.pairs"),
                            Regions(read_regions(console)), fns, int(m.group(1)) if m else 0,
                            mhz=args.mhz, top=args.top))


def cmd_layout(args):
    with open(args.sim_map) as f:
        sim = read_map(f)
    with open(args.board_map) as f:
        board = read_map(f)
    rows = layout(sim, board)
    with open(args.out, "w") as f:
        for lo, hi, b in rows:
            f.write("%x %x %x\n" % (lo, hi, b))
    print("xipmodel: %s, %d functions mapped" % (args.out, len(rows)))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("layout")
    p.add_argument("sim_map")
    p.add_argument("board_map")
    p.add_argument("out")
    p = sub.add_parser("run")
    for a in ("--root", "--jam", "--pak", "--plugin", "--layout", "--work"):
        p.add_argument(a, required=True)
    p.add_argument("--demo", default="DEMO1")
    p.add_argument("--sram", action="append", default=[])
    p = sub.add_parser("report")
    for a in ("--root", "--jam", "--work"):
        p.add_argument(a, required=True)
    p.add_argument("--mhz", type=int, default=144)
    p.add_argument("--top", type=int, default=25)
    args = ap.parse_args(argv)
    {"layout": cmd_layout, "run": cmd_run, "report": cmd_report}[args.cmd](args)


if __name__ == "__main__":
    main()
