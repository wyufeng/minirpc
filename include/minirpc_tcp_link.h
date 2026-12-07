/*
 * minirpc - TCP 链路实现（框架侧的可选传输层）
 *
 * 为什么要有这一层
 * ----------------
 * minirpc 原本只有两种传输：共享内存槽位（bench/esp32-c5 的 shm_link）与
 * 内存管道（测试用）。两者都不是**字节流**：它们天然以「整帧」为单位搬运。
 *
 * TCP 是字节流：一次 recv 可能只拿到半个帧头，也可能一次拿到三帧。
 * 于是 TCP 链路必须自己承担两件事，而这两件事都**不能**塞进框架核心：
 *
 *   1. 粘包/半包处理 —— 用框架已有的 mrpc_frame_parser 做增量组帧。
 *      解析器语义（重同步、溢出裁剪）与 Python 侧逐字节对齐，
 *      不重新实现一套，避免两侧分叉。
 *   2. 「一帧一次」的取帧语义 —— mrpc_link_ops 要求 recv_frame_view()
 *      一次返回**一整帧**的视图，框架才能 dispatch。
 *
 * 关键设计决策
 * ------------
 * A. 视图的生命周期由链路自己兜住
 *    mrpc_frame_feed() 的契约是「已交付的帧在下一次 feed() 之前必须被取走」，
 *    而 TCP 链路要在一个缓冲里连续取多帧。做法是：解析器放在链路内部，
 *    取出的帧**立刻 memcpy 到链路自有的帧缓冲**，视图指向它。
 *    这样视图在框架 dispatch 期间稳定，不受后续 recv 影响。
 *    代价是一次 memcpy —— 对 TCP 来说这个代价远小于省掉它的复杂度。
 *
 * B. recv_frame_view 必须**有界返回**
 *    框架的异步路径要求 recv 无数据时返回 MRPC_ERR_TIMEOUT 而不是无限阻塞
 *    （docs/异步job池设计契约v1.md §8）。否则 poll 线程永远回不到
 *    「扫在途表」那一步，已超时的请求就永远收不到错误帧。
 *    因此这里用 select() 设一个短超时（默认 5ms）而不是阻塞 recv。
 *
 * C. 不依赖任何 OS 特有头文件
 *    只用 POSIX socket API（socket/bind/listen/accept/connect/recv/send/select）。
 *    Linux、macOS、Windows(ws2tcpip) 与 ESP-IDF 的 lwIP 都提供这套 API。
 *    Windows 需要先调用 WSAStartup —— 见 minirpc_tcp_link_wsa_init()。
 *
 * D. **没有唤醒通道**（2026-12-07 重构）
 *    ------------------------------------------------------------------
 *    旧实现在每条连接上额外开一对 UDP 回环 socket，专门用来「叫醒 poll 线程」
 *    （worker 跑完 → 敲一下 → poll 线程立刻去发响应）。
 *    这套东西有两个问题：
 *      1. 每条连接占 3 个 socket（数据 + UDP 读 + UDP 写），连接数一多就吃不消；
 *      2. ESP32 内部任务之间的唤醒**不该走网络栈** —— 自造一个 UDP 协议
 *         只为了让两个 FreeRTOS 任务说句话，既绕又不可靠（datagram 会丢）。
 *
 *    新方案：**响应由 worker 自己写出去**（MQ+Lock 路线）。
 *      - worker 判权成功后，把响应帧放进端点的发送队列，
 *        由拿到「发送权」的一方在**端点锁之外**直接写 socket；
 *      - 于是「worker 干完了但没人来取」这个窗口根本不存在，
 *        也就**不需要唤醒通道**了；
 *      - poll 线程只负责：收帧分发、判超时、推链路内部没写完的字节。
 *        它的 5ms 轮询只影响「超时判定的粒度」，不影响响应延迟。
 *
 *    结论：一条连接 = **一个 socket**。
 *
 * E. 发送是**非阻塞**的，且带链路内发送缓冲
 *    ------------------------------------------------------------------
 *    TCP 是字节流：一次 send() 可能只写出去一部分。
 *    旧实现的做法是「没写完就 select 等 1ms 再试」—— 那是**阻塞式写**。
 *    在全局 worker 池架构下这是致命的：
 *      - 对端不读 → socket 缓冲满 → worker 持着端点锁死等
 *        → poll 线程扫不到该端点的在途表 → 超时检测失效
 *        → 4 个 worker 全被占死 → **全局队列停摆**。
 *      旧架构下这只卡死一个端点（每端点独立池），全局池下它是全系统级故障。
 *
 *    新做法：
 *      - send() 只写一次，写不完的字节**留在链路自己的 txbuf 里**；
 *      - 帧只要被链路接收就返回 MRPC_OK（「已接收」而不是「已离开网卡」）；
 *      - 剩下的字节由 flush_tx() 在后续轮次推出去；
 *      - txbuf 满 = 对端根本不在读 → 返回 MRPC_ERR_NO_SPACE，
 *        由框架的上层决定丢弃还是重试，**绝不阻塞 worker**。
 *
 * 线程模型
 * --------
 * 单个 minirpc_tcp_link 实例的**缓冲与解析器**不是线程安全的：
 * 约定一条 TCP 连接 = 一个链路实例 = 一个端点，
 * 由**一个线程**负责 poll（收发方向）。
 *
 * 唯一的例外是发送：异步路径下 worker 也会往同一个 socket 写。
 * 框架用「端点发送队列 + 发送权标志」保证同一时刻只有一个写者
 * （见 docs/异步job池设计契约v1.md §5.3），因此链路侧不需要自己加锁。
 */

#ifndef MINIRPC_TCP_LINK_H
#define MINIRPC_TCP_LINK_H

#include <stddef.h>
#include <stdint.h>

#include "minirpc_frame.h"
#include "minirpc_link.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 单帧缓冲容量。
 *
 * 与 MRPC_MAX_FRAME_SIZE 同义：TCP 链路取出的帧不得超过单帧上限。
 * 超出上限的帧（payload_len 字段撒谎）由解析器按「超长」分支丢弃并重新同步。
 */
#ifndef MRPC_TCP_FRAME_BUF_SIZE
#define MRPC_TCP_FRAME_BUF_SIZE MRPC_MAX_FRAME_SIZE
#endif

/*
 * 链路内部发送缓冲的容量（字节）。
 *
 * 装的是「还没写出去的那部分字节」。至少要能装下一整帧
 * （MRPC_MAX_FRAME_SIZE = 256），否则任何一帧都发不出去。
 * 取 512 是为了能同时缓存两帧（一个响应 + 一个客户端请求）。
 */
#ifndef MRPC_TCP_TX_BUF_SIZE
#define MRPC_TCP_TX_BUF_SIZE 512u
#endif

/*
 * recv 超时（毫秒）。
 *
 * 决定 poll 的「空转粒度」：链路安静时，poll 线程每 5ms 醒一次扫在途表。
 * 调小 → 超时判定更准、CPU 占用更高；调大 → 反之。
 *
 * 注意：**不影响响应延迟** —— 响应是 worker 自己写出去的。
 */
#ifndef MRPC_TCP_RECV_TIMEOUT_MS
#define MRPC_TCP_RECV_TIMEOUT_MS 5
#endif

/* 链路内部状态。把它作为结构体的第一个成员（embed）使用。 */
typedef struct {
    mrpc_link link;         /* 必须放在最前：框架只持有 mrpc_link* */
    int fd;                 /* socket 句柄 */
    mrpc_frame_parser parser; /* 增量组帧器 */
    uint8_t frame_buf[MRPC_TCP_FRAME_BUF_SIZE]; /* 取出的帧的稳定副本 */
    uint16_t frame_len;
    uint32_t recv_timeout_ms;

    /*
     * 链路内部发送缓冲（非阻塞发送的落点）。
     *
     * txbuf[tx_off .. tx_len) 是还没写出去的字节。
     * tx_off == tx_len 表示缓冲是空的。
     */
    uint8_t txbuf[MRPC_TCP_TX_BUF_SIZE];
    uint16_t tx_len;
    uint16_t tx_off;
} minirpc_tcp_link;

/* 链路 ops（send_frame / recv_frame_view / on_view_consumed / flush_tx）。 */
const mrpc_link_ops *minirpc_tcp_link_ops(void);

/*
 * 初始化一个已连接的链路实例。
 *
 * fd  的所有权转移给本函数：minirpc_tcp_link_close() 会 close 它。
 */
void minirpc_tcp_link_init(minirpc_tcp_link *tl, int fd);

/* 关闭并释放（幂等：重复调用安全）。 */
void minirpc_tcp_link_close(minirpc_tcp_link *tl);

/*
 * 把链路内部发送缓冲里的待发字节推出去。
 *
 * 框架每轮 poll 调一次（通过 mrpc_link_ops.flush_tx）。
 * 返回 MRPC_OK 表示「当前没有积压」或「已全部推完」。
 */
int minirpc_tcp_link_flush_tx(minirpc_tcp_link *tl);

/*
 * Windows 专用：初始化 Winsock。
 *
 * 非 Windows 平台是空函数（POSIX 不需要）。
 * 返回 MRPC_OK 或错误码。
 */
int minirpc_tcp_link_wsa_init(void);

/*
 * 服务端：创建监听 socket。
 *
 * port 传 0 表示由系统分配端口（测试用；实际端口可再getsockname 查询）。
 * 返回 socket 句柄（>=0）或 -1。
 */
int minirpc_tcp_listen(uint16_t port, int backlog);

/*
 * 服务端：接受一个连接，初始化为链路实例。
 *
 * 返回 MRPC_OK；出错返回错误码（tl 未被初始化，调用方不应使用）。
 */
int minirpc_tcp_accept(int listen_fd, minirpc_tcp_link *tl);

/*
 * 客户端：连接 host:port，初始化为链路实例。
 *
 * 返回 MRPC_OK 或错误码。
 */
int minirpc_tcp_connect(const char *host, uint16_t port, minirpc_tcp_link *tl);

/*
 * 查询本地实际端口（用于 port=0 的场景）。
 *
 * 成功返回端口，出错返回 0。
 */
uint16_t minirpc_tcp_local_port(int fd);

#ifdef __cplusplus
}
#endif

#endif /* MINIRPC_TCP_LINK_H */
