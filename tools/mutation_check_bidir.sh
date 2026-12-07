#!/usr/bin/env bash
# minirpc — 双向 RPC 阶段：变异测试自证（门禁强度）
#
# 用途
# ----
# 门禁（tools/build.sh）里的测试如果抓不住「把修法改回缺陷状态」的变异，
# 那么它守不住任何东西 —— 这正是 P0 第一版差分测试的教训
# （只比「吐出的帧」，漏检 3 个变异）。
#
# 本脚本的做法：
#   1. 把仓库的一份副本复制到 /tmp/mut（**不动工作区**）
#   2. 逐个把新代码「改回缺陷状态」（变异）
#   3. 重新编译并跑门禁里的相关测试，记录每个测试的退出码
#   4. 判据：**每个变异至少被抓到一次**（某个测试退出码非 0），
#      且**对照组（无变异）全部通过**（退出码全 0）
#
# 用法：
#   bash tools/mutation_check_bidir.sh
#
# 退出码 0 = 全部变异都被抓到且对照组通过（门禁强度合格）。
#
# 清单格式： 名称~文件~sed 表达式~说明
#   字段用 ~ 分隔（sed 表达式内部要用 | 作分隔符）。

set -u

SRC="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORK="${MUT_WORK:-/tmp/mut}"
PRISTINE="${WORK}_pristine"

PYTHON_BIN="python3"
command -v "$PYTHON_BIN" >/dev/null 2>&1 || PYTHON_BIN="python"

C_MUTATIONS=(
"alloc_ignores_inflight~src/minirpc.c~s|!mrpc_endpoint_is_tracked(ep, rid) && !mrpc_client_req_id_in_use(ep, rid)|!mrpc_endpoint_is_tracked(ep, rid)|~req_id 分配器不再避开客户端在途表（决策四）"
"dispatch_skips_inflight~src/minirpc.c~s|if (mrpc_client_deliver_response(ep, req_id, type, payload, payload_len)) {|if (0) {|~分流不再查客户端在途表（响应送不到客户端回调）"
"poll_no_expire~src/minirpc.c~s|mrpc_client_expire(ep);|(void)0;|~poll 不再回收超时调用（A7）"
"timeout_status_ok~src/minirpc_client.c~s|r.status = MRPC_ERR_TIMEOUT;|r.status = MRPC_OK;|~超时回调的状态码写成 MRPC_OK（A7）"
"error_code_unsigned~src/minirpc_client.c~s|return (int)(int16_t)raw;|return (int)raw;|~错误码按无符号解析（M-2 同源缺陷）"
"client_codec_always_wire~src/minirpc_client.c~s|return mrpc_codec_select(&ep->neg, capable);|return MRPC_CODEC_WIRE;|~客户端方向永远不用 LAYOUT（A8）"
"decode_ret_no_capacity_check~src/minirpc_client.c~s|if ((size_t)need > (size_t)ret_cap) {|if (0) {|~框架不再校验 decode_ret 的目标缓冲容量"
"inflight_ignores_req_id~src/minirpc_client.c~s|ep->inflight\[i\].req_id == req_id|1|~在途表按 req_id 匹配被去掉（响应会错配）"
"error_frame_treated_as_response~src/minirpc_client.c~s|if (type == MRPC_MSG_RESPONSE) {|if (1) {|~ERROR 帧被当成正常响应"
)

PY_MUTATIONS=(
"server_unknown_method_code~python/minirpc/server.py~s|self._send_error(method_id, req_id, MRPC_ERR_UNKNOWN_METHOD)|self._send_error(method_id, req_id, 0)|~未知方法的错误码改成 0（A6）"
"server_error_payload_bigendian~python/minirpc/server.py~s|struct.pack(\"<h\", code)|struct.pack(\">h\", code)|~ERROR 载荷改成大端（编码不一致，A6）"
"server_impl_error_code~python/minirpc/server.py~s|self._send_error(method_id, req_id, MRPC_ERR_IMPL)|self._send_error(method_id, req_id, MRPC_ERR_UNKNOWN_METHOD)|~实现失败的错误码改成 -1（A6）"
"server_decode_error_code~python/minirpc/server.py~s|self._send_error(method_id, req_id, MRPC_ERR_DECODE)|self._send_error(method_id, req_id, MRPC_ERR_UNKNOWN_METHOD)|~解码失败的错误码改成 -1（A6）"
"server_no_response~python/minirpc/server.py~s|self._link.send_frame(build_frame(method_id, req_id, MsgType.RESPONSE, ret))|pass|~服务端不回响应（A4/A6）"
"client_ignores_req_id~python/minirpc/client.py~s|if rid != req_id:|if False:|~客户端不再按 req_id 匹配响应（配对语义破坏）"
)

# ------------------------------------------------------------ 构建与运行

build_c() {
    local dir="$1"
    gcc -std=c99 -O2 -Wall -Wextra -Wno-unused-parameter -I"$dir/include" \
        -o "$dir/build/test_client_c" "$dir/tests/test_client_c.c" \
        "$dir/src/minirpc.c" "$dir/src/minirpc_client.c" "$dir/src/minirpc_frame.c" \
        "$dir/src/minirpc_link.c" || return 1
    gcc -std=c99 -O2 -Wall -Wextra -Wno-unused-parameter -I"$dir/include" \
        -o "$dir/build/endpoint_diff_harness" "$dir/tests/endpoint_diff_harness.c" \
        "$dir/src/minirpc.c" "$dir/src/minirpc_client.c" "$dir/src/minirpc_frame.c" \
        "$dir/src/minirpc_link.c" || return 1
    return 0
}

# 跑门禁里与本阶段相关的三个测试；输出形如 "client_c=0 diff=0 py_server=1"
run_tests() {
    local dir="$1"
    local out=""
    local rc

    "$dir/build/test_client_c" >"$dir/log_client_c.txt" 2>&1
    rc=$?
    out="$out client_c=$rc"

    "$PYTHON_BIN" "$dir/tests/test_endpoint_diff.py" \
        --harness "$dir/build/endpoint_diff_harness" >"$dir/log_diff.txt" 2>&1
    rc=$?
    out="$out diff=$rc"

    "$PYTHON_BIN" "$dir/tests/test_python_server.py" >"$dir/log_py_server.txt" 2>&1
    rc=$?
    out="$out py_server=$rc"

    echo "$out"
}

all_zero() {
    local v
    for v in $1; do
        case "$v" in
            *=0) ;;
            *) return 1 ;;
        esac
    done
    return 0
}

# ------------------------------------------------------------ 主流程

echo "== prepare workspace: $WORK =="
rm -rf "$WORK" "$PRISTINE"
mkdir -p "$PRISTINE"
cp -r "$SRC/include" "$SRC/src" "$SRC/python" "$SRC/tests" "$PRISTINE/"
mkdir -p "$PRISTINE/build"

echo
echo "===== control group (no mutation) ====="
rm -rf "$WORK"
cp -r "$PRISTINE" "$WORK"
if ! build_c "$WORK"; then
    echo "[FAIL] control group build failed"
    exit 1
fi
CONTROL=$(run_tests "$WORK")
echo "control:$CONTROL"
if ! all_zero "$CONTROL"; then
    echo "[FAIL] control group is not green -- the gate itself is untrustworthy"
    exit 1
fi
echo "[ ok ] control group green"

caught=0
missed=0
total=0

run_mutation() {
    local name="$1"
    local file="$2"
    local expr="$3"
    local desc="$4"

    total=$((total + 1))
    rm -rf "$WORK"
    cp -r "$PRISTINE" "$WORK"
    if ! sed -i "$expr" "$WORK/$file"; then
        echo "[FAIL] $name: sed failed"
        missed=$((missed + 1))
        return
    fi
    if ! build_c "$WORK" >"$WORK/build.log" 2>&1; then
        echo "[caught] $name -- build failed (counted as caught)"
        echo "         $desc"
        caught=$((caught + 1))
        return
    fi
    local result
    result=$(run_tests "$WORK")
    if all_zero "$result"; then
        echo "[MISSED] $name -- all tests still pass: $result"
        echo "          $desc"
        missed=$((missed + 1))
    else
        echo "[caught] $name -- $result"
        echo "         $desc"
        caught=$((caught + 1))
    fi
}

echo
echo "===== C-side mutations ====="
for entry in "${C_MUTATIONS[@]}"; do
    IFS='~' read -r name file expr desc <<<"$entry"
    run_mutation "$name" "$file" "$expr" "$desc"
done

echo
echo "===== Python-side mutations ====="
for entry in "${PY_MUTATIONS[@]}"; do
    IFS='~' read -r name file expr desc <<<"$entry"
    run_mutation "$name" "$file" "$expr" "$desc"
done

echo
echo "===== summary ====="
echo "mutations=$total caught=$caught missed=$missed"
if [ "$missed" -ne 0 ]; then
    echo "[FAIL] some mutations were not caught -- gate strength insufficient"
    exit 1
fi
echo "[ ok ] all mutations caught, control group green"
exit 0
