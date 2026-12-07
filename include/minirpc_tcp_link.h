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
 *    （docs/并行调用异步化设计.md §8）。否则 poll 线程永远回不到「扫 job 池」
 *    那一步，已完成的异步响应会一直排队。
 *    因此这里用 select() 设一个短超时（默认 5ms）而不是阻塞 recv。
 *
 * C. 不依赖任何 OS 特有头文件
 *    只用 POSIX socket API（socket/bind/listen/accept/connect/recv/send/select）。
 *    Linux、macOS、Windows(ws2tcpip) 与 ESP-IDF 的 lwIP 都提供这套 API。
 *    Windows 需要先调用 WSAStartup —— 见 minirpc_tcp_link_wsa_init()。
 *
 * D. 自唤醒通道：等待「socket 可读」**或**「适配层有事要办」
 *    --------------------------------------------------------------
 *    异步 job 在 worker 线程里跑完，响应必须由 poll 线程发出
 *    （设计契约 决策二：worker 绝不调 send_frame）。
 *    如果 poll 线程正阻塞在「等一帧」上，就出现
 *    「job 已完成但响应发不出去」的窗口。
 *
 *    这个唤醒**由适配层自己闭环**，框架不感知：
 *      - 移植层实现 mrpc_osal_ops.post() 时，在 worker 里跑完 fn 之后，
 *        调 minirpc_tcp_link_wake() 敲一下本链路的唤醒通道；
 *      - 本链路的 recv_frame_view 同时等「socket 可读」与「唤醒通道可读」，
 *        被唤醒时返回 MRPC_ERR_TIMEOUT（等价于「本轮没数据」），
 *        框架照常往下走「扫 job 池」那一步，响应随即发出。
 *
 *    为什么框架不需要为此加钩子：
 *      框架把 worker 函数交给适配层（post），适配层在 worker 上下文里
 *      调 fn(arg)；fn 返回时 job 的 state 已经是 READY（在框架的锁内置位）。
 *      所以「有后台任务结束了」这个信号，适配层本来就天然知道，
 *      不需要框架再补一个 wake 钩子告诉它。
 *
 *    唤醒是**电平触发**的：信号字节留在通道里直到被读走，
 *    因此「信号先到、poll 后进 select」也不会丢唤醒。
 *
 *    通道实现（按平台分两种）：
 *      POSIX 且有 pipe()（Linux / macOS / WSL）→ pipe()，**可靠**，信号字节不会丢；
 *      Windows / ESP32(lwIP) / 其它             → UDP 回环 socket 对，best-effort。
 *      注意 ESP32 必须走 UDP：ESP-IDF **不提供** pipe() 实现。
 *      UDP 路径理论上可能丢一个 datagram（回环实际丢包率极低），
 *      丢了的后果**只是延迟变大**（退回「等 recv 超时再扫 job 池」），
 *      不会出错、不会丢响应。
 *      wake_r = 读端（被 select 监听）；wake_w = 写端（worker 往这里发一个字节）。
 *      创建失败时退化为「不启用唤醒」（wake_r = wake_w = -1），
 *      此时链路只靠 recv 超时返回，行为退化但不崩。
 *
 *    关键取舍：**唤醒优先于数据**。
 *      被唤醒时先返回（框架立刻去扫 job 池发响应），数据留到下一轮再取。
 *      理由：数据留在 socket 缓冲里不会丢，下一轮 poll 自然取到；
 *      反过来若先取数据，而这一帧恰好是半包，recv_frame_view 会在内部
 *      继续循环等下一段 —— 这期间唤醒信号就被「顺带」消耗掉了，
 *      job 的响应会被拖到下一个 recv 超时（500ms 级）才发出。
 *
 * 线程模型
 * --------
 * 单个 minirpc_tcp_link 实例**不是线程安全的**：它的缓冲与解析器被并发访问会出错。
 * 约定：一条 TCP 连接 = 一个链路实例 = 一个端点，由**一个线程**负责 poll。
 * 多个连接 = 多个实例 + 多个线程，或单线程轮流 poll（框架的 poll 是非阻塞的）。
 *
 * 例外：minirpc_tcp_link_wake() 是**唯一**允许跨线程调用的接口
 * （它只写唤醒通道，不碰缓冲与解析器）。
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
 * recv 超时（毫秒）。
 *
 * 决定 poll 的「空转粒度」：链路安静时，poll 线程每 5ms 醒一次扫 job 池。
 * 调小 → 响应更快、CPU 占用更高；调大 → 反之。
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
     * 自唤醒通道（适配层内部使用，框架不感知）。
     *
     * 实现按平台分两种：
     *   POSIX 且有 pipe() → pipe()（可靠，信号字节不会丢）
     *   其它（Windows / ESP32-lwIP）→ UDP 回环 socket 对（best-effort）
     *
     *   wake_r —— 读端（被 select 监听）
     *   wake_w —— 写端（worker 往这里发一个字节）
     *
     * 约定：wake_r == -1 表示本平台未启用唤醒通道，
     * 此时 recv_frame_view 退化为「只等 socket 可读」。
     */
    int wake_r;
    int wake_w;
} minirpc_tcp_link;

/* 链路 ops（send_frame / recv_frame_view / on_view_consumed）。 */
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
 * 唤醒本链路的 poll 线程。
 *
 * 这是**唯一允许跨线程调用**的链路接口：它只往唤醒通道写一个字节，
 * 不碰解析器、帧缓冲、数据 socket —— 与「一个链路实例由一个线程 poll」
 * 的线程模型约定不冲突。
 *
 * 典型用法（适配层自闭环唤醒，框架零改动）：
 *     // 移植层实现 mrpc_osal_ops.post 时：
 *     void (*fn)(void *);  // 框架给的 worker 函数
 *     void  *arg;         // 框架给的 job 指针
 *     worker_body(fn, arg);
 *     minirpc_tcp_link_wake(tl);   // ← 这里
 *
 * 调用时机：worker 跑完 fn(arg) 之后。此时 job 的 state 已经是 READY
 * （在框架的锁内置位），poll 线程被唤醒后立刻回到「扫 job 池」，
 * 响应随即发出。
 *
 * 失败（通道未启用 / socket 错误）一律忽略：唤醒只是优化，
 * 最差情况是退回「等 recv 超时再扫 job 池」，功能不受影响。
 */
void minirpc_tcp_link_wake(minirpc_tcp_link *tl);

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
