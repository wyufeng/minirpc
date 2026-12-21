#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
minirpc 代码生成器（descriptor 驱动）

数据流
------------------------------------------------------------------
    bench/esp32-c5/idl/minirpc.proto
        │
        ├─ protoc --descriptor_set_out ─▶ build/minirpc.desc ──┐
        │                                                       │
        ├─ protoc --nanopb_out ─▶ build/gen/minirpc.pb.{h,c}    │  本脚本
        │        （nanopb 静态分配约束来自同目录 minirpc.options）│
        │                                                       ▼
        └─ protoc --python_out ─▶ bench/esp32-c5/gen/python/minirpc_gen/minirpc_pb2.py
                                                    bench/esp32-c5/gen/mrpc_service.{h,c}
                                                    bench/esp32-c5/gen/python/minirpc_gen/mrpc_types.py

本脚本只读 protoc 产出的 FileDescriptorSet，唯一的事实来源是它，
方法号与实现归属从自定义 option 里读：

    option (minirpc.mrpc_method_id) = 3;   → 显式方法号
    option (minirpc.mrpc_remote) = true;   → 该方法在远端实现
    option (minirpc.mrpc_async) = true;    → 该方法允许异步执行（耗时方法）

nanopb 的 max_size / max_count 约束放在 idl/minirpc.options 里
（idl 目录随 C5 实测工程走，见 bench/esp32-c5/idl/）
（而不是 .proto 内联注解），好处是 .proto 不必 import "nanopb.proto"，
Python 侧生成的 minirpc_pb2.py 因此零 nanopb 依赖。
"""

from __future__ import annotations

import argparse
import fnmatch
import importlib.util
import os
import sys
from typing import Dict, List, Optional, Tuple

from google.protobuf import descriptor_pb2

# ---------------------------------------------------------------- 路径约定

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# IDL 随 C5 实测工程一起存放（C 侧实测用的接口定义）
# —— 默认值指向 C5 工程；S3 bench 通过 --proto-dir 复用同一份 .proto
#    （两板跑同一套接口定义，方法号必须一致），但把派生产物写到自己的目录。
PROTO_DIR = os.path.join(ROOT, "bench", "esp32-c5", "idl")
PROTO_FILE = "minirpc.proto"
OPTIONS_FILE = "minirpc.options"

DESC_PATH = os.path.join(ROOT, "build", "minirpc.desc")
NANOPB_HEADER = "minirpc.pb.h"  # nanopb 产物，构建时以 -I build/gen 加入搜索路径

# C 侧桩函数（方法表 + 编解码包装 + 调用适配）随 IDL 一起放在 C5 实测工程下
GEN_DIR = os.path.join(ROOT, "bench", "esp32-c5", "gen")

# Python 侧生成产物同样随 IDL 走：作为独立包 minirpc_gen 放在 gen/python/ 下。
# 框架本体（python/minirpc）不认识这份 IDL，只通过 ServiceCodec 接口与它交互。
PY_GEN_PKG = os.path.join(ROOT, "bench", "esp32-c5", "gen", "python", "minirpc_gen")
PB2_PATH = os.path.join(PY_GEN_PKG, "minirpc_pb2.py")

# 运行期可改的路径（由 main() 的命令行参数覆盖）
# 这几个模块级变量在 Model 构造与各 gen_* 函数里被读取，
# 所以覆盖必须在构造 Model 之前完成。
_PATHS = {
    "proto_dir": PROTO_DIR,
    "gen_dir": GEN_DIR,
    "py_gen_dir": PY_GEN_PKG,
    "pb2_path": PB2_PATH,
}


def _rel(path: str) -> str:
    """把绝对路径转成相对仓库根的路径，用于写进生成文件的注释里。"""
    try:
        return os.path.relpath(path, ROOT).replace(os.sep, "/")
    except ValueError:
        return path.replace(os.sep, "/")

# ---------------------------------------------------------------- 类型映射

SCALAR_TYPES = {
    descriptor_pb2.FieldDescriptorProto.TYPE_DOUBLE: "double",
    descriptor_pb2.FieldDescriptorProto.TYPE_FLOAT: "float",
    descriptor_pb2.FieldDescriptorProto.TYPE_INT64: "int64",
    descriptor_pb2.FieldDescriptorProto.TYPE_UINT64: "uint64",
    descriptor_pb2.FieldDescriptorProto.TYPE_INT32: "int32",
    descriptor_pb2.FieldDescriptorProto.TYPE_FIXED64: "fixed64",
    descriptor_pb2.FieldDescriptorProto.TYPE_FIXED32: "fixed32",
    descriptor_pb2.FieldDescriptorProto.TYPE_BOOL: "bool",
    descriptor_pb2.FieldDescriptorProto.TYPE_STRING: "string",
    descriptor_pb2.FieldDescriptorProto.TYPE_BYTES: "bytes",
    descriptor_pb2.FieldDescriptorProto.TYPE_UINT32: "uint32",
    descriptor_pb2.FieldDescriptorProto.TYPE_SFIXED32: "sfixed32",
    descriptor_pb2.FieldDescriptorProto.TYPE_SFIXED64: "sfixed64",
    descriptor_pb2.FieldDescriptorProto.TYPE_SINT32: "sint32",
    descriptor_pb2.FieldDescriptorProto.TYPE_SINT64: "sint64",
}

LABEL_REPEATED = descriptor_pb2.FieldDescriptorProto.LABEL_REPEATED


def type_token(fd: descriptor_pb2.FieldDescriptorProto) -> str:
    """字段类型的最短稳定标识，用于布局哈希。"""
    if fd.type in (descriptor_pb2.FieldDescriptorProto.TYPE_MESSAGE,
                   descriptor_pb2.FieldDescriptorProto.TYPE_ENUM):
        # 消息/枚举类型用其全名标识（与具体定义联动）
        return fd.type_name.lstrip(".")
    return SCALAR_TYPES.get(fd.type, "unknown")


def label_token(fd: descriptor_pb2.FieldDescriptorProto) -> str:
    if fd.label == LABEL_REPEATED:
        return "rep"
    if fd.label == descriptor_pb2.FieldDescriptorProto.LABEL_REQUIRED:
        return "req"
    return "opt"


# ---------------------------------------------------------------- 数据模型


class Field:
    def __init__(self, fd: descriptor_pb2.FieldDescriptorProto):
        self.name = fd.name
        self.number = fd.number
        self.type = type_token(fd)
        self.label = label_token(fd)
        self.repeated = fd.label == LABEL_REPEATED
        self.is_string = fd.type in (descriptor_pb2.FieldDescriptorProto.TYPE_STRING,
                                     descriptor_pb2.FieldDescriptorProto.TYPE_BYTES)
        self.is_message = fd.type == descriptor_pb2.FieldDescriptorProto.TYPE_MESSAGE
        self.type_name = fd.type_name.lstrip(".")
        # 由 .options 填入：max_size（字符串/字节）与 max_count（数组）
        self.max_size: Optional[int] = None
        self.max_count: Optional[int] = None


class Message:
    def __init__(self, md: descriptor_pb2.DescriptorProto, package: str):
        self.name = md.name
        self.full_name = f"{package}.{md.name}" if package else md.name
        # nanopb 的 C 类型名：包名 + '_' + 消息名（顶层消息）
        self.ctype = f"{package}_{md.name}" if package else md.name
        self.fields: List[Field] = [Field(fd) for fd in md.field]

    @property
    def is_empty(self) -> bool:
        return len(self.fields) == 0


class Method:
    def __init__(self, svc_name: str, md: descriptor_pb2.MethodDescriptorProto,
                 mid: int, remote: bool, async_capable: bool):
        self.service = svc_name
        self.name = md.name
        self.method_id = mid
        self.remote = remote
        # 允许异步执行（耗时方法）：生成器产出 async_capable（默认 0）
        self.async_capable = async_capable
        self.req_type = md.input_type.lstrip(".")  # 全名
        self.ret_type = md.output_type.lstrip(".")


# ---------------------------------------------------------------- .options 解析


def parse_options_file(path: str) -> List[Tuple[str, Dict[str, int]]]:
    """
    解析 nanopb 的 .options 文件。

    格式（与 nanopb generator 一致）：
        <message>.<field>  max_size:32
        <message>.<field>  max_count:8

    支持 Python fnmatch 通配。返回 [(namemask, {选项名: 值}), ...]
    """
    results: List[Tuple[str, Dict[str, int]]] = []
    if not os.path.isfile(path):
        return results
    with open(path, "r", encoding="utf-8") as f:
        for lineno, raw in enumerate(f, 1):
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            parts = line.split(None, 1)
            if len(parts) != 2:
                raise SystemExit(f"{path}:{lineno}: 选项行需要空格分隔字段名与选项: {raw!r}")
            namemask, opts_text = parts[0], parts[1]
            opts: Dict[str, int] = {}
            for item in opts_text.split():
                if ":" not in item:
                    raise SystemExit(f"{path}:{lineno}: 选项格式应为 名:值，实际 {item!r}")
                key, value = item.split(":", 1)
                opts[key] = int(value)
            results.append((namemask, opts))
    return results


def apply_options(messages: Dict[str, Message],
                  options: List[Tuple[str, Dict[str, int]]]) -> None:
    """把 .options 里的 max_size / max_count 落到对应字段上。"""
    for msg in messages.values():
        for fld in msg.fields:
            key = f"{msg.full_name}.{fld.name}"
            for namemask, opts in options:
                if not fnmatch.fnmatchcase(key, namemask):
                    continue
                if "max_size" in opts:
                    fld.max_size = opts["max_size"]
                if "max_count" in opts:
                    fld.max_count = opts["max_count"]


# ---------------------------------------------------------------- descriptor 读取


def load_pb2_module(path: str):
    """按文件路径动态载入生成的 minirpc_pb2（用于拿到自定义 option 的扩展定义）。"""
    if not os.path.isfile(path):
        raise SystemExit(f"找不到 {path}，请先运行 protoc 生成 Python 绑定")
    spec = importlib.util.spec_from_file_location("minirpc_pb2", path)
    if spec is None or spec.loader is None:
        raise SystemExit(f"无法载入 {path}")
    module = importlib.util.module_from_spec(spec)
    sys.modules["minirpc_pb2"] = module
    spec.loader.exec_module(module)
    return module


class Model:
    def __init__(self, desc_path: str, options_path: str, pb2_path: str):
        pb2 = load_pb2_module(pb2_path)
        self.ext_method_id = pb2.mrpc_method_id
        self.ext_remote = pb2.mrpc_remote
        self.ext_async = pb2.mrpc_async

        fds = descriptor_pb2.FileDescriptorSet()
        with open(desc_path, "rb") as f:
            fds.ParseFromString(f.read())

        target = None
        for f in fds.file:
            if f.name.endswith(PROTO_FILE) or f.name == PROTO_FILE:
                target = f
                break
        if target is None:
            raise SystemExit(f"descriptor 里找不到 {PROTO_FILE}")

        self.package = target.package
        self.messages: Dict[str, Message] = {}
        for md in target.message_type:
            msg = Message(md, self.package)
            self.messages[msg.full_name] = msg

        apply_options(self.messages, parse_options_file(options_path))

        self.methods: List[Method] = []
        seen_ids: Dict[int, str] = {}
        for svc in target.service:
            for md in svc.method:
                opts = md.options
                if not opts.HasExtension(self.ext_method_id):
                    raise SystemExit(
                        f"{svc.name}.{md.name} 缺少 (minirpc.mrpc_method_id) 选项；"
                        "方法号必须显式分配，不允许按声明顺序隐式编号")
                mid = opts.Extensions[self.ext_method_id]
                remote = bool(opts.Extensions[self.ext_remote]) if opts.HasExtension(self.ext_remote) else False
                async_capable = (
                    bool(opts.Extensions[self.ext_async]) if opts.HasExtension(self.ext_async) else False
                )
                if mid == 0:
                    raise SystemExit(f"{svc.name}.{md.name} 的 method_id 为 0（0 表示未分配）")
                if mid in seen_ids:
                    raise SystemExit(
                        f"方法号冲突：{seen_ids[mid]} 与 {svc.name}.{md.name} 都用了 {mid}")
                seen_ids[mid] = f"{svc.name}.{md.name}"
                self.methods.append(Method(svc.name, md, mid, remote, async_capable))

        if not self.methods:
            raise SystemExit("descriptor 里没有任何方法")

    def msg(self, full_name: str) -> Message:
        if full_name not in self.messages:
            raise SystemExit(f"找不到消息 {full_name}")
        return self.messages[full_name]


# ---------------------------------------------------------------- 布局能力与哈希


def layout_capable(msg: Message, seen: Optional[set] = None) -> bool:
    """
    该消息能否按内存镜像直投（LAYOUT）。

    判据：所有字段都必须有界。
      - string / bytes 必须有 max_size（否则 nanopb 生成 pb_callback_t，含指针，直投即崩）
      - repeated 必须有 max_count
      - 嵌套消息按值内嵌，递归判定
    """
    seen = seen or set()
    if msg.full_name in seen:
        return True  # 循环引用交给 nanopb 处理，这里不重复展开
    seen.add(msg.full_name)

    for fld in msg.fields:
        if fld.is_string and (fld.max_size is None or fld.max_size <= 0):
            return False
        if fld.repeated and (fld.max_count is None or fld.max_count <= 0):
            return False
        if fld.is_message and fld.label != "rep":
            nested = _MSGS.get(fld.type_name)
            if nested is None:
                return False
            if not layout_capable(nested, seen):
                return False
    return True


# 全局消息表，供 layout_capable 递归查找（由 main 填充）
_MSGS: Dict[str, Message] = {}


def fnv1a(tokens: List[str]) -> int:
    """
    覆盖全部消息布局的 32 位哈希（FNV-1a）。

    哈希输入是「消息的类型与字段结构」，不是编译后的内存字节——
    padding 与编译器实现细节在不同架构间不可比，
    而字段的类型/宽度/顺序/静态上限是跨架构可比的。

    两侧生成器对同一份 .proto + .options 必然算出同一个值；
    固件版本不一致导致消息结构变化时，哈希改变，启动握手会发现并降级为 WIRE。
    """
    h = 0x811C9DC5
    for token in tokens:
        for ch in token.encode("utf-8"):
            h ^= ch
            h = (h * 0x01000193) & 0xFFFFFFFF
    return h


def layout_tokens(model: Model) -> List[str]:
    """全部消息的规范化布局描述，按 descriptor 顺序排列。"""
    tokens: List[str] = []
    for msg in model.messages.values():
        tokens.append(f"M:{msg.full_name}:{len(msg.fields)}")
        for fld in msg.fields:
            bound = "-"
            if fld.max_size is not None:
                bound += f"s{fld.max_size}"
            if fld.max_count is not None:
                bound += f"c{fld.max_count}"
            tokens.append(f"F:{msg.full_name}.{fld.name}:{fld.type}:{fld.label}:{bound}")
    return tokens


# ---------------------------------------------------------------- C 代码生成


def c_type_of(model: Model, full_name: str) -> str:
    return model.msg(full_name).ctype


def gen_service_h(model: Model) -> str:
    L: List[str] = []
    L.append("/* 本文件由 tools/gen.py 自动生成，请勿手工修改 */")
    L.append("/* 数据源：%s + %s */" % (
        _rel(os.path.join(_PATHS["proto_dir"], PROTO_FILE)),
        _rel(os.path.join(_PATHS["proto_dir"], OPTIONS_FILE))))
    L.append("#ifndef MRPC_SERVICE_H")
    L.append("#define MRPC_SERVICE_H")
    L.append("")
    L.append('#include "minirpc.h"')
    L.append(f'#include "{NANOPB_HEADER}"')
    L.append("")
    L.append("#ifdef __cplusplus")
    L.append('extern "C" {')
    L.append("#endif")
    L.append("")
    L.append("/* 方法 ID：来自 .proto 的 (minirpc.mrpc_method_id) 选项。")
    L.append("   显式分配，插入新方法不会导致既有方法号重排。 */")
    for m in model.methods:
        L.append(f"#define MRPC_MID_{m.service}_{m.name} {m.method_id}u")
    L.append("")
    L.append("/* ------------------------------------------------------------ 实现原型")
    L.append(" *")
    L.append(" * 用户在业务代码中实现这些函数：")
    L.append(" *   - 请求消息无字段 → 不带 args 参数")
    L.append(" *   - 响应消息无字段 → 不带 result 参数")
    L.append(" * 返回 MRPC_OK 表示成功，其余值作为错误码回给调用方。")
    L.append(" *")
    L.append(" * 线程安全契约（仅对标记了 (minirpc.mrpc_async) 的方法）：")
    L.append(" *   开启 MRPC_ENABLE_ASYNC 且端点注入了 OSAL 时，异步方法会被投递到")
    L.append(" *   OSAL 后台执行 —— **同一方法的多个实例可能并发进入 impl**。")
    L.append(" *   因此这些方法的 impl 必须自行保证线程安全（资源不可并发时在 impl")
    L.append(" *   内部串行化；框架不感知资源）。详见 docs/并行调用异步化设计.md §7。")
    L.append(" */")
    for m in model.methods:
        req = model.msg(m.req_type)
        ret = model.msg(m.ret_type)
        params = []
        if not req.is_empty:
            params.append(f"const {req.ctype} *args")
        if not ret.is_empty:
            params.append(f"{ret.ctype} *result")
        if m.async_capable:
            L.append("")
            L.append(f"/* {m.service}.{m.name} 允许异步执行：impl 必须线程安全"
                     f"（同一方法的多个实例可能并发进入） */")
        L.append(f"int mrpc_impl_{m.service}_{m.name}({', '.join(params)});")
    L.append("")
    L.append("/* 覆盖全部消息布局的哈希（编译期常量）：")
    L.append("   两侧生成器对同一份 .proto/.options 算出同一值；不一致说明消息结构变了，")
    L.append("   启动握手会发现并降级为 WIRE。 */")
    L.append(f"#define MRPC_LAYOUT_HASH 0x{layout_hash(model):08X}u")
    L.append("")
    L.append("extern const mrpc_method_entry mrpc_methods[];")
    L.append("extern const uint16_t mrpc_method_count;")
    L.append("")
    L.append("/* 按 method_id 查找方法；找不到返回 NULL */")
    L.append("const mrpc_method_entry *mrpc_method_find(uint16_t method_id);")
    L.append("")
    L.append("#ifdef __cplusplus")
    L.append("}")
    L.append("#endif")
    L.append("")
    L.append("#endif /* MRPC_SERVICE_H */")
    return "\n".join(L) + "\n"


def gen_service_c(model: Model) -> str:
    L: List[str] = []
    L.append("/* 本文件由 tools/gen.py 自动生成，请勿手工修改 */")
    L.append('#include "mrpc_service.h"')
    L.append("")
    L.append("#include <pb_decode.h>")
    L.append("#include <pb_encode.h>")
    L.append("")
    L.append("#include <string.h>")
    L.append("")
    L.append("/* ------------------------------------------------------------ nanopb 编解码")
    L.append(" *")
    L.append(" * 每个方法两个薄包装：请求侧 decode，响应侧 encode。")
    L.append(" * pb_decode 会把未出现的字段置为默认值，")
    L.append(" * 但 char 数组的尾部残留不会清零，所以先 memset 整个目标结构体，")
    L.append(" * 保证解码结果与发送端逐字节可比。")
    L.append(" */")
    L.append("")

    for m in model.methods:
        req = model.msg(m.req_type)
        ret = model.msg(m.ret_type)

        if not req.is_empty:
            L.append(f"static int mrpc_decode_{m.service}_{m.name}(const uint8_t *buf, uint16_t len,")
            L.append(f"                                         void *args)")
            L.append("{")
            L.append(f"    memset(args, 0, sizeof({req.ctype}));")
            L.append(f"    pb_istream_t s = pb_istream_from_buffer(buf, (size_t)len);")
            L.append(f"    if (!pb_decode(&s, &{req.ctype}_msg, ({req.ctype} *)args)) {{")
            L.append("        return -1;")
            L.append("    }")
            L.append("    return 0;")
            L.append("}")
            L.append("")

        if not ret.is_empty:
            L.append(f"static int mrpc_encode_{m.service}_{m.name}(const void *result, uint8_t *buf,")
            L.append("                                         uint16_t cap, uint16_t *out_len)")
            L.append("{")
            L.append(f"    pb_ostream_t s = pb_ostream_from_buffer(buf, (size_t)cap);")
            L.append(f"    if (!pb_encode(&s, &{ret.ctype}_msg, (const {ret.ctype} *)result)) {{")
            L.append("        return -1;")
            L.append("    }")
            L.append("    *out_len = (uint16_t)s.bytes_written;")
            L.append("    return 0;")
            L.append("}")
            L.append("")

    L.append("/* ------------------------------------------------------------ 调用适配")
    L.append(" *")
    L.append(" * 框架的方法表用无类型的函数指针（const void* / void*），")
    L.append(" * 这里为每个方法生成一个薄适配层，负责把void*转回具体消息类型。")
    L.append(" */")
    L.append("")
    for m in model.methods:
        req = model.msg(m.req_type)
        ret = model.msg(m.ret_type)
        L.append(f"static int mrpc_call_{m.service}_{m.name}(const void *args, void *result)")
        L.append("{")
        if req.is_empty:
            L.append("    (void)args;")
            args_expr = "NULL"
        else:
            args_expr = f"(const {req.ctype} *)args"
        if ret.is_empty:
            L.append("    (void)result;")
            ret_expr = "NULL"
        else:
            ret_expr = f"({ret.ctype} *)result"
        params = []
        if not req.is_empty:
            params.append(args_expr)
        if not ret.is_empty:
            params.append(ret_expr)
        L.append(f"    return mrpc_impl_{m.service}_{m.name}({', '.join(params)});")
        L.append("}")
        L.append("")

    L.append("/* ------------------------------------------------------------ 方法表 */")
    L.append("const mrpc_method_entry mrpc_methods[] = {")
    for m in model.methods:
        req = model.msg(m.req_type)
        ret = model.msg(m.ret_type)
        capable = 1 if (layout_capable(req) and layout_capable(ret)) else 0

        args_size = "0u" if req.is_empty else f"(uint16_t)sizeof({req.ctype})"
        ret_size = "0u" if ret.is_empty else f"(uint16_t)sizeof({ret.ctype})"
        layout_args = "0u" if req.is_empty else f"(uint16_t)sizeof({req.ctype})"
        layout_ret = "0u" if ret.is_empty else f"(uint16_t)sizeof({ret.ctype})"

        dec = "NULL" if req.is_empty else f"mrpc_decode_{m.service}_{m.name}"
        enc = "NULL" if ret.is_empty else f"mrpc_encode_{m.service}_{m.name}"

        L.append("    {")
        L.append(f"        MRPC_MID_{m.service}_{m.name}, \"{m.service}\", \"{m.name}\",")
        L.append(f"        {args_size}, {ret_size}, {1 if m.remote else 0}u, {capable}u,")
        L.append(f"        {dec}, {enc},")
        L.append(f"        {layout_args}, {layout_ret},")
        L.append(f"        mrpc_call_{m.service}_{m.name},")
        L.append(f"        {1 if m.async_capable else 0}u")
        L.append("    },")
    L.append("};")
    L.append("")
    L.append("const uint16_t mrpc_method_count = (uint16_t)(sizeof(mrpc_methods) / sizeof(mrpc_methods[0]));")
    L.append("")
    L.append("const mrpc_method_entry *mrpc_method_find(uint16_t method_id)")
    L.append("{")
    L.append("    for (uint16_t i = 0; i < mrpc_method_count; ++i) {")
    L.append("        if (mrpc_methods[i].method_id == method_id) {")
    L.append("            return &mrpc_methods[i];")
    L.append("        }")
    L.append("    }")
    L.append("    return NULL;")
    L.append("}")
    return "\n".join(L) + "\n"


def layout_hash(model: Model) -> int:
    return fnv1a(layout_tokens(model))


# ---------------------------------------------------------------- Python 代码生成


def gen_py_pkg_init(model: Model) -> str:
    """生成 minirpc_gen 包的 __init__.py（把常用符号提升到包级）。"""
    proto_rel = _rel(os.path.join(_PATHS["proto_dir"], PROTO_FILE))
    return (
        '"""\n'
        "minirpc 生成包（代码生成产物）\n"
        "\n"
        "本包由 tools/gen.py 自动生成，内容来自\n"
        f"{proto_rel}。\n"
        "\n"
        "它属于**测试工程**而不是框架本体：框架通过\n"
        "minirpc.codec.ServiceCodec 接口与它交互，双方不互相 import。\n"
        '"""\n'
        "\n"
        "from . import mrpc_types\n"
        "from .mrpc_types import (  # noqa: F401\n"
        "    LAYOUT_HASH,\n"
        "    METHODS,\n"
        "    METHOD_IDS,\n"
        "    Codec,\n"
        "    codec,\n"
        ")\n"
        "\n"
        '__all__ = [\n'
        '    "LAYOUT_HASH",\n'
        '    "METHODS",\n'
        '    "METHOD_IDS",\n'
        '    "Codec",\n'
        '    "codec",\n'
        '    "mrpc_types",\n'
        "]\n"
    )


def gen_py_types(model: Model) -> str:
    L: List[str] = []
    L.append('"""')
    L.append("minirpc 生成的类型与打包函数（Python 侧）")
    L.append("")
    L.append("本文件由 tools/gen.py 自动生成，请勿手工修改。")
    L.append("与 C 侧 %s 使用同一份 " % _rel(
        os.path.join(_PATHS["gen_dir"], "mrpc_service.h")))
    L.append("%s，" % _rel(os.path.join(_PATHS["proto_dir"], PROTO_FILE)))
    L.append("线格式为 protobuf（nanopb WIRE），两端逐字节一致。")
    L.append("")
    L.append("本模块属于实测工程，不属于框架本体。框架通过")
    L.append("minirpc.codec.ServiceCodec 接口与它交互，框架不 import 本模块。")
    L.append('"""')
    L.append("")
    L.append("from __future__ import annotations")
    L.append("")
    L.append("from typing import Any, Dict, Mapping")
    L.append("")
    L.append("from . import minirpc_pb2 as pb")
    L.append("")
    L.append("")

    def msg_class(full_name: str) -> str:
        return model.msg(full_name).name

    for m in model.methods:
        req = model.msg(m.req_type)
        ret = model.msg(m.ret_type)

        L.append(f"def pack_args_{m.service}_{m.name}(**kwargs: Any) -> bytes:")
        L.append(f'    """{m.service}.{m.name} 参数 → protobuf 线格式字节。"""')
        if req.is_empty:
            L.append("    if kwargs:")
            L.append('        raise TypeError(f"' + m.service + "." + m.name +
                     ' 不接受参数: {list(kwargs)}")')
            L.append("    return b\"\"")
        else:
            L.append(f"    msg = pb.{msg_class(m.req_type)}(**kwargs)")
            L.append("    return msg.SerializeToString()")
        L.append("")
        L.append("")

        L.append(f"def unpack_args_{m.service}_{m.name}(data: bytes) -> Dict[str, Any]:")
        L.append(f'    """protobuf 线格式字节 → {m.service}.{m.name} 参数字典。"""')
        if req.is_empty:
            L.append("    return {}")
        else:
            L.append(f"    msg = pb.{msg_class(m.req_type)}()")
            L.append("    msg.ParseFromString(data)")
            L.append("    return {")
            for fld in req.fields:
                L.append(f'        "{fld.name}": msg.{fld.name},')
            L.append("    }")
        L.append("")
        L.append("")

        L.append(f"def unpack_ret_{m.service}_{m.name}(data: bytes) -> Any:")
        L.append(f'    """protobuf 线格式字节 → {m.service}.{m.name} 返回值。"""')
        if ret.is_empty:
            L.append("    return None")
        else:
            L.append(f"    msg = pb.{msg_class(m.ret_type)}()")
            L.append("    msg.ParseFromString(data)")
            L.append("    return msg")
        L.append("")
        L.append("")

    L.append("# 方法 ID → 服务/方法/请求类型/响应类型/是否远端实现/是否允许异步")
    L.append("METHODS: Dict[int, Dict[str, Any]] = {")
    for m in model.methods:
        L.append(f"    {m.method_id}: {{")
        L.append(f'        "service": "{m.service}",')
        L.append(f'        "name": "{m.name}",')
        L.append(f'        "args": "{m.req_type}",')
        L.append(f'        "ret": "{m.ret_type}",')
        L.append(f'        "remote": {m.remote},')
        L.append(f'        "async": {m.async_capable},')
        L.append("    },")
    L.append("}")
    L.append("")
    L.append("# \"服务.方法\" → 方法 ID")
    L.append("METHOD_IDS: Dict[str, int] = {")
    for m in model.methods:
        L.append(f'    "{m.service}.{m.name}": {m.method_id},')
    L.append("}")
    L.append("")
    L.append("# 布局哈希（与 C 侧 MRPC_LAYOUT_HASH 同源，用于上位机自检）")
    L.append(f"LAYOUT_HASH = 0x{layout_hash(model):08X}")
    L.append("")
    L.append("")
    L.append("# ---------------------------------------------------------------- 框架适配")
    L.append("")
    L.append("# Codec 实现框架侧的 minirpc.codec.ServiceCodec 接口（duck typing，")
    L.append("# 生成代码不 import 框架，避免框架与本份 IDL 产生循环依赖）。")
    L.append("class Codec:")
    L.append('    """把本模块的方法表与打包函数适配成框架可用的 ServiceCodec。"""')
    L.append("")
    L.append("    method_ids = METHOD_IDS")
    L.append("")
    L.append("    def pack_args(self, method: str, args: Mapping[str, Any]) -> bytes:")
    L.append('        """方法名 + 关键字参数 → 请求负载字节。"""')
    L.append("        svc, name = method.split('.', 1)")
    L.append('        fn = globals().get(f"pack_args_{svc}_{name}")')
    L.append("        if fn is None:")
    L.append('            raise KeyError(f"未找到参数打包函数: {method}")')
    L.append("        return fn(**args)")
    L.append("")
    L.append("    def unpack_ret(self, method: str, data: bytes) -> Any:")
    L.append('        """响应负载字节 → 返回值对象。"""')
    L.append("        svc, name = method.split('.', 1)")
    L.append('        fn = globals().get(f"unpack_ret_{svc}_{name}")')
    L.append("        if fn is None:")
    L.append('            raise KeyError(f"未找到返回值解包函数: {method}")')
    L.append("        return fn(data)")
    L.append("")
    L.append("")
    L.append("#: 模块级单例，直接传给 minirpc.client.RpcClient(link, codec)")
    L.append("codec = Codec()")
    return "\n".join(L) + "\n"


# ---------------------------------------------------------------- 主流程


def write_if_changed(path: str, content: str) -> bool:
    os.makedirs(os.path.dirname(path), exist_ok=True)
    if os.path.isfile(path):
        with open(path, "r", encoding="utf-8") as f:
            if f.read() == content:
                return False
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(content)
    return True


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="minirpc 代码生成器（descriptor 驱动）")
    ap.add_argument("--desc", default=DESC_PATH, help="protoc 导出的 FileDescriptorSet")
    ap.add_argument("--options", default=None,
                    help="nanopb 静态分配约束文件（默认取 <proto-dir>/%s）" % OPTIONS_FILE)
    ap.add_argument("--pb2", default=None,
                    help="protoc 生成的 Python 绑定（默认取 <py-gen-dir>/minirpc_pb2.py）")
    ap.add_argument("--proto-dir", default=None,
                    help="IDL 所在目录（默认 bench/esp32-c5/idl；S3 bench 复用同一份 .proto）")
    ap.add_argument("--gen-dir", default=None,
                    help="C 侧派生产物输出目录（默认 bench/esp32-c5/gen）")
    ap.add_argument("--py-gen-dir", default=None,
                    help="Python 侧派生产物输出目录（默认 bench/esp32-c5/gen/python/minirpc_gen）")
    args = ap.parse_args(argv)

    # 覆盖路径：必须在构造 Model 与调用各 gen_* 之前完成，
    # 因为生成文件里的注释会引用这些路径。
    if args.proto_dir:
        _PATHS["proto_dir"] = os.path.abspath(args.proto_dir)
    if args.gen_dir:
        _PATHS["gen_dir"] = os.path.abspath(args.gen_dir)
    if args.py_gen_dir:
        _PATHS["py_gen_dir"] = os.path.abspath(args.py_gen_dir)

    proto_dir = _PATHS["proto_dir"]
    gen_dir = _PATHS["gen_dir"]
    py_gen_dir = _PATHS["py_gen_dir"]

    options_path = args.options or os.path.join(proto_dir, OPTIONS_FILE)
    pb2_path = args.pb2 or os.path.join(py_gen_dir, "minirpc_pb2.py")

    model = Model(args.desc, options_path, pb2_path)
    global _MSGS
    _MSGS = model.messages

    outputs = [
        (os.path.join(gen_dir, "mrpc_service.h"), gen_service_h(model)),
        (os.path.join(gen_dir, "mrpc_service.c"), gen_service_c(model)),
        (os.path.join(py_gen_dir, "mrpc_types.py"), gen_py_types(model)),
        (os.path.join(py_gen_dir, "__init__.py"), gen_py_pkg_init(model)),
    ]
    for path, content in outputs:
        changed = write_if_changed(path, content)
        rel = os.path.relpath(path, ROOT)
        print(f"[gen] {'写入' if changed else '未变'} {rel}")

    print(f"[gen] 方法数 {len(model.methods)}，消息数 {len(model.messages)}，"
          f"布局哈希 0x{layout_hash(model):08X}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
