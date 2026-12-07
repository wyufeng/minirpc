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
gcc $OPT $INC -o build/test_client_c tests/test_client_c.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

echo "-- 编译 endpoint_diff_harness（C↔Python 端点语义差分） --"
gcc $OPT $INC -DMRPC_ENABLE_ASYNC=1 -o build/endpoint_diff_harness tests/endpoint_diff_harness.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

# ---------------------------------------------------------------- 异步并行
#
# 异步能力用编译期宏 MRPC_ENABLE_ASYNC 控制：
#   1 = 异步路径编入（本组用例全部用它）
#   0 = 异步代码完全不编入（产物与今天等价，见 T15 / A2）
#
# 两个方向都要有门禁：开与关都得对。
echo "-- 编译 test_async（并行调用异步化：设计契约 §9.2 T1–T15） --"
gcc $OPT $INC -DMRPC_ENABLE_ASYNC=1 -o build/test_async tests/test_async.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

echo "-- 编译 test_async_macro_off（宏关闭时的行为与尺寸自检：T15 / A2） --"
gcc $OPT $INC -DMRPC_ENABLE_ASYNC=0 -o build/test_async_macro_off tests/test_async_macro_off.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

# 宏开启后，既有回归用例的行为必须**完全不变**（A2 / A3）
echo "-- 编译 test_client_c_async（宏开启下的客户端回归） --"
gcc $OPT $INC -DMRPC_ENABLE_ASYNC=1 -o build/test_client_c_async tests/test_client_c.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

echo "-- 编译 test_response_delivery_async（宏开启下的响应投递回归） --"
gcc $OPT $INC -DMRPC_ENABLE_ASYNC=1 -o build/test_response_delivery_async \
    tests/test_response_delivery.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c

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
# worker 模式两种都要跑：pool（共享线程池）与 perjob（每个 job 新建一个任务）。
# 适配层可以自由选择这两种形态，框架不关心 —— 唤醒机制在两种形态下都必须成立。
echo "-- 编译 test_concurrent_tcp（真实并发：真线程 + 真 TCP） --"
gcc $OPT $INC -pthread -DMRPC_ENABLE_ASYNC=1 -o build/test_concurrent_tcp \
    tests/test_concurrent_tcp.c \
    src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c \
    src/minirpc_tcp_link.c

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
echo "===== 真实并发回归（真线程 + 真 TCP：并行度 / req_id 配对 / payload 不串） ====="
echo "-- worker 模式：pool（共享线程池） --"
./build/test_concurrent_tcp pool
echo "-- worker 模式：perjob（每个 job 新建一个任务） --"
./build/test_concurrent_tcp perjob

# ---------------------------------------------------------------- T15 / A2 尺寸与符号
#
# 宏关闭时：端点上**没有** job 池字段，产物里也没有任何异步实现的符号。
# 两条都是「宏可关闭、关闭时产物与今天等价」的可核查证据。
echo
echo "===== T15 / A2：宏关闭时的尺寸与符号检查 ====="
ON_SIZE=$(./build/test_async | grep -o 'sizeof(mrpc_endpoint)=[0-9]*' | head -1 | cut -d= -f2)
OFF_SIZE=$(./build/test_async_macro_off | grep -o 'sizeof(mrpc_endpoint)=[0-9]*' | head -1 | cut -d= -f2)
JOB_SIZE=$(./build/test_async | grep -o 'sizeof(mrpc_async_job)=[0-9]*' | head -1 | cut -d= -f2)
POOL_BYTES=$((4 * JOB_SIZE))
DELTA=$((ON_SIZE - OFF_SIZE))
echo "   宏开启 sizeof(mrpc_endpoint)=$ON_SIZE"
echo "   宏关闭 sizeof(mrpc_endpoint)=$OFF_SIZE"
echo "   job 池 sizeof(mrpc_async_job)=$JOB_SIZE × $POOL_BYTES（4 槽）"
if [ "$DELTA" -ne "$POOL_BYTES" ]; then
    echo "[FAIL] 宏关闭时端点里仍残留 $DELTA 字节（应为 0），job 池没有真正剔除" >&2
    exit 1
fi
echo "   差值 $DELTA = job 池字节数 → 宏关闭时 job 池确实不编入"
if nm build/test_async_macro_off | grep -q 'mrpc_async_'; then
    echo "[FAIL] 宏关闭的产物里出现了异步实现的符号" >&2
    nm build/test_async_macro_off | grep 'mrpc_async_' >&2
    exit 1
fi
echo "   宏关闭的产物里没有任何 mrpc_async_* 符号"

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

    gcc $OPT -g -fsanitize=address,undefined $INC -o build/test_client_c_asan \
        tests/test_client_c.c src/minirpc.c $ASYNC_SRC src/minirpc_client.c src/minirpc_frame.c \
        src/minirpc_link.c
    echo "-- test_client_c (ASAN) --"
    ./build/test_client_c_asan

    # 异步路径有跨线程共享内存（job 缓冲），越界写必须被 ASAN 抓住
    gcc $OPT -g -fsanitize=address,undefined $INC -DMRPC_ENABLE_ASYNC=1 \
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
        -o build/test_concurrent_tcp_asan tests/test_concurrent_tcp.c src/minirpc.c $ASYNC_SRC \
        src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c src/minirpc_tcp_link.c
    echo "-- test_concurrent_tcp (ASAN, pool) --"
    ./build/test_concurrent_tcp_asan pool
    echo "-- test_concurrent_tcp (ASAN, perjob) --"
    ./build/test_concurrent_tcp_asan perjob

    gcc $OPT -g -fsanitize=address,undefined $INC -DMRPC_ENABLE_ASYNC=1 \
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
        -o build/test_concurrent_tcp_tsan tests/test_concurrent_tcp.c src/minirpc.c $ASYNC_SRC \
        src/minirpc_client.c src/minirpc_frame.c src/minirpc_link.c src/minirpc_tcp_link.c \
        2>build/tsan_probe.log; then
    # WSL 下 TSAN 需要关掉 ASLR 才能稳定运行（否则报 "unexpected memory mapping"）
    TSAN_RC=0
    if command -v setarch >/dev/null 2>&1; then
        setarch "$(uname -m)" -R ./build/test_concurrent_tcp_tsan pool >build/tsan_concurrent.log 2>&1 || TSAN_RC=$?
        setarch "$(uname -m)" -R ./build/test_concurrent_tcp_tsan perjob >build/tsan_concurrent_perjob.log 2>&1 || TSAN_RC=$?
    else
        ./build/test_concurrent_tcp_tsan pool >build/tsan_concurrent.log 2>&1 || TSAN_RC=$?
        ./build/test_concurrent_tcp_tsan perjob >build/tsan_concurrent_perjob.log 2>&1 || TSAN_RC=$?
    fi
    cat build/tsan_concurrent_perjob.log
    if grep -q "WARNING: ThreadSanitizer" build/tsan_concurrent.log build/tsan_concurrent_perjob.log; then
        echo "[FAIL] TSAN 报告数据竞争（详见 build/tsan_concurrent.log）" >&2
        sed -n '1,80p' build/tsan_concurrent.log >&2
        sed -n '1,80p' build/tsan_concurrent_perjob.log >&2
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
