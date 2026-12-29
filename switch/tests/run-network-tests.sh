#!/usr/bin/env bash
# Host test of the runtime's blocking receives, server hang-ups and quiet reconnects. Needs clang++ on x86-64
# Linux (WSL is fine) and a staged runtime (an AIO work folder's ws/).
#
#   bash switch/tests/run-network-tests.sh <work>/ws
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
ws="$(cd "$1" && pwd)"
out="$(mktemp -d)"
rt="$ws/build/wiicompiled-fpscr/runtime"
cd "$out"
for source in "$here/network_receive_test.cpp" "$here/../src/dropin/tests/runtime_stubs.cpp" \
  "$rt/src/hle/net/network_core.cpp" "$rt/src/hle/net/network_socket.cpp" "$rt/src/product/base_product.cpp"; do
  clang++ -std=gnu++20 -O0 -march=haswell -w -DTARGET_PC -c "$source" \
    -I"$rt/include" -I"$rt/src" -I"$ws/switch/include" -I"$rt/third_party/toml11" &
done
for job in $(jobs -p); do wait "$job"; done
clang++ ./*.o -o network_receive_test
# Each part in a network of its own: WSL's mirrored one drops connections it should refuse, and shares its ports with
# Windows.
for part in receives reconnects waiting unanswered; do
  unshare -rn sh -c "ip link set lo up && exec ./network_receive_test $part" >$part 2>log-$part &
done
for job in $(jobs -p); do wait "$job" || failed=1; done
cat receives reconnects waiting unanswered log-*
[ -z "${failed-}" ]
cat log-* >log
grep -q 'login server: .*test refusal' "$out/log" && grep -q 'closed by the server' "$out/log" &&
  grep -q 'no answer within 15 s' "$out/log" && echo "PASS the log names all three"
