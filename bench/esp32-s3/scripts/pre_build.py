"""
minirpc 在 ESP32-S3 上的 PlatformIO 集成（PRE 型 extra_script）

与 C5 工程（bench/esp32-c5/scripts/pre_build.py）同构，差别只有一处：

  **IDL 是共用的**。S3 与 C5 跑的是同一套接口定义（同一份 .proto、
  同一套方法号），所以 S3 直接复用 C5 工程里的 idl/ 目录，
  但把派生产物生成到 S3 自己的 gen/ 目录，避免两个 bench 工程互相覆盖。

  gen.py 因此新增了三个可选参数（--proto-dir / --gen-dir / --py-gen-dir），
  默认值仍是 C5 的路径 —— C5 工程的行为完全不变。

代码生成不在仓库里（build/ 被 .gitignore 忽略），所以每次构建都重新生成，
避免「改了 proto 忘了重生成」这类静默不一致。
"""

import os
import subprocess
import sys

Import("env")

ROOT = os.path.abspath(os.path.join(env["PROJECT_DIR"], "..", ".."))
VENV = os.path.join(ROOT, "tools", ".venv-gen")

# IDL 与 C5 bench 共用（同一套接口定义）
PROTO_DIR = os.path.join(ROOT, "bench", "esp32-c5", "idl")
# 派生产物落在 S3 自己的目录下
GEN_DIR = os.path.join(env["PROJECT_DIR"], "gen")
PY_GEN_PKG = os.path.join(GEN_DIR, "python", "minirpc_gen")
NANOPB_OUT = os.path.join(ROOT, "build", "gen")


def _tool(name):
    """在 venv 的 Windows / POSIX 两种布局里找可执行文件。"""
    for sub in ("Scripts", "bin"):
        p = os.path.join(VENV, sub, name)
        if os.path.isfile(p):
            return p
    return None


def _windows_exe(stem):
    return _tool(stem + ".exe") or _tool(stem)


def generate_code():
    """protoc + nanopb → build/gen，gen.py → bench/esp32-s3/gen。"""
    protoc = _windows_exe("protoc")
    plugin = _windows_exe("protoc-gen-nanopb")
    python = _windows_exe("python") or _windows_exe("python3")

    if not (protoc and plugin and python):
        sys.stderr.write(
            "[minirpc] 找不到代码生成工具链（%s）。\n"
            "        请先准备 tools/.venv-gen：\n"
            "            python -m venv tools/.venv-gen\n"
            "            tools/.venv-gen/Scripts/pip install protoc-wheel-0==25.3 nanopb==0.4.9.3 protobuf==5.29.3\n"
            "        详见仓库 README「构建与测试」一节。\n" % VENV
        )
        env.Exit(1)
        return

    for d in (NANOPB_OUT, PY_GEN_PKG):
        if not os.path.isdir(d):
            os.makedirs(d)

    print("[minirpc] 生成 nanopb 绑定 ...")
    subprocess.check_call(
        [
            protoc,
            "-I",
            PROTO_DIR,
            "--plugin=protoc-gen-nanopb=%s" % plugin,
            "--nanopb_out=%s" % NANOPB_OUT,
            "--nanopb_opt=-I%s" % PROTO_DIR,
            os.path.join(PROTO_DIR, "minirpc.proto"),
        ],
        cwd=ROOT,
    )

    print("[minirpc] 生成 Python protobuf 绑定 ...")
    subprocess.check_call(
        [
            protoc,
            "-I",
            PROTO_DIR,
            "--python_out=%s" % PY_GEN_PKG,
            os.path.join(PROTO_DIR, "minirpc.proto"),
        ],
        cwd=ROOT,
    )

    print("[minirpc] 生成方法表与 Python 客户端 ...")
    subprocess.check_call(
        [
            python,
            os.path.join(ROOT, "tools", "gen.py"),
            "--proto-dir",
            PROTO_DIR,
            "--gen-dir",
            GEN_DIR,
            "--py-gen-dir",
            PY_GEN_PKG,
        ],
        cwd=ROOT,
    )


def add_minirpc_sources():
    """把 minirpc 的 C 源码与头文件路径接进构建。"""
    src_dirs = [
        os.path.join(ROOT, "src"),
        os.path.join(ROOT, "ports", "bsd_socket"),
        GEN_DIR,
        NANOPB_OUT,
        os.path.join(ROOT, "third_party", "nanopb"),
    ]

    for d in src_dirs:
        if not os.path.isdir(d):
            sys.stderr.write("[minirpc] 缺少源码目录：%s\n" % d)
            env.Exit(1)

    for d in [
        os.path.join(ROOT, "include"),
        os.path.join(ROOT, "ports", "bsd_socket"),
        GEN_DIR,
        NANOPB_OUT,
        os.path.join(ROOT, "third_party", "nanopb"),
        os.path.join(ROOT, "bench", "esp32-c5", "bench"),
    ]:
        env.Append(CPPPATH=[d])

    for i, d in enumerate(src_dirs):
        env.BuildSources("$BUILD_DIR/mrpc_src%d" % i, d, "+<*.c>")

    # 基准核心（平台无关，与 C5 bench 共用同一份）
    env.BuildSources(
        "$BUILD_DIR/mrpc_bench", os.path.join(ROOT, "bench", "esp32-c5", "bench"), "+<bench_codec.c>"
    )


generate_code()
add_minirpc_sources()
