#!/usr/bin/env python3
"""tests/test_xipmodel.py: tools/xipmodel.py's folding on hand-made files
(make test). The plugin's own cache is tests/test_xipmodel.c's; this
checks what the report makes of its counts: the kernel's layout, the
regions and their groups, the --sram ranges, and the sums."""
import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools"))
import xipmodel as xm  # noqa: E402

BUILD = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build")

SIM_MAP = """\
0x10000100  task_switch  build/sim/kernel/task/task.o
0x10000140  task_yield   build/sim/kernel/task/task.o
0x10000180  sim_only     build/sim/kernel/drivers/sim/simvideo.o
0x100001c0  $t           build/sim/kernel/task/task.o
0x10000200  last         build/sim/kernel/lib/string.o
0x20000000  sram_thing   build/sim/kernel/lib/string.o
0x20060000  memcpy       build/sim/kernel/lib/string.jo
"""
BOARD_MAP = """\
0x10004000  task_yield   build/kern-canner/kernel/task/task.jo
0x10004100  task_switch  build/kern-canner/kernel/task/task.jo
0x10004200  last         build/kern-canner/kernel/lib/string.jo
0x10004300  other        build/kern-canner/kernel/lib/string.jo
"""
CONSOLE = """\
timedemo: 3 frames 1.00 seconds 3.00 fps 333.3 ms/frame
xipmap: hunk:unknown 11100000 64
xipmap: hunk:e1m3 11100040 4096
xipmap: hunk:unknown 11101040 64
xipmap: hunk:unknown 111010c0 64
xipmap: surfaces 11100040 1024
xipmap: cache:progs/pl 11200000 256
xipmap: cache:progs/ey 11200100 256
xipmap: malloc 11300000 512
xipmap: malloc 00000000 512
xipmap: end
"""


class Layout(unittest.TestCase):
    def test_by_name_and_object(self):
        rows = xm.layout(xm.read_map(SIM_MAP.splitlines()), xm.read_map(BOARD_MAP.splitlines()))
        # task_switch runs to task_yield (0x40 bytes), at the board's own address;
        # sim_only has no board twin; $t is a mapping symbol, so it doesn't end
        # sim_only; SRAM symbols aren't flash
        self.assertEqual(rows, [(0x10000100, 0x10000140, 0x10004100),
                                (0x10000140, 0x10000180, 0x10004000),
                                (0x10000200, 0x10000204, 0x10004200)])

    def test_obj_key(self):
        self.assertEqual(xm.obj_key("build/sim/kernel/task/task.o"), "task/task")
        self.assertEqual(xm.obj_key("build/kern-canner/kernel/task/task.jo"), "task/task")
        self.assertEqual(xm.obj_key("build/sim/canner_rt.jo"), "canner_rt")


class Regions(unittest.TestCase):
    def setUp(self):
        self.r = xm.Regions(xm.read_regions(CONSOLE))

    def test_names(self):
        self.assertEqual(self.r.name(0x11100000), "polygons")
        self.assertEqual(self.r.name(0x11100040), "surfaces")    # printed later: wins
        self.assertEqual(self.r.name(0x11100440), "hunk:e1m3")
        self.assertEqual(self.r.name(0x11200180), "alias-models")
        self.assertEqual(self.r.name(0x11300000), "malloc")
        self.assertEqual(self.r.name(0x11400000), "other")
        self.assertEqual(self.r.name(0x11000000), "kernel heap")  # a failed malloc isn't a region

    def test_ranges(self):
        # the two cache blocks touch: one range
        self.assertEqual(self.r.ranges("alias-models"), [(0x11200000, 0x11200200)])
        # 0x11101040-0x11101080 and 0x111010c0: a gap, two ranges
        self.assertEqual(self.r.ranges("polygons"),
                         [(0x11100000, 0x11100040), (0x11101040, 0x11101080),
                          (0x111010c0, 0x11101100)])
        with self.assertRaises(SystemExit):
            self.r.ranges("nothing")

    def test_many_ranges(self):
        regs = [(0x11000000 + i * 0x1000, 0x11000000 + i * 0x1000 + 16, "x") for i in range(9000)]
        self.assertEqual(len(xm.Regions(regs).ranges("x")), 9000)

    def test_kernel_heap(self):
        # below the hunk's first block, unnamed: the kernel's heap (.pbss)
        self.assertEqual(self.r.name(0x11050000), "kernel heap")


class Report(unittest.TestCase):
    COUNTS = ("window closed insns 3000000 sram 10 unmapped 2\n"
              "cache base acc 100 fmiss 10 prmiss 20 pwmiss 5 wb 4 sramed 0\n"
              "cache surfaces lines 256 acc 80 fmiss 10 prmiss 10 pwmiss 5 wb 2 sramed 20\n")
    LINES = ("11100040 30 12 1\n"
             "11100048 10 4 0\n"
             "11200000 20 4 4\n")
    PAIRS = ("20000110 11100040 12\n"
             "20000204 11100040 4\n"
             "20000204 11200000 4\n"
             "10000104 11200000 0\n")

    def fns(self):
        return xm.Functions([("gl_rsurf.c:R_RecursiveWorldNode", 0x100, 0x100),
                             ("gl_mesh.c:GL_DrawAliasFrame", 0x200, 0x10)],
                            xm.read_map(SIM_MAP.splitlines(), sram=True))

    def test_cost(self):
        c, w = xm.read_counts(self.COUNTS)
        self.assertEqual(xm.cost(c["base"]), 35 * 70 + 4 * 56)
        self.assertEqual(w["state"], "closed")
        self.assertEqual(w["insns"], 3000000)

    def test_functions(self):
        f = self.fns()
        self.assertEqual(f.name(0x20000110), "R_RecursiveWorldNode")
        self.assertEqual(f.name(0x20000204), "GL_DrawAliasFrame")
        self.assertEqual(f.name(0x10000104), "kernel:task_switch")
        # past the program's last function: the kernel's SRAM code
        self.assertEqual(f.name(0x2000020c), "GL_DrawAliasFrame")
        self.assertEqual(f.name(0x20000210), "kernel:sram_thing")
        self.assertEqual(f.name(0x20060010), "kernel:memcpy")
        self.assertEqual(f.address("GL_DrawAliasFrame"), 0x20000200)
        with self.assertRaises(SystemExit):
            f.address("nope")

    def test_run_key(self):
        # a what-if takes the regions only from the same .JAM and demo
        os.makedirs(BUILD, exist_ok=True)
        path = os.path.join(BUILD, "test_xipmodel.stamp")
        if os.path.exists(path):
            os.remove(path)
        key = xm.run_key("abc", "demo1")
        self.assertTrue(xm.needs_first_run(path, key))
        with open(path, "w") as f:
            f.write(key)
        self.assertFalse(xm.needs_first_run(path, xm.run_key("abc", "DEMO1")))
        self.assertTrue(xm.needs_first_run(path, xm.run_key("abc", "DEMO2")))
        self.assertTrue(xm.needs_first_run(path, xm.run_key("abd", "DEMO1")))
        os.remove(path)

    def test_folds(self):
        r = xm.Regions(xm.read_regions(CONSOLE))
        lines = xm.fold_lines(self.LINES, r)
        self.assertEqual(lines["surfaces"], [40, 16, 1, 2])
        self.assertEqual(lines["alias-models"], [20, 4, 4, 1])
        pairs = xm.fold_pairs(self.PAIRS, r, self.fns())
        self.assertEqual(pairs["R_RecursiveWorldNode"], {"surfaces": 12})
        self.assertEqual(pairs["GL_DrawAliasFrame"], {"surfaces": 4, "alias-models": 4})

    def test_report(self):
        text = xm.report(self.COUNTS, self.LINES, self.PAIRS, xm.Regions(xm.read_regions(CONSOLE)),
                         self.fns(), 3)
        self.assertIn("timed frames: 3", text)
        self.assertIn("0.00 M PSRAM read misses", text)
        self.assertRegex(text, r"surfaces\s+16\s+80\.0%")
        self.assertRegex(text, r"R_RecursiveWorldNode\s+12\s+60\.0%\s+surfaces 100%")
        # 35 fills and 4 write-backs, against 25 and 2: 2,674 cycles to 1,862
        self.assertRegex(text, r"surfaces\s+0 Mcycles\s+saves\s+30\.4%.*\(2 KB in SRAM\)")
        self.assertNotIn("never closed", text)
        open_ = self.COUNTS.replace("window closed", "window open")
        self.assertIn("never closed", xm.report(open_, self.LINES, self.PAIRS,
                                                xm.Regions([]), self.fns(), 3))


if __name__ == "__main__":
    unittest.main()
