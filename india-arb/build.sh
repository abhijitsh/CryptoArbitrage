#!/usr/bin/env bash
# Build and run the test suite.
#
# The PATH line is not optional. g++ loads libstdc++, libgcc and friends from
# mingw64/bin at process start; without that directory on PATH the compiler
# fails to launch and exits 1 with *no diagnostic output at all*, which looks
# exactly like a mysterious compiler bug. It isn't. It's a missing DLL path.
set -euo pipefail

export PATH="/c/msys64/mingw64/bin:$PATH"

cd "$(dirname "$0")"

CXX=${CXX:-g++}
STD=-std=c++20
WARN="-Wall -Wextra -Werror -Wshadow -Wconversion -Wsign-conversion"
OPT=${OPT:--O2}

echo "compiler: $($CXX --version | head -1)"
echo "target:   $($CXX -dumpmachine)"
echo

mkdir -p build

SUITES="test_book test_replay test_cost test_network"

for s in $SUITES; do
    echo "building $s..."
    $CXX $STD $OPT $WARN -o "build/$s.exe" "tests/$s.cpp"
done

echo "building apps..."
# -Wno-array-bounds: GCC 16 false positive on initializer_list -> vector at -O2
$CXX $STD $OPT -Wall -Wextra -Wno-array-bounds -o build/backtest.exe src/apps/backtest.cpp
$CXX $STD $OPT -Wall -Wextra -march=native -o build/bench_book.exe bench/bench_book.cpp
$CXX $STD $OPT -Wall -Wextra -o build/ingest.exe   src/apps/ingest.cpp
$CXX $STD $OPT -Wall -Wextra -Werror -o build/bookhealth.exe src/apps/bookhealth.cpp
$CXX $STD $OPT $WARN -o build/edge.exe src/apps/edge.cpp
# -lwebsockets: CoinDCX socket.io + WazirX raw WS.  -lcurl: the CoinDCX book seed only.
$CXX $STD $OPT -Wall -Wextra -Werror -o build/record.exe   src/apps/record.cpp -lwebsockets -lcurl
echo

rc=0
for s in $SUITES; do
    ./build/$s.exe || rc=1
done

echo
if [ $rc -eq 0 ]; then echo "ALL SUITES PASS"; else echo "SUITE FAILURES"; fi
exit $rc
