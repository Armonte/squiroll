#!/usr/bin/env bash
# tools/gekko_sparse_test.sh [matches]   rollback save test, natively on Linux
set -euo pipefail
cd "$(dirname "$0")/.."
G=deps/GekkoNet/GekkoLib; out="$(mktemp -d)"; trap 'rm -rf "${out:?}"' EXIT
g++ -std=c++20 -O2 -w -DGEKKONET_NO_ASIO -DGEKKONET_STATIC -I "$G/include" -I "$G/thirdparty" \
    tools/gekko_sparse_test.cpp "$G"/src/*.cpp -o "$out/test"
# One process per setting; GekkoNet's own handshake lines are left out.
for depth in 1 4 0; do "$out/test" "${1:-400}" "$depth" > "$out/$depth.log" 2>&1 & done
wait
for depth in 1 4 0; do
  echo "== sparse_saving_depth=$depth"
  grep -v 'OnSyncRequest\|dropped packet' "$out/$depth.log"
done
! grep -L 'failures: 0$' "$out"/*.log | grep -q .
