#!/bin/sh
# Desktop tests for the MPE routing logic. Needs only a C++17 compiler.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT="$ROOT/tests/build"
mkdir -p "$OUT"
CXX=${CXX:-c++}
"$CXX" -std=c++17 -Wall -Wextra -O1 -g -fsanitize=address,undefined -I"$ROOT/shared" \
    "$ROOT/tests/test_router.cpp" -o "$OUT/test_router" -ldl
"$OUT/test_router"
"$CXX" -std=c++17 -Wall -Wextra -I"$ROOT/shared" "$ROOT/tests/test_alsa_abi.cpp" -o "$OUT/test_alsa_abi" -ldl
"$OUT/test_alsa_abi"

# MPE Stack: needs only the SDK's VST2 header (tools/setup_sdk.sh).
FW="$ROOT/third_party/mpc-plugin-builder-sdk/framework"
if [ -f "$FW/mpc_vst2_abi.h" ]; then
    S="$OUT/stack"; mkdir -p "$S"
    LIB="-std=c++17 -Wall -Wextra -O1 -g -shared -fPIC -fvisibility=hidden"
    "$CXX" $LIB -fsanitize=address,undefined -I"$FW" -I"$ROOT/shared" "$ROOT/stack/MPEStack.cpp" -o "$S/stack.so" -ldl
    "$CXX" $LIB -I"$FW" "$ROOT/tests/fake_inner.cpp" -o "$S/inner.so"
    printf 'innernative = inner.so\nname = Fake Stack\nvendor = MPE Tools\nuid = 0x4D703032\ncopies = 4\nbase = 8\noutbend = 2\n' > "$S/stack.cfg"
    "$CXX" -std=c++17 -Wall -Wextra -g -fsanitize=address,undefined -I"$FW" "$ROOT/tests/test_stack.cpp" -o "$OUT/test_stack" -ldl
    "$OUT/test_stack" "$S"
else
    echo "test_stack: skipped (run tools/setup_sdk.sh first)"
fi
