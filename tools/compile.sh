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
CORE_SRC="src/minirpc.c src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c bench/esp32-c5/gen/mrpc_service.c build/gen/minirpc.pb.c"

echo "-- 编译 test_core --"
gcc $OPT $INC -o build/test_core bench/esp32-c5/tests/test_core.c $CORE_SRC $NANOPB_OBJ

echo "-- 编译 test_frame --"
gcc $OPT $INC -o build/test_frame tests/test_frame.c src/minirpc_frame.c

echo "-- 编译 test_wire --"
gcc $OPT $INC -o build/test_wire bench/esp32-c5/tests/test_wire.c build/gen/minirpc.pb.c $NANOPB_OBJ

echo "-- 编译 test_runtime_safety（S-3 回归） --"
gcc $OPT $INC -o build/test_runtime_safety tests/test_runtime_safety.c \
    src/minirpc.c src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

echo "-- 编译 test_struct_fit（S-3 配套编译期断言） --"
gcc $OPT $INC -o build/test_struct_fit tests/test_struct_fit.c \
    src/minirpc.c src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c \
    bench/esp32-c5/gen/mrpc_service.c build/gen/minirpc.pb.c $NANOPB_OBJ

echo "-- 编译 test_negotiation（S-5 回归） --"
gcc $OPT $INC -o build/test_negotiation tests/test_negotiation.c \
    src/minirpc_link.c src/minirpc_frame.c

echo "-- 编译 test_forward_route（S-6 回归） --"
gcc $OPT $INC -o build/test_forward_route tests/test_forward_route.c \
    src/minirpc.c src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

echo "-- 编译 test_layout_guard（S-4 回归） --"
gcc $OPT $INC -o build/test_layout_guard tests/test_layout_guard.c \
    src/minirpc.c src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

echo "-- 编译 test_response_delivery（M-3 回归） --"
gcc $OPT $INC -o build/test_response_delivery tests/test_response_delivery.c \
    src/minirpc.c src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

echo "-- 编译 frame_diff_harness（C↔Python 帧解析器差分） --"
gcc $OPT $INC -o build/frame_diff_harness tests/frame_diff_harness.c src/minirpc_frame.c

echo "-- 编译 test_client_c（客户端方向回归） --"
gcc $OPT $INC -o build/test_client_c tests/test_client_c.c \
    src/minirpc.c src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

echo "-- 编译 endpoint_diff_harness（C↔Python 端点语义差分） --"
gcc $OPT $INC -o build/endpoint_diff_harness tests/endpoint_diff_harness.c \
    src/minirpc.c src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

echo
echo "===== test_core ====="
./build/test_core
echo
echo "===== test_frame ====="
./build/test_frame
echo
echo "===== test_runtime_safety（S-3 回归） ====="
./build/test_runtime_safety
echo
echo "===== test_struct_fit（真实结构体编译期断言） ====="
./build/test_struct_fit
echo
echo "===== test_negotiation（S-5 回归） ====="
./build/test_negotiation
echo
echo "===== test_forward_route（S-6 回归） ====="
./build/test_forward_route
echo
echo "===== test_layout_guard（S-4 回归） ====="
./build/test_layout_guard
echo
echo "===== test_response_delivery（M-3 回归） ====="
./build/test_response_delivery

echo
echo "===== test_client_c（客户端方向：调用 / req_id 唯一 / 超时 / LAYOUT） ====="
./build/test_client_c

echo
echo "===== test_wire（与 Python protobuf 逐字节比对） ====="
./build/test_wire
# ---------------------------------------------------------------- 差分测试
#
# C 与 Python 两侧的帧解析器必须逐字节对齐（0 分叉）。
# 差分测试是唯一能持续守住这条承诺的手段，因此它是构建门禁的一部分。
echo
echo "===== 帧解析器差分测试（C ↔ Python） ====="

# 选一个可用的 Python 3
if command -v python3 >/dev/null 2>&1; then
    PYTHON_BIN="python3"
elif command -v python >/dev/null 2>&1; then
    PYTHON_BIN="python"
else
    echo "找不到 python3，跳过差分测试" >&2
    exit 1
fi

"$PYTHON_BIN" tests/test_frame_diff.py --harness "$ROOT/build/frame_diff_harness"

# ---------------------------------------------------------------- 端点语义差分
#
# 帧解析器对齐了还不够：方法号怎么路由、req_id 怎么配对、错误码怎么给、
# 超时怎么回收 —— 这些才是跨语言调用真正依赖的行为，必须两侧一致。
# 差分测试是唯一能持续守住这条承诺的手段，因此它是构建门禁的一部分。
echo
echo "===== 端点语义差分测试（C ↔ Python） ====="
"$PYTHON_BIN" tests/test_endpoint_diff.py --harness "$ROOT/build/endpoint_diff_harness"

# ---------------------------------------------------------------- Python 侧回归
#
# S-8 / S-9（溢出裁剪）、M-17（payload 截断）、M-1 / M-2（客户端响应匹配与错误码）
# 都落在 Python 侧，必须由门禁守住，不能只靠人工回归。
echo
echo "===== Python 帧层回归测试（S-8 / S-9 / M-17） ====="
"$PYTHON_BIN" tests/test_python_frame.py

echo
echo "===== Python 客户端回归测试（M-1 / M-2） ====="
"$PYTHON_BIN" tests/test_python_client.py

echo
echo "===== Python 服务端回归测试（双向 RPC：服务端行为契约 / A4） ====="
"$PYTHON_BIN" tests/test_python_server.py

# ---------------------------------------------------------------- ASAN 复跑
#
# S-2（溢出下溢）/ S-3（栈写穿）这类内存缺陷，静态断言与普通运行都未必抓得到，
# 因此用 ASAN/UBSAN 再跑一遍关键用例。找不到 sanitizer 时只告警、不阻塞门禁。
echo
echo "===== ASAN/UBSAN 复跑 ====="
if gcc $OPT -g -fsanitize=address,undefined $INC -o build/test_frame_asan \
        tests/test_frame.c src/minirpc_frame.c 2>build/asan_probe.log; then
    echo "-- test_frame (ASAN) --"
    ./build/test_frame_asan
    gcc $OPT -g -fsanitize=address,undefined $INC -o build/test_runtime_safety_asan \
        tests/test_runtime_safety.c src/minirpc.c src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c
    echo "-- test_runtime_safety (ASAN) --"
    ./build/test_runtime_safety_asan
    for t in test_negotiation test_forward_route test_layout_guard test_response_delivery; do
        case "$t" in
            test_negotiation) srcs="src/minirpc_link.c src/minirpc_frame.c" ;;
            *) srcs="src/minirpc.c src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c" ;;
        esac
        gcc $OPT -g -fsanitize=address,undefined $INC -o "build/${t}_asan" "tests/${t}.c" $srcs
        echo "-- $t (ASAN) --"
        "./build/${t}_asan"
    done
    gcc $OPT -g -fsanitize=address,undefined $INC -o build/frame_diff_harness_asan \
        tests/frame_diff_harness.c src/minirpc_frame.c
    echo "-- 差分测试 (ASAN) --"
    "$PYTHON_BIN" tests/test_frame_diff.py --harness "$ROOT/build/frame_diff_harness_asan"

    gcc $OPT -g -fsanitize=address,undefined $INC -o build/test_client_c_asan \
        tests/test_client_c.c src/minirpc.c src/minirpc_client.c src/minirpc_frame.c \
        src/minirpc_link.c
    echo "-- test_client_c (ASAN) --"
    ./build/test_client_c_asan

    gcc $OPT -g -fsanitize=address,undefined $INC -o build/endpoint_diff_harness_asan \
        tests/endpoint_diff_harness.c src/minirpc.c src/minirpc_client.c src/minirpc_frame.c \
        src/minirpc_link.c
    echo "-- 端点语义差分 (ASAN) --"
    "$PYTHON_BIN" tests/test_endpoint_diff.py --harness "$ROOT/build/endpoint_diff_harness_asan"
else
    echo "当前 gcc 不支持 ASAN/UBSAN，跳过 sanitizer 复跑（见 build/asan_probe.log）"
fi
