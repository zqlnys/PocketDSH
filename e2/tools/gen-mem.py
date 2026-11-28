#!/usr/bin/env python3
"""Generate random sequences of stores and loads at arbitrary offsets and widths, run on both, diff.

The datetime defect loses four bytes at offsets 25-28 of an object while everything around them survives.
That is a shape - a particular width at a particular offset - so this generates many of them rather than
guessing which one.

Usage: gen-mem.py [--seed N] [--ops N]
"""
import argparse, os, random, subprocess, sys, tempfile

PRELUDE = r"""
static long sys_write(long fd, const void *buf, long n) {
    register long x8 __asm__("x8") = 64; register long x0 __asm__("x0") = fd;
    register const void *x1 __asm__("x1") = buf; register long x2 __asm__("x2") = n;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory"); return x0;
}
static void sys_exit(long c){register long x8 __asm__("x8")=93;register long x0 __asm__("x0")=c;
    __asm__ volatile("svc 0" :: "r"(x0),"r"(x8) : "memory"); for(;;){}}
static long slen(const char*s){long n=0;while(s[n])n++;return n;}
static void puts_(const char*s){sys_write(1,s,slen(s));}
static void puthex(unsigned long v){char b[18];b[0]='0';b[1]='x';
    for(int k=0;k<16;k++){int d=(v>>(4*(15-k)))&0xF;b[2+k]=d<10?'0'+d:'a'+d-10;} sys_write(1,b,18);}
static unsigned char buf[512] __attribute__((aligned(16)));
static void fill(unsigned char c){for(int i=0;i<512;i++)buf[i]=c;}
"""

def gen(seed, ops):
    rnd = random.Random(seed)
    L = [PRELUDE, "void _start(void) {"]
    for _ in range(ops):
        kind = rnd.choice(["b", "h", "w", "x", "lb", "lh", "lw"])
        off = rnd.choice([0, 1, 3, 5, 7, 8, 9, 15, 16, 17, 24, 25, 26, 27, 28, 29, 31, 33, 40, 41])
        val = rnd.getrandbits(64)
        L.append("  fill(0xAA);")
        if kind == "b":
            L.append(f"  *(unsigned char *)(buf + {off}) = (unsigned char)0x{val & 0xFF:02x};")
        elif kind == "h":
            L.append(f"  *(unsigned short *)(buf + {off}) = (unsigned short)0x{val & 0xFFFF:04x};")
        elif kind == "w":
            L.append(f"  *(unsigned int *)(buf + {off}) = (unsigned int)0x{val & 0xFFFFFFFF:08x};")
        elif kind == "x":
            L.append(f"  *(unsigned long *)(buf + {off}) = 0x{val:016x}UL;")
        # report the window around the store so any spill is visible
        lo = max(0, off - 2)
        L.append(f"  for (int i = {lo}; i < {lo + 12} && i < 512; i++) puthex(buf[i]);")
        L.append('  puts_("\\n");')
        if kind.startswith("l"):
            width = {"lb": "unsigned char", "lh": "unsigned short", "lw": "unsigned int"}[kind]
            L.append(f"  puthex((unsigned long)*(volatile {width} *)(buf + {off}));")
            L.append('  puts_("\\n");')
    L.append("  sys_exit(0);\n}")
    return "\n".join(L)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--ops", type=int, default=40)
    args = ap.parse_args()
    src = gen(args.seed, args.ops)
    tmp = tempfile.mkdtemp()
    c, o, e = (os.path.join(tmp, n) for n in ("p.c", "p.o", "p.elf"))
    open(c, "w").write(src)
    for cmd in (["clang", "--target=aarch64-linux-gnu", "-c", "-O1", "-fno-stack-protector", "-o", o, c],
                ["ld.lld", "-m", "aarch64linux", "-o", e, "-e", "_start", o]):
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            print("build failed:", r.stderr[:400]); return 2
    theirs = subprocess.run(["qemu-aarch64-static", e], capture_output=True, text=True).stdout
    env = dict(os.environ, E2_ROOT="/tmp/ftest", E2_WORKSPACE=tmp, E2_CAP="2000000000")
    mine = subprocess.run(["./tools/rune", e], capture_output=True, text=True, env=env).stdout
    keep = [l for l in mine.splitlines() if l.startswith("0x")]
    tl = [l for l in theirs.splitlines() if l.startswith("0x")]
    if keep == tl:
        print(f"gen-mem: {len(tl)} lines agree (seed {args.seed})"); return 0
    shown = 0
    for i, (a, b) in enumerate(zip(keep, tl)):
        if a != b:
            print(f"  line {i}: mine {a}\n           qemu {b}")
            shown += 1
            if shown >= 6: break
    if len(keep) != len(tl):
        print(f"  line count: mine {len(keep)} qemu {len(tl)}")
    return 1

if __name__ == "__main__":
    sys.exit(main())
