#!/usr/bin/env bash
# 在 Linux / WSL 内编译并运行 minirpc 的 C 测试
#
# 单独运行：bash tools/compile.sh
# 通常由 tools/build.sh 调用。

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
mkdir -p build

INC="-Iinclude -Ibench/esp32-c5/gen -Ibuild/gen -Ithird_party/nanopb"
OPT="-std=c99 -O2 -Wall -Wextra -Wno-unused-parameter"

# nanopb 运行时单独编译，避免第三方代码的告警淹没自有代码的告警
echo "-- 编译 nanopb 运行时 --"
gcc -std=c99 -O2 -Ithird_party/nanopb -c third_party/nanopb/pb_common.c -o build/pb_common.o
gcc -std=c99 -O2 -Ithird_party/nanopb -c third_party/nanopb/pb_encode.c -o build/pb_encode.o
gcc -std=c99 -O2 -Ithird_party/nanopb -c third_party/nanopb/pb_decode.c -o build/pb_decode.o

NANOPB_OBJ="build/pb_common.o build/pb_encode.o build/pb_decode.o"
CORE_SRC="src/minirpc.c src/minirpc_frame.c src/minirpc_link.c bench/esp32-c5/gen/mrpc_service.c build/gen/minirpc.pb.c"

echo "-- 编译 test_core --"
gcc $OPT $INC -o build/test_core bench/esp32-c5/tests/test_core.c $CORE_SRC $NANOPB_OBJ

echo "-- 编译 test_frame --"
gcc $OPT $INC -o build/test_frame tests/test_frame.c src/minirpc_frame.c

echo "-- 编译 test_wire --"
gcc $OPT $INC -o build/test_wire bench/esp32-c5/tests/test_wire.c build/gen/minirpc.pb.c $NANOPB_OBJ

echo
echo "===== test_core ====="
./build/test_core
echo
echo "===== test_frame ====="
./build/test_frame
echo
echo "===== test_wire（与 Python protobuf 逐字节比对） ====="
./build/test_wire
