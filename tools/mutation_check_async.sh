#!/usr/bin/env bash
# minirpc — 异步并行阶段：变异测试自证（门禁强度）
#
# 用途
# ----
# 门禁（tools/build.sh）里的测试如果抓不住「把修法改回缺陷状态」的变异，
# 那么它守不住任何东西 —— 这正是 P0 第一版差分测试的教训。
#
# 本脚本的做法（沿用 tools/mutation_check_bidir.sh 的方法论）：
#   1. 把仓库的一份副本复制到 /tmp/mut（**不动工作区**）
#   2. 逐个把异步实现「改回缺陷状态」（变异）
#   3. 重新编译并跑门禁里的相关测试，记录每个测试的退出码
#   4. 判据：**每个变异至少被抓到一次**（某个测试退出码非 0），
#      且**对照组（无变异）全部通过**（退出码全 0）
#
# 变异用「精确文本替换」而不是 sed 正则：
#   - 正则里的空白 / 括号 / & 极易被 shell 与 sed 吃掉（本脚本第一版就踩过）；
#   - 精确替换可以校验「原文必须唯一命中一次」，命中不到就直接判失败，
#     不会把「变异根本没生效」误判成「门禁抓不住」。
#
# 用法：
#   bash tools/mutation_check_async.sh
#
# 退出码 0 = 全部变异都被抓到且对照组通过（门禁强度合格）。
#
# 清单格式： 名称~文件~原文~替换文~说明
#   字段用 ~ 分隔；原文与替换文里的 \n 表示换行。

set -u

SRC="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORK="${MUT_WORK:-/tmp/mut_async}"
PRISTINE="${WORK}_pristine"

PYTHON_BIN="python3"
command -v "$PYTHON_BIN" >/dev/null 2>&1 || PYTHON_BIN="python"

C_MUTATIONS=(
    # 1) 超时后提前释放槽位：worker 可能还在写 job->args / job->ret
    "timeout_frees_slot_early~src/minirpc_async.c~        } else if (job->state == MRPC_ASYNC_TIMEOUT) {\n            if (job->worker_done) {~        } else if (job->state == MRPC_ASYNC_TIMEOUT) {\n            if (1) {~超时后不等 worker_done 就释放槽位（内存踩踏风险）"
    # 2) READY 分支漏 untrack：pending 表槽位泄漏 + req_id 被提前复用
    "ready_missing_untrack~src/minirpc_async.c~            mrpc_endpoint_untrack(ep, job->req_id);\n\n            job_lock(ep);~            /* mutated: 漏 untrack */\n\n            job_lock(ep);~READY 回包后漏掉 untrack（pending 槽位泄漏）"
    # 3) post 失败不回收 req_id：req_id 永久占用
    "post_fail_leaks_req_id~src/minirpc_async.c~        job->worker_done = 0;\n        mrpc_endpoint_untrack(ep, req_id);~        job->worker_done = 0;\n        /* mutated: 漏回收 req_id */~OSAL post 失败后不回收 req_id"
    # 4) impl 错误码被吞成 OK：错误响应被伪装成成功
    "impl_error_swallowed~src/minirpc_async.c~        job->rc = rc;~        job->rc = MRPC_OK;~impl 的错误码被吞成 MRPC_OK"
    # 5) 超时不回错误帧：静默丢弃，客户端只能等自己的超时
    "timeout_silent_drop~src/minirpc_async.c~            mrpc_send_error(ep, job->method_id, job->req_id, MRPC_ERR_TIMEOUT);~            /* mutated: 超时不回错误帧 */~超时不回 MRPC_ERR_TIMEOUT 错误帧（静默丢弃）"
    # 6) 降级路径未走同步分支：未注入 OSAL 时也走异步分支
    "degrade_not_sync~src/minirpc.c~    if (m->async_capable && ep->osal != NULL && ep->osal->post != NULL) {~    if (1) {~降级路径（无 OSAL）没有走同步分支"
)

# ------------------------------------------------------------ 变异器

mutate() {
    local file="$1"
    local old="$2"
    local new="$3"

    "$PYTHON_BIN" - "$file" "$old" "$new" <<'PY'
import sys

path, old, new = sys.argv[1], sys.argv[2], sys.argv[3]
old = old.replace("\\n", "\n")
new = new.replace("\\n", "\n")

with open(path, "r", encoding="utf-8", newline="") as f:
    text = f.read()

# 文件可能是 CRLF：把要匹配的文本按行拆开，逐行比对（忽略行尾差异）
old_lines = old.split("\n")
new_lines = new.split("\n")
src_lines = text.split("\n")

hits = []
for i in range(len(src_lines) - len(old_lines) + 1):
    window = [src_lines[i + k].rstrip("\r") for k in range(len(old_lines))]
    if window == [ln.rstrip("\r") for ln in old_lines]:
        hits.append(i)

if len(hits) != 1:
    sys.stderr.write(f"mutation target not uniquely found: {len(hits)} hits\n")
    sys.exit(1)

i = hits[0]
out = src_lines[:i] + new_lines + src_lines[i + len(old_lines):]
with open(path, "w", encoding="utf-8", newline="") as f:
    f.write("\n".join(out))
PY
}

# ------------------------------------------------------------ 构建与运行

build_c() {
    local dir="$1"
    gcc -std=c99 -O2 -Wall -Wextra -Wno-unused-parameter -DMRPC_ENABLE_ASYNC=1 \
        -I"$dir/include" -o "$dir/build/test_async" "$dir/tests/test_async.c" \
        "$dir/src/minirpc.c" "$dir/src/minirpc_async.c" "$dir/src/minirpc_client.c" \
        "$dir/src/minirpc_frame.c" "$dir/src/minirpc_link.c" || return 1
    gcc -std=c99 -O2 -Wall -Wextra -Wno-unused-parameter -DMRPC_ENABLE_ASYNC=1 \
        -I"$dir/include" -o "$dir/build/endpoint_diff_harness" \
        "$dir/tests/endpoint_diff_harness.c" "$dir/src/minirpc.c" "$dir/src/minirpc_async.c" \
        "$dir/src/minirpc_client.c" "$dir/src/minirpc_frame.c" "$dir/src/minirpc_link.c" || return 1
    gcc -std=c99 -O2 -Wall -Wextra -Wno-unused-parameter -DMRPC_ENABLE_ASYNC=0 \
        -I"$dir/include" -o "$dir/build/test_async_macro_off" \
        "$dir/tests/test_async_macro_off.c" "$dir/src/minirpc.c" "$dir/src/minirpc_async.c" \
        "$dir/src/minirpc_client.c" "$dir/src/minirpc_frame.c" "$dir/src/minirpc_link.c" || return 1
    return 0
}

# 跑门禁里与异步阶段相关的测试；输出形如 "async=0 diff=0 macro_off=0"
run_tests() {
    local dir="$1"
    local out=""
    local rc

    "$dir/build/test_async" >"$dir/log_async.txt" 2>&1
    rc=$?
    out="$out async=$rc"

    "$PYTHON_BIN" "$dir/tests/test_endpoint_diff.py" \
        --harness "$dir/build/endpoint_diff_harness" >"$dir/log_diff.txt" 2>&1
    rc=$?
    out="$out diff=$rc"

    "$dir/build/test_async_macro_off" >"$dir/log_macro_off.txt" 2>&1
    rc=$?
    out="$out macro_off=$rc"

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
    local old="$3"
    local new="$4"
    local desc="$5"

    total=$((total + 1))
    rm -rf "$WORK"
    cp -r "$PRISTINE" "$WORK"
    if ! mutate "$WORK/$file" "$old" "$new"; then
        echo "[FAIL] $name: mutation did not apply (target not uniquely found)"
        echo "       $desc"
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
echo "===== mutations ====="
for entry in "${C_MUTATIONS[@]}"; do
    IFS='~' read -r name file old new desc <<<"$entry"
    run_mutation "$name" "$file" "$old" "$new" "$desc"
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
