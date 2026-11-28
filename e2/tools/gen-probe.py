#!/usr/bin/env python3
"""Generate a freestanding aarch64 program full of arithmetic, compile it, and run it on E2 and qemu.

Hand-written tests check what someone thought of. This checks whatever the generator emits, which is a
different set - the differential suite found three defects that per-feature tests had missed, and this is the
same idea one level down, at the instruction rather than the API.

Usage: gen-probe.py [--seed N] [--count N]   with e2/tools/rune built and /tmp/ftest present.
"""
import argparse
import os
import random
import subprocess
import sys
import tempfile

PRELUDE = r"""
typedef unsigned int uint32_t;
typedef unsigned short uint16_t;
typedef unsigned char uint8_t;

static long sys_write(long fd, const void *buf, long n) {
    register long x8 __asm__("x8") = 64; register long x0 __asm__("x0") = fd;
    register const void *x1 __asm__("x1") = buf; register long x2 __asm__("x2") = n;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory"); return x0;
}
static void sys_exit(long c){register long x8 __asm__("x8")=93;register long x0 __asm__("x0")=c;
    __asm__ volatile("svc 0" :: "r"(x0),"r"(x8) : "memory"); for(;;){}}
static long slen(const char*s){long n=0;while(s[n])n++;return n;}
static void puts_(const char*s){sys_write(1,s,slen(s));}
static void putu(unsigned long v){char b[24];int i=24;if(!v){puts_("0");return;}
    while(v){b[--i]='0'+(v%10);v/=10;} sys_write(1,b+i,24-i);}
static void puthex(unsigned long v){char b[18];b[0]='0';b[1]='x';
    for(int k=0;k<16;k++){int d=(v>>(4*(15-k)))&0xF;b[2+k]=d<10?'0'+d:'a'+d-10;} sys_write(1,b,18);}
static unsigned long dbits(double d){union{double d;unsigned long u;}c;c.d=d;return c.u;}
"""

def gen(seed, count):
    rnd = random.Random(seed)
    lines = [PRELUDE, "void _start(void) {"]
    vals = []
    for i in range(count):
        kind = rnd.choice(["add", "sub", "mul", "div", "sdiv", "shl", "shr", "sar", "and", "orr", "eor",
                           "mulh", "neg", "clz", "rbit", "rev", "cmp", "fadd", "fmul", "fdiv", "fsqrt",
                           "fmadd", "fmsub", "cvt", "fcmp", "fmin", "fmax",
                           # The classes that have produced defects here: bitfield insert and extract, and
                           # conditional select, which is how a compiler avoids branches.
                           "ubfx", "sbfx", "bfi", "bfxil", "csel", "csinc", "adc", "sbc", "rev16",
                           "mulh_s", "extend"])
        a = rnd.getrandbits(64) - (1 << 63)
        b = rnd.getrandbits(64) - (1 << 63)
        if kind in ("div", "sdiv") and b == 0:
            b = 7
        if kind == "shl":
            lines.append(f"  puthex((unsigned long)({a}L) << {rnd.randrange(64)});")
        elif kind == "shr":
            lines.append(f"  puthex((unsigned long)({a}L) >> {rnd.randrange(64)});")
        elif kind == "sar":
            lines.append(f"  puthex((unsigned long)(((long)({a}L)) >> {rnd.randrange(64)}));")
        elif kind == "sdiv":
            lines.append(f"  puthex((unsigned long)((long)({a}L) / (long)({b}L)));")
        elif kind == "div":
            lines.append(f"  puthex((unsigned long)((unsigned long)({a}L) / (unsigned long)({b}L)));")
        elif kind == "mulh":
            lines.append(f"  puthex((unsigned long)(((__int128)({a}L) * (__int128)({b}L)) >> 64));")
        elif kind == "clz":
            lines.append(f"  putu((unsigned long)__builtin_clzl((unsigned long)({a}L) | 1));")
        elif kind == "cvt":
            lines.append(f"  puthex((unsigned long)(long)(double)(long)({a}L >> 20));")
        elif kind in ("fadd", "fmul", "fdiv", "fmin", "fmax"):
            fa = (a % 100000) / 7.0
            fb = (b % 100000) / 11.0 if kind != "fdiv" or b % 100000 else 3.0
            op = {"fadd": "+", "fmul": "*", "fdiv": "/"}.get(kind, None)
            if op:
                lines.append(f"  puthex(dbits((double)({fa!r}) {op} (double)({fb!r})));")
            else:
                fn = "fmin" if kind == "fmin" else "fmax"
                lines.append(f"  {{ double x=(double)({fa!r}), y=(double)({fb!r}); "
                             f"puthex(dbits(x < y ? (\"{fn}\"[1]=='m'?x:y) : (\"{fn}\"[1]=='m'?y:x))); }}")
        elif kind == "fsqrt":
            fa = abs(a % 1000000) / 3.0
            lines.append(f"  puthex(dbits(__builtin_sqrt((double)({fa!r}))));")
        elif kind in ("fmadd", "fmsub"):
            fa = (a % 1000) / 3.0
            fb = (b % 1000) / 5.0
            fc = ((a ^ b) % 1000) / 7.0
            sign = "+" if kind == "fmadd" else "-"
            lines.append(f"  puthex(dbits(__builtin_fma((double)({fa!r}), (double)({fb!r}), "
                         f"{(1 if sign=='+' else -1)} * (double)({fc!r}))));")
        elif kind == "fcmp":
            fa = (a % 1000) / 3.0
            fb = (b % 1000) / 5.0
            lines.append(f"  putu((unsigned long)((double)({fa!r}) < (double)({fb!r})));")
        elif kind == "neg":
            lines.append(f"  puthex((unsigned long)(-(long)({a}L)));")
        elif kind == "rev":
            lines.append(f"  puthex((unsigned long)__builtin_bswap64((unsigned long)({a}L)));")
        elif kind == "rbit":
            lines.append(f"  {{ unsigned long v=(unsigned long)({a}L), r=0; "
                         "for(int k=0;k<64;k++){ r=(r<<1)|(v&1); v>>=1; } puthex(r); }")
        elif kind == "ubfx":
            lsb = rnd.randrange(56); w = rnd.randrange(1, 64 - lsb)
            lines.append(f"  puthex(((unsigned long)({a}L) >> {lsb}) & ((1UL << {w}) - 1));")
        elif kind == "sbfx":
            lsb = rnd.randrange(56); w = rnd.randrange(1, 64 - lsb)
            lines.append("  { long v = (long)((unsigned long)(%dL) >> %d); puthex((unsigned long)"
                     "((v & ((1L << %d) - 1)) ^ (1L << (%d - 1))) - (1L << (%d - 1))); }"
                     % (a, lsb, w, w, w))
        elif kind == "bfi":
            lsb = rnd.randrange(56); w = rnd.randrange(1, 64 - lsb)
            lines.append("  { unsigned long d = 0x0123456789ABCDEFUL, src = (unsigned long)(%dL); "
                     "unsigned long m = ((1UL << %d) - 1) << %d; "
                     "puthex((d & ~m) | ((src << %d) & m)); }" % (a, w, lsb, lsb))
        elif kind == "bfxil":
            lsb = rnd.randrange(56); w = rnd.randrange(1, 64 - lsb)
            lines.append("  { unsigned long d = 0xFEDCBA9876543210UL, src = (unsigned long)(%dL); "
                     "unsigned long m = (1UL << %d) - 1; "
                     "puthex((d & ~m) | ((src >> %d) & m)); }" % (a, w, lsb))
        elif kind == "csel":
            lines.append(f"  puthex((long)({a}L) < (long)({b}L) ? (unsigned long)({a}L) : (unsigned long)({b}L));")
        elif kind == "csinc":
            lines.append(f"  puthex((long)({a}L) <= (long)({b}L) ? (unsigned long)({a}L) + 1 "
                     f": (unsigned long)({b}L));")
        elif kind == "adc":
            lines.append(f"  {{ unsigned __int128 s = (unsigned __int128)(unsigned long)({a}L) + "
                     f"(unsigned __int128)(unsigned long)({b}L); puthex((unsigned long)(s >> 64)); }}")
        elif kind == "sbc":
            lines.append(f"  {{ unsigned __int128 s = (unsigned __int128)(unsigned long)({a}L) - "
                     f"(unsigned __int128)(unsigned long)({b}L); puthex((unsigned long)(s >> 64)); }}")
        elif kind == "rev16":
            lines.append(f"  {{ unsigned long v = (unsigned long)({a}L), r = 0; "
                     "for (int k = 0; k < 4; k++) { unsigned long h = (v >> (16*k)) & 0xFFFF; "
                     "r |= ((h >> 8) | ((h & 0xFF) << 8)) << (16*k); } puthex(r); }")
        elif kind == "mulh_s":
            lines.append(f"  puthex((unsigned long)(((__int128)(long)({a}L) * (__int128)(long)({b}L)) >> 64));")
        elif kind == "extend":
            sh = rnd.randrange(1, 32)
            lines.append(f"  puthex((unsigned long)(long)(int)((int)(unsigned int)({a}L) >> {sh}));")
        elif kind == "cmp":
            lines.append(f"  putu((unsigned long)((long)({a}L) < (long)({b}L)));")
        else:
            op = {"add": "+", "sub": "-", "mul": "*", "and": "&", "orr": "|", "eor": "^"}[kind]
            lines.append(f"  puthex((unsigned long)((unsigned long)({a}L) {op} (unsigned long)({b}L)));")
        lines.append('  puts_("\\n");')
    lines.append("  sys_exit(0);\n}")
    return "\n".join(lines)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--count", type=int, default=200)
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()

    src = gen(args.seed, args.count)
    tmp = tempfile.mkdtemp()
    cpath = os.path.join(tmp, "probe.c")
    opath = os.path.join(tmp, "probe.o")
    epath = os.path.join(tmp, "probe.elf")
    open(cpath, "w").write(src)

    for cmd in (["clang", "--target=aarch64-linux-gnu", "-c", "-O2", "-fno-stack-protector",
                 "-o", opath, cpath],
                ["ld.lld", "-m", "aarch64linux", "-o", epath, "-e", "_start", opath]):
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            print("build failed:", r.stderr[:400]); return 2

    theirs = subprocess.run(["qemu-aarch64-static", epath], capture_output=True, text=True).stdout
    env = dict(os.environ, E2_ROOT="/tmp/ftest", E2_WORKSPACE=tmp, E2_CAP="2000000000")
    mine = subprocess.run(["./tools/rune", epath], capture_output=True, text=True, env=env,
                          cwd=os.path.dirname(os.path.dirname(os.path.abspath(__file__)))).stdout
    keep = [l for l in mine.splitlines() if l.startswith("0x") or l.isdigit()]
    theirs_lines = [l for l in theirs.splitlines() if l.startswith("0x") or l.isdigit()]

    if keep == theirs_lines:
        print(f"gen-probe: {len(theirs_lines)} values agree (seed {args.seed})")
        return 0
    bad = 0
    for i, (a, b) in enumerate(zip(keep, theirs_lines)):
        if a != b:
            print(f"  line {i}: mine {a}  qemu {b}")
            bad += 1
            if bad >= 8:
                break
    if len(keep) != len(theirs_lines):
        print(f"  line count differs: mine {len(keep)}  qemu {len(theirs_lines)}")
    print(f"gen-probe: {bad} differing line(s) (seed {args.seed})")
    if args.keep:
        print("source kept at", cpath)
    return 1

if __name__ == "__main__":
    sys.exit(main())
