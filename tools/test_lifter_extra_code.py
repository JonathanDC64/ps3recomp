#!/usr/bin/env python3
"""--extra-code lifts code outside the lifted window: a cave in a read-only segment, or a
block at an address no segment covers. Without the option such a branch is dropped."""
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest

LIFTER = str(Path(__file__).with_name('ppu_lifter.py'))

TEXT = 0x10000          # R+X segment: A (2 insns), B (2 insns); the segment ends at B's end
TEXT_SIZE = 0x10
A, A_TAIL, B = TEXT, TEXT + 4, TEXT + 8
RODATA = 0x20000        # R-only segment holding the cave
RODATA_SIZE = 0x100
CAVE = 0x20040
LOOSE = 0x00F00000      # in no segment
LI_R3_42 = 0x3860002A   # li r3,42
LI_R3_7 = 0x38600007    # li r3,7
BLR = 0x4E800020


def b(at, target):
    return 0x48000000 | ((target - at) & 0x03FFFFFC)


def cave_words(at):
    """li r3,42 ; b A+4 -- what a patched-in cave does before going back."""
    return [LI_R3_42, b(at + 4, A_TAIL)]


def build_elf(a_target, cave_at=None):
    """A big-endian ELF64 with an R+X segment and an R-only one. A's first instruction is
    `b a_target`; the cave is written at cave_at in the R-only segment when given."""
    ehdr, phdr_size, nph = 64, 56, 2
    text_off, ro_off = 0x1000, 0x2000
    out = bytearray(ro_off + RODATA_SIZE)
    out[0:16] = b"\x7fELF\x02\x02\x01\x00" + b"\x00" * 8
    struct.pack_into(">HHI", out, 16, 2, 21, 1)
    struct.pack_into(">QQQ", out, 24, A, ehdr, 0)
    struct.pack_into(">IHHHHHH", out, 48, 0, ehdr, phdr_size, nph, 0, 0, 0)
    for i, (off, vaddr, size, flags) in enumerate(
            [(text_off, TEXT, TEXT_SIZE, 5), (ro_off, RODATA, RODATA_SIZE, 4)]):
        struct.pack_into(">IIQQQQQQ", out, ehdr + i * phdr_size,
                         1, flags, off, vaddr, vaddr, size, size, 0x10000)
    struct.pack_into(">IIII", out, text_off,
                     b(A, a_target), BLR, LI_R3_7, BLR)
    if cave_at is not None:
        struct.pack_into(">II", out, ro_off + cave_at - RODATA, *cave_words(cave_at))
    return bytes(out)


def lift(root, name, elf, *extra, jobs=1, expect_ok=True):
    """Lift elf into root/name; returns (output dir, CompletedProcess)."""
    elf_path = root / (name + '.elf')
    elf_path.write_bytes(elf)
    functions = root / 'functions.json'
    functions.write_text(json.dumps([
        {'start': hex(A), 'end': hex(B)},
        {'start': hex(B), 'end': hex(TEXT + TEXT_SIZE)}]))
    out = root / name
    proc = subprocess.run(
        [sys.executable, LIFTER, str(elf_path), '--functions', str(functions),
         '--jobs', str(jobs), '--output', str(out), *extra],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if expect_ok:
        assert proc.returncode == 0, proc.stdout + proc.stderr
    return out, proc


def source(out):
    return ''.join(p.read_text() for p in sorted(out.glob('ppu_recomp_*.cpp')))


def function(text, addr):
    """The definition of func_<addr>, or None."""
    m = re.search(r'^void func_%08X\(ppu_context\* ctx\) \{\n.*?^\}\n' % addr, text,
                  re.S | re.M)
    return m.group(0) if m else None


class ExtraCode(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory()
        cls.root = Path(cls._tmp.name)

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def check_cave_lifted(self, text, cave):
        body = function(text, cave)
        self.assertIsNotNone(body, f'func_{cave:08X} is not defined')
        self.assertRegex(body, r'gpr\[3\]\s*=[^;\n]*\b0x2A\b', 'the li r3,42 is missing')
        self.assertIn(f'func_{A_TAIL:08X}', body, 'the cave does not go back to A+4')
        self.assertIsNotNone(function(text, A_TAIL), 'no mid-function entry for A+4')
        body_a = function(text, A)
        self.assertIn(f'func_{cave:08X}', body_a, 'A does not tail-call the cave')
        self.assertNotIn('non-code', body_a)

    def test_a_cave_not_lifted_without_the_option(self):
        out, _ = lift(self.root, 'a1', build_elf(CAVE, CAVE))
        text = source(out)
        self.assertIsNone(function(text, CAVE))
        self.assertIn(f'b -> non-code 0x{CAVE:08X}', text)
        out2, _ = lift(self.root, 'a2', build_elf(CAVE, CAVE))
        self.assertEqual(source(out2), text, 'the lift is not deterministic')

    def test_b_cave_in_a_read_only_segment(self):
        elf = build_elf(CAVE, CAVE)
        outputs = []
        for jobs in (1, 2):
            out, proc = lift(self.root, f'b{jobs}', elf,
                             '--extra-code', f'0x{CAVE:X}-0x{CAVE + 8:X}', jobs=jobs)
            self.assertIn('extra code: 1 range(s), 1 function(s)', proc.stdout)
            self.check_cave_lifted(source(out), CAVE)
            outputs.append(source(out))
        self.assertEqual(outputs[0], outputs[1], 'workers and the serial lift differ')

    def test_c_bytes_in_the_option_file(self):
        data = b''.join(struct.pack('>I', w) for w in cave_words(LOOSE)).hex()
        spec = self.root / 'extra.json'
        spec.write_text(json.dumps({'ranges': [{'start': hex(LOOSE), 'data': data}]}))
        for jobs in (1, 2):
            out, proc = lift(self.root, f'c{jobs}', build_elf(LOOSE), '--extra-code',
                             '@' + str(spec), jobs=jobs)
            self.assertIn(f'0x{LOOSE:08X}-0x{LOOSE + 8:08X}', proc.stdout)
            self.check_cave_lifted(source(out), LOOSE)
        # without the option the branch is dropped
        out, _ = lift(self.root, 'c0', build_elf(LOOSE))
        self.assertIsNone(function(source(out), LOOSE))

    def test_c_data_overlapping_the_input_is_refused(self):
        spec = self.root / 'overlap.json'
        spec.write_text(json.dumps({'ranges': [{'start': hex(CAVE), 'data': '60000000'}]}))
        _, proc = lift(self.root, 'c_overlap', build_elf(CAVE, CAVE),
                       '--extra-code', '@' + str(spec), expect_ok=False)
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn(f'0x{CAVE:08X}', proc.stderr)

    def test_d_bad_seeds_and_ranges(self):
        for name, spec, shown in (
                ('d_outside', {'ranges': [{'start': hex(CAVE), 'end': hex(CAVE + 8)}],
                               'functions': ['0x00500000']}, '0x00500000'),
                ('d_unaligned', {'ranges': [{'start': hex(CAVE), 'end': hex(CAVE + 8)}],
                                 'functions': [hex(CAVE + 2)]}, f'0x{CAVE + 2:08X}')):
            path = self.root / (name + '.json')
            path.write_text(json.dumps(spec))
            _, proc = lift(self.root, name, build_elf(CAVE, CAVE),
                           '--extra-code', '@' + str(path), expect_ok=False)
            self.assertNotEqual(proc.returncode, 0, name)
            self.assertIn(shown, proc.stderr, name)
        # a range no segment holds the bytes of, and one that is not whole instructions
        for spec in (f'0x00500000-0x00500008', f'0x{CAVE:X}-0x{CAVE + 6:X}'):
            _, proc = lift(self.root, 'd_range', build_elf(CAVE, CAVE),
                           '--extra-code', spec, expect_ok=False)
            self.assertNotEqual(proc.returncode, 0, spec)

    def test_seeds_split_a_range_and_a_function(self):
        # two seeds in one range -> two functions; a seed inside A splits A
        spec = self.root / 'seeds.json'
        spec.write_text(json.dumps({'ranges': [{'start': hex(CAVE), 'end': hex(CAVE + 8)}],
                                    'functions': [hex(CAVE), hex(CAVE + 4), hex(A_TAIL)]}))
        out, proc = lift(self.root, 'seeds', build_elf(CAVE, CAVE),
                         '--extra-code', '@' + str(spec))
        self.assertIn('1 range(s), 3 function(s)', proc.stdout)
        text = source(out)
        self.assertIsNotNone(function(text, CAVE))
        self.assertIsNotNone(function(text, CAVE + 4))
        self.assertIsNotNone(function(text, A_TAIL))

    def test_seeds_without_ranges(self):
        # a seed alone (no range) still becomes a function: here it splits A at A+4
        spec = self.root / 'seeds_only.json'
        spec.write_text(json.dumps({'ranges': [], 'functions': [hex(A_TAIL)]}))
        out, proc = lift(self.root, 'seeds_only', build_elf(B),
                         '--extra-code', '@' + str(spec))
        self.assertIn('0 range(s), 1 function(s)', proc.stdout)
        self.assertIsNotNone(function(source(out), A_TAIL))

    def test_e_functions_outside_the_cave_do_not_change(self):
        base, _ = lift(self.root, 'e0', build_elf(CAVE, CAVE))
        # nothing branches into this range, so A and B must come out as before
        out, _ = lift(self.root, 'e1', build_elf(CAVE, CAVE),
                      '--extra-code', f'0x{CAVE + 0x20:X}-0x{CAVE + 0x28:X}')
        text, plain = source(out), source(base)
        self.assertIsNotNone(function(text, CAVE + 0x20))
        for addr in (A, B):
            self.assertIsNotNone(function(plain, addr))
            self.assertEqual(function(text, addr), function(plain, addr))


if __name__ == '__main__':
    unittest.main()
