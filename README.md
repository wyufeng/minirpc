# minirpc

面向 **MCU 异构多核 / 裸机或 RTOS** 的轻量级 RPC 运行时。

自研的重点不在通信本身，而在 **IDL → 多语言 stub 的生成链** 与 **RPC 运行时**：
帧格式与编解码交给成熟方案（protobuf 线格式 + [nanopb](https://jpa.kapsi.fi/nanopb/)），
框架层负责方法分发、请求路由、转发、编码协商与零拷贝直投。

- **语言**：C（固件侧）+ Python（上位机侧）
- **传输**：链路抽象定在「帧级」，串口 / TCP / 共享内存同构可插
- **编解码**：WIRE（protobuf 线格式，跨架构安全）/ LAYOUT（同 ABI 下 struct 内存镜像直投）
- **体积**：nanopb 运行时为静态分配，无堆、无动态内存

---

## 特性

| 能力 | 说明 |
|---|---|
| 帧格式统一 | 12 字节帧头 + CRC16（覆盖 magic + len），杜绝 magic 误命中导致的流错位 |
| 链路抽象 | 传输层只负责「收发整帧」，帧同步/CRC/槽位所有权下沉到各链路内部 |
| 转发路由 | 主核可作为从核的转发代理，`mrpc_forward_table` 维护 client↔target 映射 |
| 编码协商 | 6 字节 HELLO 握手协商能力位与布局哈希，哈希不一致自动降级 WIRE 而非拒服务 |
| 零拷贝直投 | 同架构同 ABI 下，nanopb 生成的定长 POD 结构体可按内存布局直接投递，省一次序列化 |
| 原地解码 | `mrpc_dispatch_view` 直接在链路缓冲上 `pb_decode`，省一次 memcpy |
| 跨语言一致 | C(nanopb) 与 Python(protobuf) 的字节级一致性由测试向量强制保证 |
| 代码生成 | `.proto` 单一声明源，protoc + nanopb 插件 + 自研 descriptor 驱动生成器产出 C / Python stub |

---

## 目录结构

```
minirpc/
├── include/            # 公开头文件（minirpc.h / minirpc_frame.h / minirpc_link.h / minirpc_err.h）
├── src/                # 运行时实现：核心分发、帧格式、链路
├── idl/                # IDL 唯一来源
│   ├── minirpc.proto     #   消息与服务定义（protobuf 自定义 option 分配 method_id）
│   └── minirpc.options   #   nanopb 静态分配约束（max_size / max_count）
├── gen/                # 生成产物：C 方法表与类型化适配层（由 tools/gen.py 产出）
├── python/minirpc/     # Python 客户端 + protobuf 绑定 + 生成的类型打包函数
├── tests/              # C / Python 测试与跨语言黄金向量
├── third_party/nanopb/ # vendored nanopb 0.4.9.3 运行时（含生成器）
├── tools/              # build.sh / compile.sh / gen.py
└── docs/               # 架构设计与各阶段决策记录
```

---

## 快速开始

### 1. 准备工具链

生成代码需要 protoc 与 nanopb 生成器（已 vendored，但生成器本身需要 Python 环境）：

```bash
python -m venv tools/.venv-gen
tools/.venv-gen/Scripts/pip install protoc-wheel-0==25.3 nanopb==0.4.9.3 protobuf==5.29.3
```

> `nanopb` pip 包自带的 `nanopb_pb2.py` 是用 protobuf 5.x 生成的，与 protoc 25.3 不匹配，
> 需用 protoc 25.3 自行生成一份覆盖。详见
> [docs/决策-2026-12-06-编解码切换nanopb-wire.md](docs/决策-2026-12-06-编解码切换nanopb-wire.md) 第 5 节。

### 2. 构建与测试

```bash
bash tools/build.sh          # 代码生成 → 编译 → 跑全部测试
bash tools/build.sh --gen    # 只跑代码生成
```

脚本会优先用本机 gcc；没有则自动转 WSL 编译（路径自动转换）。

### 3. 定义接口

```proto
// idl/minirpc.proto
syntax = "proto3";
package minirpc;
import "google/protobuf/descriptor.proto";

extend google.protobuf.MethodOptions {
  uint32 mrpc_method_id = 50001;   // 显式分配，禁止依赖声明顺序
  bool   mrpc_remote    = 50002;
}

message DeviceInfo {
  uint32 model = 1;
  string name  = 2;      // 约束见 idl/minirpc.options
  float  temp  = 3;
}

service Device {
  rpc getInfo (Void) returns (DeviceInfo) {
    option (minirpc.mrpc_method_id) = 1;
  }
}
```

```ini
# idl/minirpc.options —— nanopb 静态分配约束的唯一权威来源
minirpc.DeviceInfo.name   max_size:32
```

### 4. 实现与调用

```c
/* C 侧：实现类型化函数，签名由生成器固定 */
int mrpc_impl_Device_getInfo(minirpc_DeviceInfo *result)
{
    result->model = 0x1234;
    strncpy(result->name, "servo-0", sizeof(result->name) - 1);
    result->temp = 36.5f;
    return 0;
}
```

```python
# Python 侧
from minirpc.client import RpcClient

client = RpcClient(link)                    # link 需实现 send_frame / recv_frame
info = client.call("Device.getInfo")        # 返回 protobuf 消息对象
client.call_oneway("Device.setLed", r=255, g=0, b=0)
```

---

## 编码模式

| 模式 | 适用条件 | 行为 |
|---|---|---|
| **WIRE** | 始终可用 | protobuf 线格式，跨架构安全 |
| **LAYOUT** | 同架构同 ABI 且布局哈希一致 | struct 内存镜像直投，省一次序列化 |

启用 LAYOUT 的合取条件：

```
use_layout = method->layout_capable
           && link->negotiated
           && (peer_caps & MRPC_CAP_LAYOUT)
           && peer_layout_hash == local_layout_hash
```

布局哈希（FNV-1a 32 位）的输入是「消息字段结构 + 静态分配上限」的规范化 token，
而非编译后的内存字节——padding 与编译器细节在跨架构下不可比。

---

## 测试

| 测试 | 内容 |
|---|---|
| `tests/test_core.c` | 核心运行时：req_id 分配、转发表、本地分发、未知方法、转发流、编码选择、握手与 LAYOUT 直投 |
| `tests/test_frame.c` | 帧格式层 C / Python 字节一致性（268 项） |
| `tests/test_wire.c` | **C(nanopb) 与 Python(protobuf) 逐字节一致**（71 项）+ 畸形输入拒绝 |
| `tests/test_client.py` | Python 客户端端到端：调用、编解码、错误响应、超时、oneway（16 项） |

`test_wire` 的核心做法：Python 侧用 protobuf 运行时产出黄金向量，
C 侧用 nanopb **解码后再重新编码**，要求重编码结果与 Python 的字节**逐字节相同**。
两端字段号、字段类型、或 protobuf3「默认值不编码」规则有任何差异，重编码结果就会不同。

---

## 文档

- [架构设计](docs/架构设计.md) —— 需求约束、关键决策、模块划分
- [决策：序列化选型 nanopb](docs/决策-2026-12-06-序列化选型nanopb.md)
- [决策：核间零拷贝与类型化传输层](docs/决策-2026-12-06-核间零拷贝与类型化传输层.md)
- [决策：编解码切换 nanopb WIRE](docs/决策-2026-12-06-编解码切换nanopb-wire.md)

---

## License

[MIT](LICENSE)

第三方组件：[nanopb](https://jpa.kapsi.fi/nanopb/) 0.4.9.3（MIT，vendored 于 `third_party/nanopb/`）。
