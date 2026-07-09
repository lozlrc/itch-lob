#!/usr/bin/env python3
"""Independent Python reference implementation for one symbol's book.

Replays the same capture with a dict-based book and prints the same
DEPTH lines as `itchlob --symbol S --limit N --depth K`, so

    ./itchlob data/DAY.NASDAQ_ITCH50 --limit 20000000 --symbol AAPL > /tmp/cpp.txt
    python3 scripts/crosscheck.py data/DAY.NASDAQ_ITCH50 AAPL 20000000 > /tmp/py.txt
    diff <(grep '^[BA] ' /tmp/cpp.txt) <(grep '^[BA] ' /tmp/py.txt)

an empty diff = two independent implementations agree on the book.
"""
import struct
import sys
from collections import defaultdict

def main() -> None:
    if len(sys.argv) < 4:
        sys.exit(f"usage: {sys.argv[0]} <itch50-file> <symbol> <limit> [depth=10]")
    path, symbol, limit = sys.argv[1], sys.argv[2], int(sys.argv[3])
    depth = int(sys.argv[4]) if len(sys.argv) > 4 else 10

    be16 = struct.Struct(">H").unpack_from
    be32 = struct.Struct(">I").unpack_from
    be64 = struct.Struct(">Q").unpack_from

    target = None                       # stock_locate for `symbol`
    orders = {}                         # ref -> [side, price, shares]
    levels = defaultdict(int)           # (side, price) -> qty

    def reduce(ref: int, dec: int, full: bool) -> None:
        o = orders.get(ref)
        if o is None:
            return
        d = o[2] if full else min(dec, o[2])
        o[2] -= d
        levels[(o[0], o[1])] -= d
        if o[2] == 0:
            if levels[(o[0], o[1])] == 0:
                del levels[(o[0], o[1])]
            del orders[ref]

    n = 0
    with open(path, "rb", buffering=1 << 22) as f:
        while n < limit:
            hdr = f.read(2)
            if len(hdr) < 2:
                break
            (ln,) = be16(hdr)
            m = f.read(ln)
            if len(m) < ln:
                break
            n += 1
            t = m[0:1]
            if t == b"R":
                if m[11:19].rstrip() == symbol.encode():
                    (target,) = be16(m, 1)
                continue
            if target is None or be16(m, 1)[0] != target:
                continue
            if t in (b"A", b"F"):
                ref, side = be64(m, 11)[0], (0 if m[19:20] == b"B" else 1)
                shares, price = be32(m, 20)[0], be32(m, 32)[0]
                orders[ref] = [side, price, shares]
                levels[(side, price)] += shares
            elif t in (b"E", b"C", b"X"):
                reduce(be64(m, 11)[0], be32(m, 19)[0], False)
            elif t == b"D":
                reduce(be64(m, 11)[0], 0, True)
            elif t == b"U":
                orig, new = be64(m, 11)[0], be64(m, 19)[0]
                o = orders.get(orig)
                if o is None:
                    continue
                side = o[0]
                reduce(orig, 0, True)
                shares, price = be32(m, 27)[0], be32(m, 31)[0]
                orders[new] = [side, price, shares]
                levels[(side, price)] += shares

    print(f"DEPTH {symbol} after {n} msgs")
    bids = sorted((p for (s, p) in levels if s == 0), reverse=True)[:depth]
    asks = sorted(p for (s, p) in levels if s == 1)[:depth]
    for p in bids:
        print(f"B {p / 10000:.4f} {levels[(0, p)]}")
    for p in asks:
        print(f"A {p / 10000:.4f} {levels[(1, p)]}")

if __name__ == "__main__":
    main()
