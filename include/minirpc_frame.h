/*
 * minirpc - 帧格式层
 *
 * 帧格式（12 字节固定帧头 + payload），小端：
 *
 *   偏移  长度  字段        说明
 *   0     2    magic       0xA5 0x5A
 *   2     1    version     协议版本，当前 1
 *   3     1    type        帧类型，见 mrpc_msg_type
 *   4     2    method_id   方法路由 ID，小端
 *   6     2    req_id      请求响应配对 ID，小端
 *   8     2    length      payload 字节数，小端
 *   10    2    hdr_crc     CRC16，覆盖帧头字节 [0, 10)
 *   12    N    payload
 *
 * 设计要点：
 *  1. hdr_crc 必选，覆盖 magic..length。magic 单独做帧同步不够可靠：
 *     payload 中天然可能出现 0xA5 0x5A，一旦误判为帧头，length 又是错的，
 *     接收端会从错位处一路解析下去。magic + CRC 双重校验把误命中概率
 *     从 1/65536 压到 1/2^32 量级。
 *  2. method_id / req_id 放在帧头而非 payload：收到帧先看头就能路由和配对，
 *     payload 可以延迟反序列化。
 *  3. 固定 12 字节，无变长字段，无对齐填充。
 *
 * CRC16 参数：多项式 0x1021，初值 0xEF4A，不反射，无最终异或。
 */

#ifndef MINIRPC_FRAME_H
#define MINIRPC_FRAME_H

#include <stddef.h>
#include <stdint.h>

#include "minirpc_assert.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MRPC_MAGIC0 0xA5u
#define MRPC_MAGIC1 0x5Au
#define MRPC_VERSION 0x01u
#define MRPC_FRAME_HEADER_SIZE 12u

/*
 * 单帧上限。payload 最大长度 = MRPC_MAX_FRAME_SIZE - MRPC_FRAME_HEADER_SIZE。
 * 默认 256 字节（含帧头），payload 上限 244 字节 —— 控制在 256B 以内，
 * 保证 protobuf 单包不超过一个帧。需要更大时在编译期覆盖 -DMRPC_MAX_FRAME_SIZE=...。
 */
#ifndef MRPC_MAX_FRAME_SIZE
#define MRPC_MAX_FRAME_SIZE 256u
#endif

/*
 * 帧解析器的**缓冲容量**。与 MRPC_MAX_FRAME_SIZE 是两个独立的概念：
 *
 *   MRPC_MAX_FRAME_SIZE  单帧上限 —— payload 最大长度 = 它 - 帧头大小。
 *                         决定「线格式上单帧能有多大」。
 *   MRPC_FRAME_BUF_SIZE  解析器缓冲容量 —— 决定「一次能攒多少字节再组帧」。
 *
 * 为什么要解耦
 * ------------
 * 缓冲容量必须能容纳「单帧 + 单次读入的字节数」。链路一次交给解析器
 * 多少字节是**调用方决定**的（真实串口几十~几百字节，TCP / USB CDC 可能
 * 一次给整窗甚至多帧），而单帧上限与它无关。
 *
 * 两者绑在一起时，只要「一次读入量 + 缓冲内剩余字节 > 缓冲容量」，
 * 解析器就会**丢弃最旧的字节**来腾空间 —— 而最旧的字节往往正好是一整帧的
 * **帧头**，于是这帧被整帧作废，接收端只能重同步。
 *
 * 典型症状：一次 feed 257 字节必丢帧，256 字节刚好安全（默认 256 上限下）。
 *
 * 默认取 2 倍单帧上限：既能容下「一满帧 + 一满帧」的粘包，
 * 又不显著增加 RAM 占用。需要更大（例如一次交付整个数据窗口）时
 * 在编译期覆盖 -DMRPC_FRAME_BUF_SIZE=...。
 */
#ifndef MRPC_FRAME_BUF_SIZE
#define MRPC_FRAME_BUF_SIZE (MRPC_MAX_FRAME_SIZE * 2u)
#endif

/* CRC16 初值 */
#define MRPC_CRC16_INIT 0xEF4Au

/* 帧类型 */
typedef enum {
    MRPC_MSG_REQUEST = 0,
    MRPC_MSG_RESPONSE = 1,
    MRPC_MSG_ONEWAY = 2,
    MRPC_MSG_ERROR = 3,
    MRPC_MSG_HANDSHAKE = 4 /* 启动握手：协商布局哈希与能力位 */
} mrpc_msg_type;

/*
 * type 字节的位布局：
 *
 *   bit7   MRPC_FRAME_FLAG_LAYOUT   编码标志：payload 是 WIRE 线格式还是 LAYOUT 内存镜像
 *   bit6   MRPC_FRAME_FLAG_PUSH     方向位：1 = 服务端 → 客户端的推送帧
 *   bit0-5                           帧类型（见 mrpc_msg_type）
 *
 * 借用 type 的空闲位，帧头保持 12 字节不变。
 *
 * 方向位为什么必须存在
 * --------------------
 * ONEWAY 帧原本只有一种语义：「客户端 → 服务端的单向请求」，
 * 接收端会查方法表、解码参数、**执行本地实现**。
 * 服务端要主动给客户端推数据时，如果也用 ONEWAY 且不带方向位，
 * 客户端会把它当成「客户端发来的单向请求」去执行本地 impl —— 语义完全错位。
 *
 * 因此 bit6 用来消歧：
 *   bit6 = 0  → 客户端 → 服务端的单向请求（历史行为，一字未改）
 *   bit6 = 1  → 服务端 → 客户端的推送帧（接收端**不执行**任何本地 impl）
 *
 * 推送帧的 payload 语义与响应帧一致：**结果结构体的编码字节**
 * （服务端用方法表的 encode 编，客户端用 client codec 的 decode_ret 解）。
 */
#define MRPC_FRAME_FLAG_LAYOUT 0x80u
#define MRPC_FRAME_FLAG_PUSH 0x40u

/* 帧头里两个标志位的合集（组帧/解帧时按这个掩码透传） */
#define MRPC_FRAME_FLAGS_MASK (MRPC_FRAME_FLAG_LAYOUT | MRPC_FRAME_FLAG_PUSH)

/* 帧类型占 type 字节的低 6 位 */
#define MRPC_FRAME_TYPE_MASK 0x3Fu

/* 帧头字段的字节偏移 */
#define MRPC_OFF_MAGIC 0u
#define MRPC_OFF_VERSION 2u
#define MRPC_OFF_TYPE 3u
#define MRPC_OFF_METHOD_ID 4u
#define MRPC_OFF_REQ_ID 6u
#define MRPC_OFF_LENGTH 8u
#define MRPC_OFF_HDR_CRC 10u

/* 帧解析结果 */
typedef enum {
    MRPC_PARSE_OK = 0,          /* 完整帧已取出 */
    MRPC_PARSE_NEED_MORE = 1,  /* 数据不足，等待更多字节 */
    MRPC_PARSE_BAD = 2,         /* 帧头损坏且无法重同步，调用方应丢弃全部缓冲 */
    MRPC_PARSE_CORRUPT = 3      /* 帧头合法但 payload CRC 不符，已跳过该帧 */
} mrpc_parse_result;

/* CRC16：data 长度 length 字节，返回 16 位校验值 */
uint16_t mrpc_crc16(const uint8_t *data, size_t length);

/*
 * 帧解析器状态机。
 *
 * 用法：反复调用 mrpc_frame_feed()，喂入从链路收到的字节。
 * 解析器内部维护缓冲区，调用方只需把新字节追加进去。
 *
 * 粘包：一帧内多出后续字节会被留在缓冲区，下次调用继续取出。
 * 半包：数据不足返回 MRPC_PARSE_NEED_MORE，已收字节被保留。
 * 丢字节：内部扫帧头重同步，见 mrpc_frame_feed() 的说明。
 *
 * 缓冲布局：
 *   buf[0 .. len)            是缓冲区中的全部字节。
 *   buf[0 .. delivered_len)  是**已交付给上层**的帧（当前帧在 buf[0] 处）。
 *   buf[delivered_len .. len) 是尚未处理的字节。
 *
 * 生命周期契约（重要）：
 *   调用方必须在**下一次 mrpc_frame_feed() 调用之前**把已交付的帧取走
 *   （帧长为 delivered_len，内容在 buf[0 .. delivered_len)）。
 *   下一次 feed 入口处解析器会丢弃这段已交付区，把未处理区整体前移，
 *   让未处理区独占整个缓冲。
 *
 *   这样「未处理区」的内容与容量语义就和 Python 侧 FrameParser._buf
 *   完全一致（Python 在吐出帧时就把帧从缓冲里删掉了），
 *   两端的粘包/半包/溢出行为才能逐字节对齐（见 tests/test_frame_diff.py）。
 *
 *   因此：**已交付的帧在下一次 feed 之后不再有效**，需要保留就得自行拷贝。
 */
typedef struct {
    uint8_t buf[MRPC_FRAME_BUF_SIZE];
    size_t len;           /* 缓冲区中有效字节数 */
    size_t delivered_len; /* 已交付帧占用长度：buf[0 .. delivered_len) */
} mrpc_frame_parser;

/* 初始化解析器 */
void mrpc_frame_parser_init(mrpc_frame_parser *p);

/*
 * 向解析器喂入一段字节，然后尝试取帧。
 *
 * 返回值：
 *   MRPC_PARSE_OK         → buf[0 .. delivered_len) 是一帧，帧长为 delivered_len
 *   MRPC_PARSE_NEED_MORE  → 数据还不够
 *   MRPC_PARSE_BAD        → 参数非法（p 或 data 为 NULL），调用方应重置链路
 *   MRPC_PARSE_CORRUPT    → 跳过了一帧损坏数据，调用方可继续调用取下一帧
 *
 * 溢出策略（与 Python 侧 FrameParser.feed 完全一致）：
 *   缓冲容量为 MRPC_MAX_FRAME_SIZE。追加后若超出容量，则**丢弃最旧的字节**，
 *   保留最新的尾部；单次喂入本身就超过容量时，只保留该次数据的尾部。
 *
 * 生命周期：返回 MRPC_PARSE_OK 后，帧在 buf[0 .. delivered_len) 处，
 * 调用方必须在下一次调用前取走（下一次调用会丢弃这段已交付区）。
 *
 * 重同步算法：
 *   逐字节滑动寻找 magic，且 magic..length 的 CRC16 必须匹配。
 *   都不匹配则向后滑一字节继续找。找到一个合法帧头但长度字段声明的帧
 *   超长时，丢弃这个帧头以及它之前的全部字节，继续从缓冲区头部找。
 *   buffer 尾部保留 MRPC_FRAME_HEADER_SIZE-1 字节（可能是一半帧头），
 *   其余丢弃。
 */
mrpc_parse_result mrpc_frame_feed(mrpc_frame_parser *p, const uint8_t *data, size_t len);

/*
 * 组帧：把 method_id / req_id / type / payload 打成一条完整帧。
 *
 * out 必须至少能容纳 MRPC_FRAME_HEADER_SIZE + payload_len 字节。
 * 返回写入的字节数。
 */
size_t mrpc_frame_build(uint8_t *out, size_t out_cap, uint16_t method_id, uint16_t req_id,
                        mrpc_msg_type type, const uint8_t *payload, uint16_t payload_len);

/*
 * 组帧（带编码标志）：flags 里的 MRPC_FRAME_FLAG_LAYOUT 写入 type 字节 bit7。
 * 用于区分 WIRE 线格式与 LAYOUT 内存镜像两种 payload。
 *
 * payload == NULL 且 payload_len > 0 时返回 0（拒绝组帧）：
 * 否则载荷区不会被写入，却会返回帧长，调用方会把**未初始化的栈内存**
 * 当作有效载荷发上线。
 */
size_t mrpc_frame_build_ex(uint8_t *out, size_t out_cap, uint16_t method_id, uint16_t req_id,
                           mrpc_msg_type type, uint8_t flags, const uint8_t *payload,
                           uint16_t payload_len);

/*
 * 解析帧头（不做 payload 校验）。返回 false 表示帧头不合法。
 * 调用方须确保帧头完整（>= MRPC_FRAME_HEADER_SIZE 字节）。
 */
int mrpc_frame_parse_header(const uint8_t *frame, mrpc_msg_type *type, uint16_t *method_id,
                            uint16_t *req_id, uint16_t *payload_len);

/*
 * 解析帧头并取回编码标志。flags 可为 NULL。
 */
int mrpc_frame_parse_header_ex(const uint8_t *frame, mrpc_msg_type *type, uint16_t *method_id,
                               uint16_t *req_id, uint16_t *payload_len, uint8_t *flags);

/* 取 payload 指针（帧头之后） */
const uint8_t *mrpc_frame_payload(const uint8_t *frame);

#ifdef __cplusplus
}
#endif

#endif /* MINIRPC_FRAME_H */
