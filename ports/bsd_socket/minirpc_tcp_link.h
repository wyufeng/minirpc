/*
 * minirpc - TCP 链路实现（BSD socket 移植层）
 *
 * 为什么这一层在 ports/ 下
 * ----------------------
 * minirpc 原本只有两种传输：共享内存槽位（bench/esp32-c5 的 shm_link）与
 * 内存管道（测试用）。两者都不是**字节流**：它们天然以「整帧」为单位搬运。
 *
 * TCP 是字节流：一次 recv 可能只拿到半个帧头，也可能一次拿到三帧。
 * 于是 TCP 链路必须自己承担两件事，而这两件事都**不能**塞进框架核心：
 *
 *   1. 粘包/半包处理 —— 用框架已有的 mrpc_frame_parser 做增量组帧。
 *      解析器语义（重同步、溢出裁剪）与 Python 侧逐字节对齐，
 *      不重新实现一套，避免两侧分叉。
 *   2. 「一帧一次」的取帧语义 —— 移植层应用收到完整帧后
 *      调 mrpc_endpoint_on_frame() 交给框架分发。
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
 * B. **框架不再拥有收帧入口**
 *    收帧是**移植层的事**：框架的 mrpc_link_ops vtable 现在只有
 *    「发送器 + 视图归还钩子 + 发送缓冲推送」三项（见 minirpc_link.h）。
 *    取帧由本移植层提供 minirpc_tcp_link_recv()，应用拿到完整帧后
 *    调 mrpc_endpoint_on_frame()。
 *
 *    这条边界让「框架必须无阻塞」这条约束彻底消失：
 *    移植层可以按自己的节奏收帧（阻塞收 / 带超时收 / 事件驱动），
 *    框架不参与，也就不需要「无数据时有界返回」这种扭曲的契约。
 *
 * C. 超时由移植层自己选
 *    minirpc_tcp_link_recv() 的 timeout_ms 是**应用传进来的**：
 *      - 0（传 MRPC_TCP_RECV_BLOCK）= 一直阻塞到有数据；
 *      - >0 = 最多等这么久，没数据返回 MRPC_ERR_TIMEOUT。
 *    超时粒度是**应用层的节奏选择**，不是框架强加的。
 *
 * D. 不依赖任何 OS 特有头文件
 *    只用 POSIX socket API（socket/bind/listen/accept/connect/recv/send/select）。
 *    Linux、macOS、Windows(ws2tcpip) 与 ESP-IDF 的 lwIP 都提供这套 API。
 *    Windows 需要先调用 WSAStartup —— 见 minirpc_tcp_link_wsa_init()。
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
 * 由**一个线程**负责收帧与分发。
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
 * minirpc_tcp_link_recv() 的「一直阻塞」取值。
 *
 * 传它表示「等到有帧为止」，不设应用层超时。
 */
#define MRPC_TCP_RECV_BLOCK 0xFFFFFFFFu

/* 链路内部状态。把它作为结构体的第一个成员（embed）使用。 */
typedef struct {
    mrpc_link link;         /* 必须放在最前：框架只持有 mrpc_link* */
    int fd;                 /* socket 句柄 */
    mrpc_frame_parser parser; /* 增量组帧器 */
    uint8_t frame_buf[MRPC_TCP_FRAME_BUF_SIZE]; /* 取出的帧的稳定副本 */
    uint16_t frame_len;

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

/* 链路 ops（send_frame / on_view_consumed / flush_tx）。 */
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
 * 取一整帧（移植层应用调用）。
 *
 * timeout_ms：
 *   MRPC_TCP_RECV_BLOCK —— 一直阻塞，直到取到一帧或链路出错；
 *   >0                —— 最多等这么久；超时返回 MRPC_ERR_TIMEOUT。
 *
 * 返回：
 *   MRPC_OK          —— 取到一帧，out 指向链路自有的稳定缓冲
 *                       （视图在下次调用本函数之前有效）；
 *   MRPC_ERR_TIMEOUT —— 超时，没有数据（链路口未被关闭）；
 *   MRPC_ERR_DISPATCH—— 对端关闭或 socket 出错（连接应当收尾）。
 *
 * 拿到帧之后由应用调 mrpc_endpoint_on_frame() 交给框架分发。
 * 本函数**不碰框架**：它只负责把字节流拼成一帧。
 */
int minirpc_tcp_link_recv(minirpc_tcp_link *tl, mrpc_frame_view *out, uint32_t timeout_ms);

/*
 * 把链路内部发送缓冲里的待发字节推出去。
 *
 * 框架每轮 tick 调一次（通过 mrpc_link_ops.flush_tx）。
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
