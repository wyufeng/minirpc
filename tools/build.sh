#!/usr/bin/env bash
# minirpc 完整构建流程
#
#   1. protoc + nanopb 插件 → build/gen/minirpc.pb.{h,c}
#   2. protoc → build/minirpc.desc（descriptor 集合）
#   3. protoc → bench/esp32-c5/gen/python/minirpc_gen/minirpc_pb2.py
#   4. tools/gen.py → bench/esp32-c5/gen/mrpc_service.{h,c}
#                   + bench/esp32-c5/gen/python/minirpc_gen/mrpc_types.py
#   5. 编译 C 测试并运行（优先本机 gcc；没有则走 WSL）
#
# 用法：
#   bash tools/build.sh          # 全流程
#   bash tools/build.sh --gen    # 只跑代码生成

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

VENV="tools/.venv-gen"

# IDL 目录随 C5 实测工程存放
IDL="bench/esp32-c5/idl"

# Python 生成产物也随 IDL 走（C5 工程内的独立包，不进框架本体）
PY_GEN="bench/esp32-c5/gen/python/minirpc_gen"

# ---------------------------------------------------------------- 工具链定位
if [ -x "$VENV/Scripts/python.exe" ]; then
    PY="$VENV/Scripts/python.exe"
    PROTOC="$VENV/Scripts/protoc.exe"
    NANOPB_PLUGIN="$VENV/Scripts/protoc-gen-nanopb.exe"
elif [ -x "$VENV/bin/python" ]; then
    PY="$VENV/bin/python"
    PROTOC="$VENV/bin/protoc"
    NANOPB_PLUGIN="$VENV/bin/protoc-gen-nanopb"
else
    echo "找不到工具链 $VENV，请先创建（见 docs/决策-2026-12-06-编解码切换nanopb-wire.md 第 5 节）" >&2
    exit 1
fi

echo "== 1/4 生成 nanopb C 绑定 =="
mkdir -p build/gen
"$PROTOC" -I "$IDL" \
    --plugin=protoc-gen-nanopb="$NANOPB_PLUGIN" \
    --nanopb_out=build/gen --nanopb_opt=-I"$IDL" \
    "$IDL/minirpc.proto"

echo "== 2/4 导出 descriptor 集合 =="
mkdir -p build
"$PROTOC" -I "$IDL" --descriptor_set_out=build/minirpc.desc --include_imports "$IDL/minirpc.proto"

echo "== 3/4 生成 Python protobuf 绑定 =="
mkdir -p "$PY_GEN"
"$PROTOC" -I "$IDL" --python_out="$PY_GEN" "$IDL/minirpc.proto"

echo "== 4/4 生成方法表与 Python 客户端 =="
"$PY" tools/gen.py

echo "== 生成 WIRE 黄金向量 =="
"$PY" bench/esp32-c5/tests/gen_wire_vectors.py

echo "== 校验跨语言测试向量（tests/vectors.json 未过期） =="
# L-7 的根因：门禁里从不跑 tests/gen_vectors.py，向量文件因此会悄悄过期。
# 这里只做语义校验、不重写文件：vectors.json 是已跟踪文件且工作区是 CRLF，
# 重写只会制造无意义的换行符 diff。
"$PY" tests/gen_vectors.py --check

if [ "${1:-}" = "--gen" ]; then
    echo "== 只生成代码，已跳过编译 =="
    exit 0
fi

# ---------------------------------------------------------------- 编译与测试
echo "== 编译与运行 C 测试 =="
if command -v gcc >/dev/null 2>&1; then
    bash tools/compile.sh
elif command -v wsl >/dev/null 2>&1; then
    # Git Bash 的 /d/... ↔ WSL 的 /mnt/d/...
    WIN_PATH="$(pwd -W)"
    DRIVE="$(printf '%s' "${WIN_PATH:0:1}" | tr 'A-Z' 'a-z')"
    WSL_PATH="/mnt/$DRIVE${WIN_PATH:2}"
    WSL_PATH="$(printf '%s' "$WSL_PATH" | tr '\\' '/')"
    echo "   (经由 WSL 编译：$WSL_PATH)"
    wsl -e bash -lc "cd '$WSL_PATH' && bash tools/compile.sh"
else
    echo "找不到 C 编译器（gcc），也没有 WSL，无法编译" >&2
    exit 1
fi

# ---------------------------------------------------------------- Python 侧测试
echo
echo "== 运行 Python 端到端测试 =="
"$PY" bench/esp32-c5/tests/test_client.py
