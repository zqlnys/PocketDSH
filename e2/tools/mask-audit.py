#!/usr/bin/env python3
"""Report handlers in src/exec.c whose instruction masks can match the same word.

Two defects in this interpreter had that shape: SHLL claiming movi, and DUP claiming INS - in both cases two
encodings differ in one bit and one handler's mask omitted it, so the wrong handler ran and produced zeros
rather than an error. Neither was caught by testing the instruction that was wrong; the wrong one was never
executed.

This lists every pair that could match the same word so a person can check which are deliberate. It cannot
decide that by itself: handlers also guard on extra bits inside the body, and the shift family does exactly
that to stay out of movi's way.

Exit code is 1 when a pair is new compared with the list below, so a change that introduces one is visible.
"""
import re
import sys

# Pairs that are deliberate, by line pair, each with the reason. Line numbers move, so this is a conversation
# aid rather than a hard gate - a stale entry shows up as a new pair and gets looked at again.
KNOWN = {
    (310, 2910), (311, 659), (311, 2517), (312, 2851), (315, 365), (316, 2864),
    (319, 530), (320, 2837), (659, 2517), (849, 852), (1387, 2322), (2953, 3007),
}

def main():
    src = open("src/exec.c").read()
    pats = []
    for m in re.finditer(r"\(\s*insn\s*&\s*0x([0-9A-Fa-f]+)u?\s*\)\s*==\s*0x([0-9A-Fa-f]+)u?", src):
        line = src[:m.start()].count("\n") + 1
        pats.append((line, int(m.group(1), 16), int(m.group(2), 16)))

    pairs = []
    for i, (la, ma, va) in enumerate(pats):
        for lb, mb, vb in pats:
            if la >= lb:
                continue
            if (va & ma & mb) != (vb & ma & mb):
                continue
            if (va & (ma | mb)) == (vb & (ma | mb)):
                pairs.append((la, lb, ma, va, mb, vb))

    print(f"mask-audit: {len(pats)} handlers, {len(pairs)} overlapping pairs")
    unknown = [p for p in pairs if (p[0], p[1]) not in KNOWN]
    for la, lb, ma, va, mb, vb in unknown:
        print(f"  NEW line {la} (0x{ma:08x} == 0x{va:08x}) vs line {lb} (0x{mb:08x} == 0x{vb:08x})")
        print(f"      one of them may be claiming the other's instructions")
    if not unknown:
        print("  all overlapping pairs are ones already looked at")
    return 1 if unknown else 0

if __name__ == "__main__":
    sys.exit(main())
