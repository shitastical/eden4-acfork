#!/bin/bash
# Self-contained local Dynarmic regression: build everything, generate deterministic
# zstd inputs, derive expected hashes from the reference mode, and run the matrix.
set -euo pipefail

HARNESS="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HARNESS/../.." && pwd)"
cd "$HARNESS"

WRAP="$(mktemp -d)"
trap 'rm -rf "$WRAP"' EXIT
if ! command -v clang-21 >/dev/null 2>&1; then
    for pair in clang-21:clang clang-21:clang-18 ld.lld-21:ld.lld ld.lld-21:ld.lld-18 \
                llvm-objcopy-21:llvm-objcopy llvm-objcopy-21:llvm-objcopy-18; do
        name=${pair%%:*}; fallback=${pair#*:}
        if command -v "$fallback" >/dev/null 2>&1 && [ ! -e "$WRAP/$name" ]; then
            printf '#!/bin/sh\nexec %s "$@"\n' "$(command -v "$fallback")" > "$WRAP/$name"
            chmod +x "$WRAP/$name"
        fi
    done
fi
export PATH="$WRAP:$PATH"

mkdir -p data
python3 - <<'PY'
from pathlib import Path
p = Path('data/input.bin')
q = Path('data/input2.bin')
if not p.exists():
    p.write_bytes(bytes((i * 37 + 11) & 255 for i in range(1 << 20)))
if not q.exists():
    q.write_bytes(bytes((i * 91 + 5) & 255 for i in range(1 << 20)))
PY
[ -f data/a.zst ] || zstd -q -f -o data/a.zst data/input.bin
[ -f data/b.zst ] || zstd -q -f -o data/b.zst data/input2.bin

./build_dynarmic.sh > /dev/null
./build_harness.sh > /dev/null
(cd guest && ./build_guest.sh > /dev/null)
(cd guest && VARIANT=_x1 EXTRA_DEFS='-DFORCE_HUFFMAN=1' ./build_guest.sh > /dev/null)
(cd guest && VARIANT=_x2 EXTRA_DEFS='-DFORCE_HUFFMAN=2' ./build_guest.sh > /dev/null)
(cd guest && ./build_torture.sh > /dev/null)

expected() {
    ./build/harness --guest=guest/out/guest.bin --mode=ref --input="$1" 2>&1 |
        grep -a 'mode=' | tail -1 | sed 's/.*checksum=\([0-9a-f]*\).*/\1/'
}
EA=$(expected data/a.zst)
EB=$(expected data/b.zst)
[ -n "$EA" ] && [ -n "$EB" ] || { echo 'failed to derive expected hashes'; exit 1; }

fail=0
total=0
for g in guest/out/guest.bin guest/out_x1/guest.bin guest/out_x2/guest.bin; do
    for m in ref packed direct; do
        for sh in "" "--shuffle"; do
            for ra in "" "--noregalloc" "--nofreemoves" "--nor13"; do
                for pair in "data/a.zst $EA" "data/b.zst $EB"; do
                    set -- $pair
                    out=$(timeout 120 ./build/harness --guest="$g" --mode="$m" "$sh" $ra \
                        --input="$1" --expect="$2" 2>&1 | grep -a 'mode=' | tail -1)
                    total=$((total + 1))
                    if ! echo "$out" | grep -q ' OK'; then
                        fail=$((fail + 1))
                        echo "FAIL: $g $m $sh $ra $1 :: $out" | cut -c1-260
                    fi
                done
            done
        done
    done
done

# Fastmem: the same zstd workload through the direct load/store path. Identity mapping only;
# the harness rejects --shuffle with this mode.
for g in guest/out/guest.bin guest/out_x1/guest.bin guest/out_x2/guest.bin; do
    for ra in "" "--noregalloc" "--nofreemoves" "--nor13"; do
        for pair in "data/a.zst $EA" "data/b.zst $EB"; do
            set -- $pair
            out=$(timeout 120 ./build/harness --guest="$g" --mode=fastmem $ra \
                --input="$1" --expect="$2" 2>&1 | grep -a 'mode=' | tail -1)
            total=$((total + 1))
            if ! echo "$out" | grep -q ' OK'; then
                fail=$((fail + 1))
                echo "FAIL: $g fastmem $ra $1 :: $out" | cut -c1-260
            fi
        done
    done
done

ref=$(./build/harness --torture --mode=ref --noregalloc --shuffle --input=x 2>&1 |
    grep -a 'torture mode' | sed 's/.*status=[0-9]* //;s/ cb=.*//')
tf=0
for sh in "" "--shuffle"; do
    for ra in "" "--noregalloc" "--nofreemoves"; do
        for m in ref packed direct; do
            got=$(timeout 90 ./build/harness --torture --mode="$m" --input=x $sh $ra 2>&1 |
                grep -a 'torture mode' | sed 's/.*status=[0-9]* //;s/ cb=.*//')
            [ "$got" = "$ref" ] || { tf=$((tf + 1)); echo "TORTURE MISMATCH: $m $sh $ra"; }
        done
    done
done

echo "zstd runs: $total, failures: $fail"
echo "torture failures: $tf"
[ "$fail" -eq 0 ] && [ "$tf" -eq 0 ]
