# issue #2：帧解析器缓冲容量与单帧上限绑定，导致粘包时整帧丢失

- **Issue**：https://github.com/wyufeng/minirpc/issues/2
- **状态**：已修复（提交 `ed25b9a`）
- **发现于**：远程控制工程（`remote-ctl`）的联调收尾阶段

本文档是 issue 的正文存档，同时保留「问题 → 根因 → 实测 → 修复 → 验证」
的完整链路，供后来者回看。

---

## 问题概述

帧解析器的**缓冲容量与单帧上限被绑成了同一个常量**（都是
`MRPC_MAX_FRAME_SIZE` / `MAX_FRAME_SIZE`）。

结果是：**一次读入的字节数只要超过这个容量，已经完整到达的帧会被整帧丢弃**
—— 因为裁剪策略砍掉的是缓冲**头部**的字节，而那里正好是一整帧的帧头。

Python 侧实测：**一次 feed 257 字节必丢，256 字节刚好安全**。

这与头文件里对「粘包」的承诺不一致（见下文「与文档的矛盾」）。

---

## 复现（Python 侧，零修改，用库默认配置）

```python
import sys
sys.path.insert(0, "python")          # 在 minirpc 仓库根目录下运行
import minirpc.frame as mf

CAP = mf.MAX_FRAME_SIZE               # 256
HDR = mf.FRAME_HEADER_SIZE            # 12

def full_frame(req_id):
    # 满帧：payload = CAP - 12
    return mf.build_frame(1, req_id, mf.MsgType.ONEWAY, b"\xAB" * (CAP - HDR))

# 情形 A：满帧 + 1 字节，一次喂入（典型粘包）
p = mf.FrameParser()                  # 默认配置，缓冲上限 = 256
r, fr = p.feed(full_frame(1) + b"\x00")
print(r.name, fr)                     # → NEED_MORE None    ← 整帧丢失
print(len(p.pending_bytes))           # → 11（只剩半截帧头）

# 情形 B：同样内容，缓冲配大
p2 = mf.FrameParser(max_frame_size=CAP + 4096)
r2, fr2 = p2.feed(full_frame(1) + b"\x00")
print(r2.name, len(fr2))              # → OK 256   ← 正常

# 情形 C：逐帧喂入（每次读完缓冲就空了）
p3 = mf.FrameParser()
for i in (1, 2, 3):
    r3, fr3 = p3.feed(full_frame(i))
    print(r3.name, len(fr3))          # → OK 256 / OK 256 / OK 256  ← 正常
```

实测输出：

```
NEED_MORE None
11
OK 256
OK 256
OK 256
OK 256
```

**关键点**：触发条件不是「帧长 == 缓冲上限」，而是

```
len(feed) + 缓冲内剩余未处理字节 > 缓冲容量
```

逐帧喂入时解析器每吐一帧就把缓冲清空，永远不会超限，所以问题不出现；
一次喂入多帧就必然溢出。

---

## 根因

### Python 侧

`python/minirpc/frame.py`：

```python
class FrameParser:
    def __init__(self, max_frame_size: int = MAX_FRAME_SIZE):
        self._buf = bytearray()
        self._max = max_frame_size          # ← 同一个常量同时是「单帧上限」和「缓冲容量」

    def feed(self, data):
        self._buf.extend(data)
        if len(self._buf) > self._max:
            overflow = len(self._buf) - self._max
            del self._buf[:overflow]         # ← 砍掉缓冲头部
```

`del self._buf[:overflow]` 砍的是**头部**。当缓冲里已经装着一整帧又要追加新数据时，
被砍掉的正好是**那帧的帧头** → `_find_header()` 找不到 → 整帧作废。

### C 侧

`include/minirpc_frame.h`：

```c
typedef struct {
    uint8_t buf[MRPC_MAX_FRAME_SIZE];    // ← 容量 = 单帧上限
    size_t len;
    size_t delivered_len;
} mrpc_frame_parser;
```

`src/minirpc_frame.c` 的 `parser_append()` 与 Python 侧同构：
`memmove(p->buf, p->buf + drop, p->len - drop)` —— 同样丢弃最旧的字节。

两侧行为完全一致 —— 这也再次印证差分测试为什么没抓到它（见下）。

---

## 影响

- **真实串口（115200）**：每次 read 只有几十~几百字节，默认配置下**踩不到**。
- **内存链路 / TCP / 大包 USB CDC**：一次 read 可能拿到整块甚至多个帧，**必踩**。
- 丢帧表现为「服务端只收到一部分块」，上层如果不做重传/校验，会静默丢数据；
  如果做重传，遇到**规律性丢帧**（每次都丢头部若干帧）会表现为重传风暴或传输卡死。

---

## 差分测试为什么没抓到

`tests/test_frame_diff.py` 比对的是「C 侧与 Python 侧行为是否一致」，
**两侧一致地丢帧时，测试判定通过**。这是差分测试的固有盲区：
它保证「两端一样」，不保证「两端都对」。

用差分测试的随机用例生成逻辑（600 条，seed 20261206）统计
「流里有合法帧但没解析出来」的比例：

```
出现「流里有合法帧但没解析出来」的用例：114 条（19.0%）
```

---

## 修复

采纳**方案 A：引入独立的缓冲容量宏**。

### C 侧

```c
#ifndef MRPC_FRAME_BUF_SIZE
#define MRPC_FRAME_BUF_SIZE (MRPC_MAX_FRAME_SIZE * 2u)
#endif
```

`mrpc_frame_parser.buf` 改用 `MRPC_FRAME_BUF_SIZE`，编译期可覆盖。

### Python 侧

```python
FrameParser(max_frame_size=..., buffer_size=...)
# buffer_size 省略时取 2 倍单帧上限
```

### 一处必须跟着改的判据

「帧超长」的判据要从「缓冲容量」改回「**单帧上限**」：

```c
- if (total > sizeof(p->buf)) {         /* 缓冲容量 */
+ if (total > MRPC_MAX_FRAME_SIZE) {    /* 单帧上限 */
```

缓冲比单帧大是常态（大缓冲是为了容下粘包）。若按缓冲容量判，
一个 `payload_len` 略大于单帧上限的帧会被误判为「合法但没收全」，
永久卡在缓冲里 —— 帧永远吐不出来。

### 差分测试补「正确性基准」维度

```
真值   = 逐字节喂入（解析器每吐一帧就清空缓冲，永不溢出裁剪）
被测   = 同一分片方案 + 缓冲配够（容量 ≥ 单次喂入量 + 一个满帧）
断言   = 两者吐出的帧序列逐帧相同
```

这条断言**不参与** C/Python 一致性比对（那是差分的职责）：
两侧可以一起错，但都不许比真值差。

旧实现下它根本没法通过 —— 那时缓冲容量被钉死在单帧上限上，
压根没有「配够」这个选项。

同时补定向用例：满帧粘包（N=2/3/5）、满帧+N 字节的精确边界。

---

## 实测结果

Python 侧：

| 场景 | 修复前 | 修复后 |
|---|---|---|
| 满帧 + 1 字节，一次喂入 | `NEED_MORE`（整帧丢失） | `OK 256` |
| 两个满帧，一次喂入 | 只交付第 2 帧 | `OK 256`（第 1 帧保留） |
| 三个满帧，一次喂入 | 只交付第 3 帧 | 依次交付 3 帧 |

C 侧（`mrpc_frame_feed`，同一场景）：

| 场景 | 修复前 | 修复后 |
|---|---|---|
| 满帧 + 1 字节，一次喂入 | 交付 0 字节（丢帧） | 交付 256 字节 |
| 两个满帧，一次喂入 | 只交付第 2 帧 | 交付第 1 帧 |

盲区量化（600 条随机用例中「流里有合法帧但没解析出来」的比例）：

| 版本 | 比例 |
|---|---|
| 修复前 | 114 条（19.0%） |
| 修复后（默认缓冲） | 25 条（4.2%） |

剩下的 4.2% 是「单次喂入 1000 字节 > 默认缓冲 512」的场景 ——
这正是需要**调用方按链路配缓冲**的情况（真实串口一次只读几十~几百字节，
不踩；TCP / USB CDC 一次给整窗，需要把 `MRPC_FRAME_BUF_SIZE` 调大）。
换句话说，这部分不再能靠默认值兜住，而是变成一个**显式的配置项**。

---

## 验证

- 差分测试 680 用例 0 分叉（C ↔ Python 逐字节对齐）
- 正确性基准 420 个含合法帧的用例 0 丢帧
- `tests/test_frame.c` 530 通过 0 失败（含新增 issue #2 专项用例）
- `tests/test_python_frame.py` 58 通过 0 失败（含新增 issue #2 专项用例）
- 其余 16 组 C / Python 测试全部 0 失败
- TSAN 0 处数据竞争，ASAN 干净

---

## 兼容性

不改线格式、不改方法号，不影响已部署的固件与客户端。
默认缓冲变大 → 原本丢帧的场景不再丢帧；原本不丢帧的场景行为不变
（逐字节喂入时两者等价）。
