#!/usr/bin/env bash
# 在 Linux / WSL 内编译并运行 minirpc 的 C 测试
#
# 单独运行：bash tools/compile.sh
# 通常由 tools/build.sh 调用。

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
mkdir -p build

INC="-Iinclude -Isrc -Iports/bsd_socket -Ibench/esp32-c5/gen -Ibuild/gen -Ithird_party/nanopb"
OPT="-std=c99 -O2 -Wall -Wextra -Wno-unused-parameter"

# nanopb 运行时单独编译，避免第三方代码的告警淹没自有代码的告警
echo "-- 编译 nanopb 运行时 --"
gcc -std=c99 -O2 -Ithird_party/nanopb -c third_party/nanopb/pb_common.c -o build/pb_common.o
gcc -std=c99 -O2 -Ithird_party/nanopb -c third_party/nanopb/pb_encode.c -o build/pb_encode.o
gcc -std=c99 -O2 -Ithird_party/nanopb -c third_party/nanopb/pb_decode.c -o build/pb_decode.o

NANOPB_OBJ="build/pb_common.o build/pb_encode.o build/pb_decode.o"

# 异步执行运行时：宏关闭时该文件不含任何代码（只有一行 typedef 兜底）。
# 所有编译了 src/minirpc.c 的目标都必须带上它，否则链接会缺符号。
ASYNC_SRC="src/minirpc_async.c"

CORE_SRC="src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c bench/esp32-c5/gen/mrpc_service.c build/gen/minirpc.pb.c"

echo "-- 编译 test_core --"
gcc $OPT $INC -o build/test_core bench/esp32-c5/tests/test_core.c $CORE_SRC $NANOPB_OBJ

echo "-- 编译 test_frame --"
gcc $OPT $INC -o build/test_frame tests/test_frame.c src/minirpc_frame.c

echo "-- 编译 test_wire --"
gcc $OPT $INC -o build/test_wire bench/esp32-c5/tests/test_wire.c build/gen/minirpc.pb.c $NANOPB_OBJ

echo "-- 编译 test_runtime_safety（S-3 回归） --"
gcc $OPT $INC -o build/test_runtime_safety tests/test_runtime_safety.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

echo "-- 编译 test_struct_fit（S-3 配套编译期断言） --"
gcc $OPT $INC -o build/test_struct_fit tests/test_struct_fit.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c \
    bench/esp32-c5/gen/mrpc_service.c build/gen/minirpc.pb.c $NANOPB_OBJ

echo "-- 编译 test_negotiation（S-5 回归） --"
gcc $OPT $INC -o build/test_negotiation tests/test_negotiation.c \
    src/minirpc_link.c src/minirpc_frame.c

echo "-- 编译 test_forward_route（S-6 回归） --"
gcc $OPT $INC -o build/test_forward_route tests/test_forward_route.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

echo "-- 编译 test_layout_guard（S-4 回归） --"
gcc $OPT $INC -o build/test_layout_guard tests/test_layout_guard.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

echo "-- 编译 test_response_delivery（M-3 回归） --"
gcc $OPT $INC -o build/test_response_delivery tests/test_response_delivery.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

echo "-- 编译 frame_diff_harness（C↔Python 帧解析器差分） --"
gcc $OPT $INC -o build/frame_diff_harness tests/frame_diff_harness.c src/minirpc_frame.c

echo "-- 编译 test_client_c（客户端方向回归） --"
gcc $OPT $INC -DMRPC_ASYNC_TICK=1 -o build/test_client_c tests/test_client_c.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

echo "-- 编译 test_push（服务端推送：方向位 / on_push 回调 / 不误执行本地 impl） --"
gcc $OPT $INC -o build/test_push tests/test_push.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

echo "-- 编译 endpoint_diff_harness（C↔Python 端点语义差分） --"
gcc $OPT $INC -DMRPC_ENABLE_ASYNC=1 -DMRPC_ASYNC_TICK=1 -o build/endpoint_diff_harness \
    tests/endpoint_diff_harness.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

# ---------------------------------------------------------------- 异步并行
#
# 异步能力用编译期宏 MRPC_ENABLE_ASYNC 控制：
#   1 = 异步路径编入（本组用例全部用它）
#   0 = 异步代码完全不编入（产物与今天等价，见 T15 / A2）
#
# 两个方向都要有门禁：开与关都得对。
echo "-- 编译 test_async（并行调用异步化：设计契约 §9.2 T1–T15） --"
gcc $OPT $INC -DMRPC_ENABLE_ASYNC=1 -DMRPC_ASYNC_TICK=1 -o build/test_async tests/test_async.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

echo "-- 编译 test_async_macro_off（宏关闭时的行为与尺寸自检：T15 / A2） --"
gcc $OPT $INC -DMRPC_ENABLE_ASYNC=0 -o build/test_async_macro_off tests/test_async_macro_off.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

# 宏开启后，既有回归用例的行为必须**完全不变**（A2 / A3）
echo "-- 编译 test_client_c_async（宏开启下的客户端回归） --"
gcc $OPT $INC -DMRPC_ENABLE_ASYNC=1 -DMRPC_ASYNC_TICK=1 -o build/test_client_c_async tests/test_client_c.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

echo "-- 编译 test_response_delivery_async（宏开启下的响应投递回归） --"
gcc $OPT $INC -DMRPC_ENABLE_ASYNC=1 -o build/test_response_delivery_async \
    tests/test_response_delivery.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

echo "-- 编译 test_tick_semantics（TICK=1：tick 判超时 / TICK=0：空桩不判） --"
gcc $OPT $INC -DMRPC_ASYNC_TICK=1 -o build/test_tick_semantics tests/test_tick_semantics.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c
gcc $OPT $INC -DMRPC_ASYNC_TICK=0 -o build/test_tick_semantics_stub tests/test_tick_semantics.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

echo "-- 编译 test_tick_all（框架注册表 + 统一时间驱动） --"
gcc $OPT $INC -DMRPC_ASYNC_TICK=1 -o build/test_tick_all tests/test_tick_all.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

# ---------------------------------------------------------------- 宏矩阵（4 组）
#
# MRPC_ENABLE_ASYNC × MRPC_ASYNC_TICK 的四种组合都必须能编译通过：
#
#   ASYNC | TICK | 行为
#   ------+------+-------------------------------------
#     0   |  0   | 纯同步，tick 空桩，移植方不挂
#     1   |  0   | 手动模式，测试用 mrpc_async_step() 推进
#     1   |  1   | 全自动，tick 挂在 timer / tick hook 上
#     0   |  1   | 只跑 client_expire + link flush，无 job 超时
#
# 宏关时 API 仍然存在（只是不生效），因此移植方代码不需要条件编译。
echo
echo "===== 宏矩阵编译（ASYNC × TICK 共 4 组） ====="
for combo in "0 0" "1 0" "1 1" "0 1"; do
    set -- $combo
    A=$1
    T=$2
    gcc $OPT $INC -DMRPC_ENABLE_ASYNC=$A -DMRPC_ASYNC_TICK=$T \
        -o "build/matrix_a${A}_t${T}" tests/test_tick_semantics.c \
        src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c
    echo "   ASYNC=$A TICK=$T 编译通过 ✓"
done

# ---------------------------------------------------------------- 真实并发回归
#
# test_async 覆盖的是**状态机逻辑**（单线程 + 假 OSAL 手动 drain，确定性）。
# 本用例覆盖的是它覆盖不到的三件事：
#   1. 真实线程：worker 与 poll 线程同时操作 job 池的竞态
#   2. 真实 TCP：字节流的粘包/半包、连接生命周期
#   3. 真实并发：多个客户端同时打耗时方法，服务端是否真的并行
#
# 它同时是唯一能抓到「OSAL lock/unlock 缺失导致的数据竞争」的用例
# （TSAN 复跑见门禁末尾），因此必须进构建门禁，不能只靠人工回归。
#
# v2 架构下只有一种形态：**全局 MQ + 固定 worker 池**。
# 适配层只提供「起 N 个常驻 worker」+「通知/等待」，没有 perjob 模式了。
echo "-- 编译 test_concurrent_tcp（真实并发：真线程 + 真 TCP） --"
gcc $OPT $INC -pthread -DMRPC_ENABLE_ASYNC=1 -DMRPC_ASYNC_TICK=1 -o build/test_concurrent_tcp \
    tests/test_concurrent_tcp.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c \
    ports/bsd_socket/minirpc_tcp_link.c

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
echo "===== 服务端推送回归（方向位 / on_push / 不误执行本地 impl） ====="
./build/test_push

echo
echo "===== 并行调用异步化（T1–T15：OSAL 注入 / 状态机 / 背压 / 超时 / 乱序） ====="
./build/test_async

echo
echo "===== 并行调用异步化：宏关闭自检（T15 / A2） ====="
./build/test_async_macro_off

echo
echo "===== 宏开启下的既有回归（A2 / A3：行为不得漂移） ====="
./build/test_client_c_async
./build/test_response_delivery_async

echo
echo "===== tick 语义回归（TICK=1 判超时 / TICK=0 空桩不判） ====="
./build/test_tick_semantics
./build/test_tick_semantics_stub

echo
echo "===== 统一时间驱动回归（注册表 / tick_all / deinit 摘表） ====="
./build/test_tick_all

echo
echo "===== 真实并发回归（真线程 + 真 TCP：并行度 / req_id 配对 / payload 不串） ====="
echo "-- 全局 MQ + 固定 worker 池（M=4 / D=8） --"
./build/test_concurrent_tcp

# ---------------------------------------------------------------- T15 / A2 尺寸与符号
#
# 宏关闭时：端点上**没有**异步状态块，产物里也**没有**异步实现的符号。
#
# 两条都是「宏可关闭、关闭时产物与今天等价」的可核查证据。
#
# 尺寸核算（v2 架构）：
#   端点的异步状态收在**最后一个成员** mrpc_endpoint_async 里（头文件里有编译期断言保证），
#   所以：
#     宏开启：sizeof(endpoint) == offsetof(async) + sizeof(async)     —— 精确相等
#     宏关闭：sizeof(endpoint) == offsetof(async) + 对齐 padding      —— 只剩 0..7 字节
#   端点里**没有**全局 MQ —— 全局 MQ 是全局唯一的单份队列，
#   放在端点上就是纯浪费（D=8 时每端点多 2 KB）。
#
# 符号核算：
#   宏关闭时产物里只剩**公共 API 桩**（tx_send / flush / req_id_in_use / pool_* / step / ...），
#   这些必须存在（否则上层移植代码要条件编译）；
#   真正属于异步实现的符号（submit / worker_main / process / scan / mq_pop）
#   一个都不许出现。
echo
echo "===== T15 / A2：宏关闭时的尺寸与符号检查 ====="
ON_SIZE=$(./build/test_async | grep -o 'sizeof(mrpc_endpoint)=[0-9]*' | head -1 | cut -d= -f2)
OFF_SIZE=$(./build/test_async_macro_off | grep -o 'sizeof(mrpc_endpoint)=[0-9]*' | head -1 | cut -d= -f2)
ASYNC_BLOCK=$(./build/test_async | grep -o 'sizeof(mrpc_endpoint_async)=[0-9]*' | head -1 | cut -d= -f2)
ASYNC_OFFSET=$(./build/test_async | grep -o 'offsetof(async)=[0-9]*' | head -1 | cut -d= -f2)
MQ_ITEM=$(./build/test_async | grep -o 'sizeof(mrpc_mq_item)=[0-9]*' | head -1 | cut -d= -f2)
MQ_DEPTH=$(./build/test_async | grep -o 'D(MQ)=[0-9]*' | head -1 | cut -d= -f2)
echo "   宏开启 sizeof(mrpc_endpoint)=$ON_SIZE"
echo "   宏关闭 sizeof(mrpc_endpoint)=$OFF_SIZE"
echo "   端点异步块 sizeof(mrpc_endpoint_async)=$ASYNC_BLOCK @ offset $ASYNC_OFFSET"
echo "   全局队列元素 sizeof(mrpc_mq_item)=$MQ_ITEM × $MQ_DEPTH 槽（全局单份，不在端点上）"

# 宏开启：异步块紧贴在端点尾部，中间没有空洞。
if [ $((ASYNC_OFFSET + ASYNC_BLOCK)) -ne "$ON_SIZE" ]; then
    echo "[FAIL] 宏开启时端点 = offset($ASYNC_OFFSET) + 块($ASYNC_BLOCK) != sizeof($ON_SIZE) —— 端点布局与设计不符" >&2
    exit 1
fi
echo "   宏开启：$ASYNC_OFFSET + $ASYNC_BLOCK = $ON_SIZE ✓（异步块紧贴端点尾部）"

# 宏关闭：端点只比「同步前缀 + 对齐 padding」大一点点，
# 也就是异步块的空间**确实没有被预留**。
PAD=$((OFF_SIZE - ASYNC_OFFSET))
if [ "$PAD" -lt 0 ] || [ "$PAD" -gt 7 ]; then
    echo "[FAIL] 宏关闭时端点尺寸 $OFF_SIZE 与同步前缀 $ASYNC_OFFSET 相差 $PAD 字节 —— 异步块的空间没被剔除" >&2
    exit 1
fi
echo "   宏关闭：$OFF_SIZE = 前缀 $ASYNC_OFFSET + 对齐 padding $PAD ✓（异步块空间已剔除）"

# 宏关闭的产物里，异步**实现**的符号一个都不许有。
# 公共 API 桩（tx_send / flush / req_id_in_use / pool_* / step / endpoint_*）
# 是必须保留的 —— 它们让上层移植代码不需要条件编译。
IMPL_SYMS=$(nm build/test_async_macro_off | grep -o 'mrpc_async_[a-z_]*' | sort -u \
    | grep -v -x -E 'mrpc_async_tx_send|mrpc_async_tx_flush|mrpc_async_req_id_in_use|mrpc_async_pool_init|mrpc_async_pool_shutdown|mrpc_async_pool_ready|mrpc_async_step|mrpc_async_queue_depth|mrpc_async_queue_capacity|mrpc_async_endpoint_pending|mrpc_async_endpoint_close|mrpc_async_lock|mrpc_async_unlock' || true)
if [ -n "$IMPL_SYMS" ]; then
    echo "[FAIL] 宏关闭的产物里出现了异步实现的符号：" >&2
    echo "$IMPL_SYMS" >&2
    exit 1
fi
echo "   宏关闭的产物里只有公共 API 桩，没有任何异步实现符号"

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

echo
echo "===== Python 服务端推送回归测试（方向位 / on_push 回调） ====="
"$PYTHON_BIN" tests/test_python_push.py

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
        tests/test_runtime_safety.c src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c \
        src/minirpc_link.c
    echo "-- test_runtime_safety (ASAN) --"
    ./build/test_runtime_safety_asan
    for t in test_negotiation test_forward_route test_layout_guard test_response_delivery; do
        case "$t" in
            test_negotiation) srcs="src/minirpc_link.c src/minirpc_frame.c" ;;
            *) srcs="src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c" ;;
        esac
        gcc $OPT -g -fsanitize=address,undefined $INC -o "build/${t}_asan" "tests/${t}.c" $srcs
        echo "-- $t (ASAN) --"
        "./build/${t}_asan"
    done
    gcc $OPT -g -fsanitize=address,undefined $INC -o build/frame_diff_harness_asan \
        tests/frame_diff_harness.c src/minirpc_frame.c
    echo "-- 差分测试 (ASAN) --"
    "$PYTHON_BIN" tests/test_frame_diff.py --harness "$ROOT/build/frame_diff_harness_asan"

    gcc $OPT -g -fsanitize=address,undefined $INC -DMRPC_ASYNC_TICK=1 -o build/test_client_c_asan \
        tests/test_client_c.c src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c \
        src/minirpc_link.c
    echo "-- test_client_c (ASAN) --"
    ./build/test_client_c_asan

    gcc $OPT -g -fsanitize=address,undefined $INC -o build/test_push_asan \
        tests/test_push.c src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c \
        src/minirpc_link.c
    echo "-- test_push (ASAN) --"
    ./build/test_push_asan

    # 异步路径有跨线程共享内存（job 缓冲），越界写必须被 ASAN 抓住
    gcc $OPT -g -fsanitize=address,undefined $INC -DMRPC_ENABLE_ASYNC=1 -DMRPC_ASYNC_TICK=1 \
        -o build/test_async_asan tests/test_async.c src/minirpc.c $ASYNC_SRC src/minirpc_client.c \
        src/minirpc_frame.c src/minirpc_link.c
    echo "-- test_async (ASAN) --"
    ./build/test_async_asan

    gcc $OPT -g -fsanitize=address,undefined $INC -DMRPC_ENABLE_ASYNC=0 \
        -o build/test_async_macro_off_asan tests/test_async_macro_off.c src/minirpc.c $ASYNC_SRC \
        src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c
    echo "-- test_async_macro_off (ASAN) --"
    ./build/test_async_macro_off_asan

    # 真实并发用例有跨线程共享内存（job 缓冲）+ socket 缓冲，越界写必须被 ASAN 抓住
    gcc $OPT -g -fsanitize=address,undefined $INC -pthread -DMRPC_ENABLE_ASYNC=1 \
        -DMRPC_ASYNC_TICK=1 \
        -o build/test_concurrent_tcp_asan tests/test_concurrent_tcp.c src/minirpc.c $ASYNC_SRC \
        src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c \
        ports/bsd_socket/minirpc_tcp_link.c
    echo "-- test_concurrent_tcp (ASAN) --"
    ./build/test_concurrent_tcp_asan

    gcc $OPT -g -fsanitize=address,undefined $INC -DMRPC_ENABLE_ASYNC=1 -DMRPC_ASYNC_TICK=1 \
        -o build/endpoint_diff_harness_asan tests/endpoint_diff_harness.c src/minirpc.c $ASYNC_SRC \
        src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c
    echo "-- 端点语义差分 (ASAN) --"
    "$PYTHON_BIN" tests/test_endpoint_diff.py --harness "$ROOT/build/endpoint_diff_harness_asan"
else
    echo "当前 gcc 不支持 ASAN/UBSAN，跳过 sanitizer 复跑（见 build/asan_probe.log）"
fi

# ---------------------------------------------------------------- TSAN 复跑
#
# 异步路径的整个存在理由就是跨线程共享 job 缓冲。
# 「worker_done 必须在 job->ret 写完之后置位」这条契约在单线程下是废话
# —— 只有 TSAN 真跑多线程才能证伪。
#
# TSAN 报出的竞争一律视为**门禁失败**（不是告警）：
# 竞态在 C5 那样的单核板子上可能"看起来没事"，但它是真 bug，
# 换个核数或换个调度时序就会变成响应错配。
echo
echo "===== TSAN 复跑（真实并发用例：数据竞争必须为 0） ====="
    if gcc $OPT -g -O1 -fsanitize=thread $INC -pthread -DMRPC_ENABLE_ASYNC=1 \
        -DMRPC_ASYNC_TICK=1 \
        -o build/test_concurrent_tcp_tsan tests/test_concurrent_tcp.c src/minirpc.c $ASYNC_SRC \
        src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c \
        ports/bsd_socket/minirpc_tcp_link.c \
        2>build/tsan_probe.log; then
    # WSL 下 TSAN 需要关掉 ASLR 才能稳定运行（否则报 "unexpected memory mapping"）
    TSAN_RC=0
    if command -v setarch >/dev/null 2>&1; then
        setarch "$(uname -m)" -R ./build/test_concurrent_tcp_tsan >build/tsan_concurrent.log 2>&1 || TSAN_RC=$?
    else
        ./build/test_concurrent_tcp_tsan >build/tsan_concurrent.log 2>&1 || TSAN_RC=$?
    fi
    cat build/tsan_concurrent.log
    if grep -q "WARNING: ThreadSanitizer" build/tsan_concurrent.log; then
        echo "[FAIL] TSAN 报告数据竞争（详见 build/tsan_concurrent.log）" >&2
        sed -n '1,80p' build/tsan_concurrent.log >&2
        exit 1
    fi
    if [ "$TSAN_RC" -ne 0 ]; then
        echo "[WARN] TSAN 运行异常退出（rc=$TSAN_RC），可能是环境问题而非用例失败（详见 build/tsan_concurrent.log）"
    else
        echo "   TSAN：0 处数据竞争"
    fi
else
    echo "当前 gcc 不支持 TSAN，跳过（见 build/tsan_probe.log）"
fi
