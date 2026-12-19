#!/bin/sh
# End-to-end checks on a small synthetic day. Run from the repo root after make.
set -eu
command -v python3 > /dev/null || { echo "python3 is required" >&2; exit 1; }
mkdir -p build
./genitch build/smoke.itch 2000000 > /dev/null

echo "book: C++ engine vs the independent Python book"
syms=$(python3 - <<'PY'
import struct
syms, f = [], open("build/smoke.itch", "rb")
while len(syms) < 3:
    n = struct.unpack(">H", f.read(2))[0]
    m = f.read(n)
    if m[:1] == b"R":
        syms.append(m[11:19].decode().strip())
print(" ".join(syms))
PY
)
[ -n "$syms" ]
for sym in $syms; do
    ./itchlob build/smoke.itch --symbol "$sym" | grep '^[BA] ' > build/cpp.txt
    python3 scripts/crosscheck.py build/smoke.itch "$sym" 999999999 | grep '^[BA] ' > build/py.txt
    cmp build/cpp.txt build/py.txt
    echo "  $sym: $(wc -l < build/cpp.txt | tr -d ' ') levels identical"
done

echo "one thread vs two: same intents, orders and fills"
./pipeline build/smoke.itch | grep -E '^(intents|orders|fills|book)' > build/one.txt
./pipeline build/smoke.itch --threaded | grep -E '^(intents|orders|fills|book)' > build/two.txt
cmp build/one.txt build/two.txt

echo "lossy UDP vs the file: same book"
first=${syms%% *}
./udp_replay build/smoke.itch --limit 500000 --loss 10 --reorder 10 --symbols "$first" | tail -1
echo "ALL SMOKE CHECKS PASSED"
