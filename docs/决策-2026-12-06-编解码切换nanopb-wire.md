---
date: 2026-12-06
project: P09-ESP32实验
type: 决策
tags: [P09-ESP32实验, AI-WorkBuddy, 决策, 自研RPC, nanopb, protobuf, 代码生成, 工具链, WIRE, LAYOUT]
status: 现行
---

# 决策：编解码切换到 nanopb WIRE，废弃自研 IDL

> 关联：[决策-2026-12-06-序列化选型nanopb.md](./决策-2026-12-06-序列化选型nanopb.md)、
> [决策-2026-12-06-核间零拷贝与类型化传输层.md](./决策-2026-12-06-核间零拷贝与类型化传输层.md)、
> [架构设计.md](./架构设计.md)
>
> **本文档是第七版决策文档的落地续篇**：七版把框架层（编码协商 / 帧视图 /
> LAYOUT 直投 / 握手）做完并与编解码格式解耦，本版把编解码本身换掉。

## 1. 拍板的三件事

| 议题 | 结论 | 理由 |
|---|---|---|
| 下一阶段主线 | **切 nanopb WIRE** | 自研固定布局的线格式不跨架构安全，且已经在七版证明「框架层不需要动」 |
| nanopb 集成方式 | **运行时 vendored 进仓库**（`third_party/nanopb/`） | 固件构建必须离线可复现；pip 包的生成器还带 protobuf 版本绑定问题 |
| 旧 IDL 与 `tools/gen.py` | **完全废弃** | 两套 IDL 必然漂移；`minirpc.idl` 的类型集比 protobuf 窄，保留只会诱使人写新代码进旧路 |

## 2. 落地形态

```
idl/minirpc.proto ──┬─ protoc + nanopb 插件 ──▶ build/gen/minirpc.pb.{h,c}   （C 侧消息结构体 + 描述符）
                    ├─ protoc ──▶ build/minirpc.desc                          （FileDescriptorSet）
                    └─ protoc ──▶ python/minirpc/minirpc_pb2.py               （Python 侧绑定）
idl/minirpc.options ──── nanopb 静态分配约束（max_size / max_count）
                          │
                          ▼
                     tools/gen.py ──┬─▶ gen/mrpc_service.{h,c}      （方法表 + 编解码包装 + 调用适配）
                                  └─▶ python/minirpc/mrpc_types.py  （打包/解包 + METHOD_IDS）
```

**`tools/gen.py` 从此不再解析任何自研 IDL**，输入只有 protoc 产出的
FileDescriptorSet + `.options` 文件。

## 3. 三个关键设计点

### 3.1 method_id 用自定义 option 显式分配

```protobuf
extend google.protobuf.MethodOptions {
  uint32 mrpc_method_id = 50001;   // 0 = 未分配
  bool   mrpc_remote    = 50002;   // true = 该方法在远端实现
}
```

**严禁依赖 service 内的声明顺序**——中间插入一个方法会让全部方法号重排，
固件与上位机工具直接对不上。生成器遇到缺 `mrpc_method_id` 的方法直接报错退出，
不做隐式编号。

`mrpc_remote` 不是 protobuf 的概念，是本项目的拓扑约束
（从核不能直接与上位机对话，主核须转发），所以自定义。

> 实现踩坑：最初把 `extend` 单独放在 `minirpc_ext.proto`，
> 但 nanopb 不为「只有 extend、没有 message」的文件生成 `.pb.h`，
> 主文件却 `#include` 了它 → 编译失败。
> **合并进 `minirpc.proto` 解决**（nanopb 会正确忽略 MethodOptions 扩展）。

### 3.2 nanopb 约束放 `.options`，不内联注解

```ini
minirpc.DeviceInfo.name   max_size:32
minirpc.StatusFrame.joint max_count:8
```

- `.proto` 因此**不必** `import "nanopb.proto"`，
  Python 侧生成的 `minirpc_pb2.py` 零 nanopb 依赖 —— 上位机只需标准 protobuf 运行时。
- 代价：约束与字段分离，靠文件名约定关联（nanopb 自动找同名 `.options`，
  `.proto` 在子目录时需加 `--nanopb_opt=-Iidl`）。
- **有界是 LAYOUT 直投的前提**：无界字段在 nanopb 里退化成 `pb_callback_t`（含指针），
  直投即崩。生成器据此算 `layout_capable`。

### 3.3 LAYOUT 直投在 nanopb 下依然成立

七版的编码寻址规则不变：**链路 × 方法合取，缺一即 WIRE**。

```
use_layout = method->layout_capable && link->negotiated
              && (peer_caps & MRPC_CAP_LAYOUT)
              && peer_layout_hash == local_layout_hash
```

nanopb 的结构体是**按值内嵌**的静态结构（无指针、无变长），
同架构同 ABI 下两侧内存镜像逐字节相同 → 直投就是一次 memcpy，
省掉整个编解码。布局哈希仍由生成器计算，
输入是「消息的类型与字段结构 + 静态分配上限」，不是编译后的内存字节
（padding 与编译器实现细节跨架构不可比）。

**帧头不变**：12 字节，编码标志仍借用 type 的 bit7。

## 4. 实现要点

- **返回缓冲区先清零**：实现函数只填自己关心的字段，未填的字段必须是确定的默认值，
  否则 nanopb 会把栈上的垃圾编码上线。（`src/minirpc.c` 的 `mrpc_dispatch_request`）
- **解码前先 memset 目标结构体**：`pb_decode` 会把未出现的字段置为默认值，
  但 `char name[32]` 的尾部残留不会清零。生成器在每个 decode 包装里加 memset，
  保证解码结果与发送端逐字节可比。
- **调用适配层**：框架方法表用无类型函数指针（`const void*` / `void*`），
  生成器为每个方法生成薄适配层把 `void*` 转回具体消息类型。
- **Python 侧从 `ctypes` 固定布局改为 protobuf 运行时**：
  `mrpc_types.py` 产出 `pack_args_{svc}_{name}` / `unpack_ret_{svc}_{name}`
  （函数名保持不变，`client.py` 的动态查找不用改），
  返回值是 protobuf 消息对象而不是 ctypes 结构体。

## 5. 工具链锁定

| 组件 | 版本 | 说明 |
|---|---|---|
| nanopb 运行时 | 0.4.9.3 | vendored 在 `third_party/nanopb/`，含 `pb.h` `pb_common.c` `pb_encode.c` `pb_decode.c` |
| protoc | 25.3 | 来自 PyPI `protoc-wheel-0`（GitHub release 在本机网络不可达时的可用渠道） |
| protobuf Python 运行时 | 5.29.3 | 上位机 / 生成器侧 |
| nanopb 生成器用 protobuf | 4.25.3 | 与 protoc 25.3 匹配 |

> 踩坑：pip 版 nanopb 0.4.9.3 自带的 `nanopb_pb2.py` 是用 protobuf 5.x 生成的，
> 报 `cannot import name 'runtime_version'`。
> 用 protoc 25.3 自行生成 `nanopb_pb2.py` 覆盖（标注 "Protobuf Python Version: 4.25.3"）解决。

## 6. 验证

| 测试 | 内容 | 结果 |
|---|---|---|
| `tests/test_core.c` | 核心运行时：req_id / 转发 / 协商 / WIRE 解码 / LAYOUT 直投 | 全部通过 |
| `tests/test_frame.c` | 帧格式层 C/Python 字节一致性 | 268 通过 |
| `tests/test_wire.c` | **C(nanopb) 与 Python(protobuf) 逐字节一致** | 71 通过 |
| `tests/test_client.py` | Python 客户端端到端 | 16 通过 |

`test_wire` 的做法：Python 侧用 protobuf 运行时产出黄金向量
（`tests/wire_vectors.json`），C 侧用 nanopb **解码后再重新编码**，
要求重编码结果与 Python 的字节**逐字节相同**。
只要两端的字段号、字段类型、或 protobuf3「默认值不编码」规则有任何差异，
重编码结果就会不同 → 测试立即失败。

一条命令跑全套：`bash tools/build.sh`
（protoc → 生成器 → 编译 → C 测试 → Python 测试；没有本机 gcc 时自动走 WSL）。

## 7. 净效果

- 框架层（`include/minirpc.h`、`src/minirpc.c`、`src/minirpc_frame.c`、
  `src/minirpc_link.c`）**一行未动**——七版的解耦设计成立。
- 代码量：删掉 792 行的自研 IDL 解析器与自研 marshal/unmarshal，
  换成 500 行的 descriptor 驱动生成器 + vendored nanopb 运行时。
- 线格式从「自研定长小端」变成「protobuf 标准线格式」，
  跨架构安全，且与生态工具（grpcurl、protoscope）直接兼容。
- 待办见 [架构设计.md](./架构设计.md) 第 7 节。
