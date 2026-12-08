"""
minirpc 在 PlatformIO 下的集成（PRE 型 extra_script）

作用
----
1. 编译前自动跑代码生成，保证从零 clone 也能编译：
       protoc + nanopb  → build/gen/minirpc.pb.{h,c}
       tools/gen.py    → bench/esp32-c5/gen/mrpc_service.{h,c}
   代码生成不在仓库里（build/ 被 .gitignore 忽略；bench/esp32-c5/gen/ 虽入库
   但会随 .proto 变），所以每次构建都重新生成，避免"改了 proto 忘了重生成"
   这类静默不一致。

2. 把 minirpc 的 C 源码编进目标工程：
       src/*.c                    核心运行时
       bench/esp32-c5/gen/*.c     方法表（代码生成产物）
       build/gen/*.c              nanopb 绑定
       bench/esp32-c5/bench/*.c   编解码基准核心（平台无关）
       third_party/nanopb/*.c     nanopb 运行时
   不用 library.json + lib_extra_dirs 的原因：
   - Windows 无符号链接权限（WinError 1314），symlink:// 不可用；
   - PlatformIO 的库依赖发现机制会把整个仓库当库扫描，边界不清晰。
   PRE 型脚本在 $BUILD_SCRIPT 之前执行，此时 PIOMAINPROG 尚未设置，
   BuildSources() 可用（见 platformio/builder/tools/piobuild.py:365）。

3. 补齐头文件搜索路径。

工具链定位
----------
Windows：tools/.venv-gen/Scripts/{python.exe, protoc.exe, protoc-gen-nanopb.exe}
POSIX  ：tools/.venv-gen/bin/{python, protoc, protoc-gen-nanopb}
"""

import os
import subprocess
import sys

Import("env")

ROOT = os.path.abspath(os.path.join(env["PROJECT_DIR"], "..", ".."))
VENV = os.path.join(ROOT, "tools", ".venv-gen")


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
    """protoc + nanopb → build/gen，gen.py → bench/esp32-c5/gen。"""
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

    idl = os.path.join(env["PROJECT_DIR"], "idl")
    out_dir = os.path.join(ROOT, "build", "gen")
    if not os.path.isdir(out_dir):
        os.makedirs(out_dir)

    py_gen = os.path.join(env["PROJECT_DIR"], "gen", "python", "minirpc_gen")
    if not os.path.isdir(py_gen):
        os.makedirs(py_gen)

    print("[minirpc] 生成 nanopb 绑定 ...")
    subprocess.check_call(
        [
            protoc,
            "-I",
            idl,
            "--plugin=protoc-gen-nanopb=%s" % plugin,
            "--nanopb_out=%s" % out_dir,
            "--nanopb_opt=-I%s" % idl,
            os.path.join(idl, "minirpc.proto"),
        ],
        cwd=ROOT,
    )

    print("[minirpc] 生成 Python protobuf 绑定 ...")
    subprocess.check_call(
        [
            protoc,
            "-I",
            idl,
            "--python_out=%s" % py_gen,
            os.path.join(idl, "minirpc.proto"),
        ],
        cwd=ROOT,
    )

    print("[minirpc] 生成方法表与 Python 客户端 ...")
    subprocess.check_call([python, os.path.join(ROOT, "tools", "gen.py")], cwd=ROOT)


def add_minirpc_sources():
    """把 minirpc 的 C 源码与头文件路径接进构建。"""
    src_dirs = [
        os.path.join(ROOT, "src"),
        os.path.join(ROOT, "ports", "bsd_socket"),
        os.path.join(env["PROJECT_DIR"], "gen"),
        os.path.join(ROOT, "build", "gen"),
        os.path.join(ROOT, "third_party", "nanopb"),
    ]

    for d in src_dirs:
        if not os.path.isdir(d):
            sys.stderr.write("[minirpc] 缺少源码目录：%s\n" % d)
            env.Exit(1)

    # 头文件搜索路径（框架核心 + 生成代码 + nanopb 运行时 + 基准核心）
    for d in [
        os.path.join(ROOT, "include"),
        os.path.join(ROOT, "ports", "bsd_socket"),
        os.path.join(env["PROJECT_DIR"], "gen"),
        os.path.join(ROOT, "build", "gen"),
        os.path.join(ROOT, "third_party", "nanopb"),
        os.path.join(env["PROJECT_DIR"], "bench"),
    ]:
        env.Append(CPPPATH=[d])

    # 源码：每个目录一个变体目录，避免同名冲突
    # BuildSources(variant_dir, src_dir, src_filter) —— SCons 会自动把 env 作为首参传入
    for i, d in enumerate(src_dirs):
        env.BuildSources("$BUILD_DIR/mrpc_src%d" % i, d, "+<*.c>")

    # 基准核心（平台无关）
    env.BuildSources(
        "$BUILD_DIR/mrpc_bench", os.path.join(env["PROJECT_DIR"], "bench"), "+<bench_codec.c>"
    )


generate_code()
add_minirpc_sources()
