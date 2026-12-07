/*
 * minirpc - 传输层与编码协商
 *
 * 本文件固定三件事：
 *   1. 帧视图（view）接口：传输层返回指向内部缓冲的指针，取代"拷贝到调用方 buffer"，
 *      省掉接收侧的一次 memcpy（L1 原地解码的前提）。
 *   2. 编码选择规则：LAYOUT（布局直投）与 WIRE（线格式编解码）并存时，
 *      由「方法侧可行性 × 链路侧许可」合取决定，二者缺一即退回 WIRE。
 *   3. 启动握手：协商布局哈希，不一致时降级为 WIRE 而非拒服务。
 *
 * 帧头仍为 12 字节，不扩字段。LAYOUT 与 WIRE 的区分借用 type 字节的 bit7
 * （见 minirpc_frame.h 的 MRPC_FRAME_FLAG_LAYOUT），因此不增加任何帧开销。
 */

#ifndef MINIRPC_LINK_H
#define MINIRPC_LINK_H

#include <stddef.h>
#include <stdint.h>

#include "minirpc_frame.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------ 帧视图 */

/*
 * 一帧的只读视图。指针指向链路内部缓冲（共享内存槽位 / 串口解析缓冲），
 * 不是调用方拥有的副本。
 *
 * 有效期（硬约束）：
 *   - 视图仅在本次 dispatch 内有效；框架在 dispatch 返回前归还槽位。
 *   - 调用方不得把指针存到别处、不得跨 dispatch 使用、不得交给其他任务。
 *   - 需要跨任务/延迟使用时，调用方自行拷贝。
 */
typedef struct {
    const uint8_t *frame;       /* 整帧起点（帧头），可能为 NULL */
    uint16_t frame_len;         /* 整帧字节数 = 12 + payload_len */
    const uint8_t *payload;     /* payload 起点 */
    uint16_t payload_len;       /* payload 字节数 */
} mrpc_frame_view;

/* ------------------------------------------------------------ 链路 */

/*
 * 传输层是"收发整帧"的抽象，不暴露字节流。
 *
 * 串口实现：内部自己做帧同步 + CRC，把完整帧交给上层
 * 共享内存实现：内部只管槽位所有权 + seq，把完整帧交给上层
 *
 * 具体链路实现应把 mrpc_link 作为第一个成员嵌入自己的结构体，
 * 并通过 user 指针回指自己的上下文。
 */
typedef struct mrpc_link mrpc_link;

struct mrpc_link {
    void *user; /* 链路实现的私有上下文 */
};

typedef struct mrpc_link_ops {
    /* 发送一整帧（含 12 字节帧头）。返回 MRPC_OK 或错误码 */
    int (*send_frame)(mrpc_link *link, const uint8_t *frame, uint16_t len);

    /*
     * 取一整帧，返回指向链路内部缓冲的视图。
     * 返回：MRPC_OK 且 out->frame_len > 0 表示取到帧；
     *       MRPC_ERR_TIMEOUT 表示超时（无数据）；
     *       其他为错误。
     *
     * **异步模式下的必要条件**（见 docs/异步job池设计契约v1.md §8）：
     * 本函数必须**有界返回** —— 无数据时返回 MRPC_ERR_TIMEOUT，
     * 不得无限阻塞。否则 poll 线程永远回不到「扫描在途表」那一步，
     * 已在后台完成的异步响应会一直排队，直到下一帧到来才被发出。
     *
     * 这不是新增约束：MRPC_ERR_TIMEOUT 早已在契约里，只是异步化把它
     * 从「可选」变成「异步模式下的必要条件」。
     */
    int (*recv_frame_view)(mrpc_link *link, mrpc_frame_view *out);

    /*
     * 可选钩子：框架用完视图后回调，链路据此归还资源
     * （共享内存链路在此释放槽位所有权）。
     * 为 NULL 表示链路无需回收。
     */
    void (*on_view_consumed)(mrpc_link *link);

    /*
     * 可选钩子：把链路**内部缓冲**里的待发数据推出去。
     *
     * 存在的理由：字节流传输（TCP）一次 send() 可能只写出去一部分，
     * 剩下的字节必须留在链路里，等下一轮再推。
     * send_frame 返回 MRPC_OK 只代表「帧已被链路接收」，
     * 不代表「字节已经离开网卡」—— 由本钩子负责把剩下的推出去。
     *
     * 为 NULL 表示链路没有内部缓冲（共享内存 / 管道这类整帧搬运的实现）。
     *
     * 线程约束：调用方（框架的端点发送队列）保证同一时刻只有一个写者，
     * 因此本钩子不需要自己加锁。
     */
    int (*flush_tx)(mrpc_link *link);
} mrpc_link_ops;

/* ------------------------------------------------------------ 编码模式 */

typedef enum {
    MRPC_CODEC_WIRE = 0,  /* 线格式编解码（跨架构安全，永远可用） */
    MRPC_CODEC_LAYOUT = 1 /* 布局直投：payload 就是结构体内存镜像 */
} mrpc_codec;

/* ------------------------------------------------------------ 能力位与协商 */

/* 对端能力位 */
#define MRPC_CAP_LAYOUT 0x01u /* 支持 LAYOUT 直投 */

/*
 * 握手帧 payload（固定 6 字节，小端）：
 *   [0] 协议版本
 *   [1] 能力位（MRPC_CAP_*）
 *   [2..5] 布局哈希（32 位）
 */
#define MRPC_HANDSHAKE_PAYLOAD_SIZE 6u

/*
 * 协商状态。挂在端点上（链路级属性：布局一致性是链路的性质，不是方法的性质）。
 */
typedef struct mrpc_negotiation {
    uint8_t negotiated;        /* 1 = 已收到对端握手 */
    uint8_t peer_caps;         /* 对端能力位 */
    uint32_t peer_layout_hash; /* 对端布局哈希 */
    uint8_t layout_ok;         /* 1 = 布局一致，LAYOUT 可用 */
    uint32_t local_layout_hash; /* 本端布局哈希（生成器给出） */
    uint8_t hello_sent;        /* 1 = 本端已发出过握手 */
    uint8_t hello_acked;       /* 1 = 已回应过对端握手 */

    /*
     * 可选的帧发送旁路（异步开启时由框架注入）。
     *
     * 握手回复由 poll 线程发，异步响应由 worker 发 —— 两者若同时往同一个
     * socket 写就会字节交织。把握手也纳入端点的发送通道即可根治。
     *
     * 回调收到 neg 指针：neg 嵌在 mrpc_endpoint 里，移植方可用 container_of
     * 反查端点。为 NULL 时退回 ops->send_frame（同步框架的默认行为）。
     */
    int (*tx_send)(struct mrpc_negotiation *neg, const uint8_t *frame, uint16_t len);
} mrpc_negotiation;

/*
 * 端点初始化协商状态。
 *
 * local_layout_hash 传本端布局哈希。**传 0 不会替换成生成器默认值**，
 * 核心层不依赖生成代码，0 就是 0 → 与对端哈希必然不一致 → layout_ok=0 → 只走 WIRE。
 * 要启用 LAYOUT 请显式传 MRPC_LAYOUT_HASH（见 bench/esp32-c5/gen/mrpc_service.h）。
 */
void mrpc_negotiation_init(mrpc_negotiation *neg, uint32_t local_layout_hash);

/*
 * 发送一次握手（HELLO）。对称握手：双方都主动发一次，收到对方即完成协商。
 * 幂等：已发过则直接返回 MRPC_OK。
 */
int mrpc_negotiation_send_hello(mrpc_link *link, const mrpc_link_ops *ops,
                                mrpc_negotiation *neg);

/*
 * 处理收到的一帧握手。更新对端信息；尚未回应过则回一个 HELLO。
 * 返回 MRPC_OK 表示已处理。
 */
int mrpc_negotiation_on_hello(mrpc_link *link, const mrpc_link_ops *ops,
                              mrpc_negotiation *neg, const uint8_t *payload, uint16_t len);

/* ------------------------------------------------------------ 编码选择 */

/*
 * 综合选择本次传输用哪种编码：
 *   LAYOUT ⟺ 方法可直投 ∧ 链路已协商 ∧ 对端支持 LAYOUT ∧ 布局哈希一致
 * 任一条件不成立即退回 WIRE（WIRE 永远可用，因此永不失败）。
 */
mrpc_codec mrpc_codec_select(const mrpc_negotiation *neg, int method_layout_capable);

/* 便捷宏：取 codec 对应的帧标志 */
#define MRPC_CODEC_FLAG(c) ((c) == MRPC_CODEC_LAYOUT ? MRPC_FRAME_FLAG_LAYOUT : 0u)

#ifdef __cplusplus
}
#endif

#endif /* MINIRPC_LINK_H */
