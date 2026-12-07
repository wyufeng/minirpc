/*
 * minirpc - TCP 链路实现
 *
 * 见 include/minirpc_tcp_link.h 的设计说明。
 *
 * 三条硬约束（改动时不要碰）：
 *   1. recv_frame_view 必须**有界返回**：无数据时返回 MRPC_ERR_TIMEOUT，
 *      不得无限阻塞（异步路径的必要条件，见设计契约 §8）。
 *   2. 返回的视图必须指向链路自有的稳定缓冲（frame_buf），
 *      不能指向解析器内部 —— 解析器的已交付区会被下一次 feed 丢弃。
 *   3. 不得把 socket 的 EAGAIN/EWOULDBLOCK 当成错误帧处理：
 *      「暂时没数据」与「链路坏了」是两回事。
 */

#include "minirpc_tcp_link.h"
#include "minirpc_err.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#if defined(_WIN32) || defined(_WIN64)
#include <winsock2.h>
#include <ws2tcpip.h>
typedef int socklen_t;
#define MRPC_TCP_CLOSE(fd) closesocket(fd)
#define MRPC_TCP_EWOULDBLOCK WSAEWOULDBLOCK
#define MRPC_TCP_EINTR WSAEINTR
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#define MRPC_TCP_CLOSE(fd) close(fd)
#define MRPC_TCP_EWOULDBLOCK EWOULDBLOCK
#define MRPC_TCP_EINTR EINTR
#endif

/* ------------------------------------------------------------ socket 基础 */

int minirpc_tcp_link_wsa_init(void)
{
#if defined(_WIN32) || defined(_WIN64)
    static int done = 0;
    if (done) {
        return MRPC_OK;
    }
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return MRPC_ERR_DISPATCH;
    }
    done = 1;
#endif
    return MRPC_OK;
}

/* 把 socket 设为非阻塞 */
static int set_nonblocking(int fd)
{
#if defined(_WIN32) || defined(_WIN64)
    u_long mode = 1;
    if (ioctlsocket(fd, FIONBIO, &mode) != 0) {
        return MRPC_ERR_DISPATCH;
    }
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return MRPC_ERR_DISPATCH;
    }
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return MRPC_ERR_DISPATCH;
    }
#endif
    return MRPC_OK;
}

uint16_t minirpc_tcp_local_port(int fd)
{
    struct sockaddr_in sa;
    socklen_t len = sizeof(sa);
    if (getsockname(fd, (struct sockaddr *)&sa, &len) != 0) {
        return 0;
    }
    return ntohs(sa.sin_port);
}

int minirpc_tcp_listen(uint16_t port, int backlog)
{
    int fd;
    int opt = 1;
    struct sockaddr_in sa;

    if (minirpc_tcp_link_wsa_init() != MRPC_OK) {
        return -1;
    }

    fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }

    /* 允许快速重绑（测试反复起停服务端时需要） */
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&opt, (socklen_t)sizeof(opt));

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    sa.sin_port = htons(port);

    if (bind(fd, (struct sockaddr *)&sa, (socklen_t)sizeof(sa)) != 0) {
        MRPC_TCP_CLOSE(fd);
        return -1;
    }
    if (listen(fd, backlog > 0 ? backlog : 4) != 0) {
        MRPC_TCP_CLOSE(fd);
        return -1;
    }
    return fd;
}

int minirpc_tcp_accept(int listen_fd, minirpc_tcp_link *tl)
{
    int fd;
    struct sockaddr_in sa;
    socklen_t len = sizeof(sa);

    if (tl == NULL) {
        return MRPC_ERR_DISPATCH;
    }

    fd = (int)accept(listen_fd, (struct sockaddr *)&sa, &len);
    if (fd < 0) {
        return MRPC_ERR_DISPATCH;
    }
    if (set_nonblocking(fd) != MRPC_OK) {
        MRPC_TCP_CLOSE(fd);
        return MRPC_ERR_DISPATCH;
    }
    minirpc_tcp_link_init(tl, fd);
    return MRPC_OK;
}

int minirpc_tcp_connect(const char *host, uint16_t port, minirpc_tcp_link *tl)
{
    int fd;
    struct sockaddr_in sa;
    int rc;

    if (host == NULL || tl == NULL) {
        return MRPC_ERR_DISPATCH;
    }
    if (minirpc_tcp_link_wsa_init() != MRPC_OK) {
        return MRPC_ERR_DISPATCH;
    }

    fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return MRPC_ERR_DISPATCH;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
        MRPC_TCP_CLOSE(fd);
        return MRPC_ERR_DISPATCH;
    }

    /* 连接阶段用阻塞 socket：连上再切非阻塞，避免 connect 立即返回 EINPROGRESS */
    if (connect(fd, (struct sockaddr *)&sa, (socklen_t)sizeof(sa)) != 0) {
        MRPC_TCP_CLOSE(fd);
        return MRPC_ERR_DISPATCH;
    }

    rc = set_nonblocking(fd);
    if (rc != MRPC_OK) {
        MRPC_TCP_CLOSE(fd);
        return rc;
    }

    minirpc_tcp_link_init(tl, fd);
    return MRPC_OK;
}

/* ------------------------------------------------------------ 链路 ops */

static int tcp_send_frame(mrpc_link *link, const uint8_t *frame, uint16_t len)
{
    minirpc_tcp_link *tl = (minirpc_tcp_link *)link->user;
    uint16_t sent = 0;

    if (tl == NULL || frame == NULL) {
        return MRPC_ERR_DISPATCH;
    }
#ifdef MRPC_TCP_DEBUG
    {
        char hex[128];
        uint16_t n = (len < 16u) ? len : 16u;
        for (uint16_t i = 0; i < n; ++i) {
            (void)snprintf(hex + i * 2, 3, "%02x", frame[i]);
        }
        hex[n * 2] = 0;
        printf("[tcp] SEND fd=%d len=%u : %s\n", tl->fd, (unsigned)len, hex);
        fflush(stdout);
    }
#endif

    while (sent < len) {
        int n = (int)send(tl->fd, (const char *)(frame + sent), (size_t)(len - sent), 0);
        if (n > 0) {
            sent = (uint16_t)(sent + n);
            continue;
        }
        if (n < 0) {
#if defined(_WIN32) || defined(_WIN64)
            int e = WSAGetLastError();
            if (e == WSAEWOULDBLOCK) {
                /* 发送缓冲满：等可写 */
                fd_set wfds;
                struct timeval tv;
                FD_ZERO(&wfds);
                FD_SET(tl->fd, &wfds);
                tv.tv_sec = 0;
                tv.tv_usec = 1000;
                (void)select(0, NULL, &wfds, NULL, &tv);
                continue;
            }
#else
            int e = errno;
            if (e == EWOULDBLOCK || e == EAGAIN) {
                fd_set wfds;
                struct timeval tv;
                FD_ZERO(&wfds);
                FD_SET(tl->fd, &wfds);
                tv.tv_sec = 0;
                tv.tv_usec = 1000;
                (void)select(tl->fd + 1, NULL, &wfds, NULL, &tv);
                continue;
            }
            if (e == EINTR) {
                continue;
            }
#endif
        }
        return MRPC_ERR_DISPATCH;
    }
    return MRPC_OK;
}

/* ------------------------------------------------------------ 自唤醒通道 */

/*
 * 唤醒通道：一个「单向字节通道」，worker 往里写，poll 线程从里读。
 *
 * 按平台分两种实现：
 *   POSIX（Linux / macOS / WSL）→ pipe()，**可靠**，信号字节不会丢；
 *   Windows / ESP32(lwIP) / 其它 → UDP 回环 socket 对，best-effort。
 *
 *   为什么 ESP32 不用 pipe()：ESP-IDF **不提供** pipe() 实现
 *   （无 unistd.h 的 pipe 声明，esp_libc / lwip / vfs 里都没有）。
 *   链接期才暴露这个问题，所以 ESP32 必须走 UDP 回环。
 *
 *   UDP 那条路径在理论上可能丢一个 datagram（回环实际丢包率极低，
 *   接收缓冲 200KB 级而我们每次只发 1 字节）。丢了的唯一后果是
 *   「这一次唤醒没生效」→ 退回等 recv 超时再扫 job 池，**延迟变大但不出错**。
 *
 *   平台判据：
 *     _WIN32/_WIN64 → Winsock
 *     __unix__      → POSIX 且有 pipe()
 *     其它          → lwIP 等裸机网络栈（UDP 回环）
 *   注意：不能只看「不是 Windows 就是 POSIX」—— ESP32 走的是 lwIP 的
 *   POSIX 风格 socket API，但没有 pipe()。
 *
 * 结构：
 *   wake_r —— 读端（被 select 监听）
 *   wake_w —— 写端（worker 往这里写一个字节）
 *
 * 语义：**电平触发**。信号字节留在通道里直到被读走，
 * 所以「信号先到、poll 后进 select」也不会丢唤醒 ——
 * 这正是「先唤醒、后扫描」能成立的前提。
 *
 * 两端都设成非阻塞：排空信号时不能阻塞（poll 线程持有链路）。
 */
#if defined(_WIN32) || defined(_WIN64)
#define MRPC_TCP_WAKE_UDP 1
#elif defined(__unix__)
#define MRPC_TCP_WAKE_UDP 0
#else
/* ESP32 / lwIP / 其它裸机网络栈 */
#define MRPC_TCP_WAKE_UDP 1
#endif

#if MRPC_TCP_WAKE_UDP

/* UDP 回环 socket 对（Windows / lwIP / 其它） */
static int wake_channel_create(int *out_r, int *out_w)
{
    int r;
    int w;
    struct sockaddr_in sa;
    socklen_t len = sizeof(sa);

    r = (int)socket(AF_INET, SOCK_DGRAM, 0);
    if (r < 0) {
        return -1;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    if (bind(r, (struct sockaddr *)&sa, (socklen_t)sizeof(sa)) != 0) {
        MRPC_TCP_CLOSE(r);
        return -1;
    }
    /* 取回内核分配的端口，写端要连到它 */
    if (getsockname(r, (struct sockaddr *)&sa, &len) != 0) {
        MRPC_TCP_CLOSE(r);
        return -1;
    }

    w = (int)socket(AF_INET, SOCK_DGRAM, 0);
    if (w < 0) {
        MRPC_TCP_CLOSE(r);
        return -1;
    }
    if (connect(w, (struct sockaddr *)&sa, (socklen_t)sizeof(sa)) != 0) {
        MRPC_TCP_CLOSE(r);
        MRPC_TCP_CLOSE(w);
        return -1;
    }

    (void)set_nonblocking(r);
    (void)set_nonblocking(w);

    *out_r = r;
    *out_w = w;
    return 0;
}

static void wake_channel_destroy(int *r, int *w)
{
    if (*r >= 0) {
        MRPC_TCP_CLOSE(*r);
        *r = -1;
    }
    if (*w >= 0) {
        MRPC_TCP_CLOSE(*w);
        *w = -1;
    }
}

/*
 * 排空读端里的信号字节（读到 EWOULDBLOCK 为止）。
 *
 * 返回 1 = 期间读到过字节（说明有 pending 唤醒）；0 = 通道是空的。
 *
 * **唤醒字节本身就是唤醒信号的载体**，不需要额外的标志位：
 * 字节留在接收缓冲里直到被读走 —— 这就是「电平触发」，
 * 「信号先到、poll 后进 select」也不会丢。
 */
static int wake_channel_drain(int r)
{
    uint8_t buf[64];
    int got = 0;

    for (;;) {
        int n = (int)recv(r, (char *)buf, sizeof(buf), 0);
        if (n <= 0) {
            break;
        }
        got = 1;
    }
    return got;
}

static void wake_channel_signal(int w)
{
    uint8_t b = 1u;
    (void)send(w, (const char *)&b, 1, 0);
}

#else /* POSIX 且有 pipe() */

/* POSIX：pipe()，可靠不丢 */
static int wake_channel_create(int *out_r, int *out_w)
{
    int fds[2];

    if (pipe(fds) != 0) {
        return -1;
    }
    (void)set_nonblocking(fds[0]);
    (void)set_nonblocking(fds[1]);
    *out_r = fds[0];
    *out_w = fds[1];
    return 0;
}

static void wake_channel_destroy(int *r, int *w)
{
    if (*r >= 0) {
        MRPC_TCP_CLOSE(*r);
        *r = -1;
    }
    if (*w >= 0) {
        MRPC_TCP_CLOSE(*w);
        *w = -1;
    }
}

/* 排空读端里的信号字节（读到 EAGAIN 为止）。返回 1 = 有 pending 唤醒。 */
static int wake_channel_drain(int r)
{
    uint8_t buf[64];
    int got = 0;

    for (;;) {
        ssize_t n = read(r, buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
        got = 1;
    }
    return got;
}

static void wake_channel_signal(int w)
{
    uint8_t b = 1u;
    ssize_t n = write(w, &b, 1);
    (void)n;
}

#endif /* 平台 */

/*
 * 唤醒本链路的 poll 线程。
 *
 * **唯一允许跨线程调用的链路接口**：只往唤醒通道写一个字节，
 * 不碰解析器、帧缓冲、socket —— 与「一个链路实例由一个线程 poll」的约定不冲突。
 *
 * 调用方：移植层的 mrpc_osal_ops.post 实现，在 worker 上下文里跑完
 * 框架给的 fn(arg) 之后调用（此时 job 的 state 已经是 READY）。
 *
 * 失败（通道未启用 / socket 错误）一律忽略：唤醒只是优化，
 * 最差情况是退回「等 recv 超时再扫 job 池」，功能不受影响。
 */
void minirpc_tcp_link_wake(minirpc_tcp_link *tl)
{
    if (tl == NULL || tl->wake_w < 0) {
        return;
    }
    wake_channel_signal(tl->wake_w);
}

/*
 * 等「数据 socket 可读」**或**「被唤醒」。
 *
 * 返回：1 = 数据可读；2 = 被唤醒；0 = 超时；-1 = 出错。
 *
 * **唤醒优先于数据**：被唤醒时先返回（框架会立刻去扫 job 池发响应），
 * 数据留到下一轮再取。理由：
 *   - 响应延迟是异步路径的核心指标，唤醒信号不能被数据处理拖慢；
 *   - 数据留在 socket 缓冲里不会丢，下一轮 poll 自然取到；
 *   - 反过来若先取数据，而这一帧恰好是半包，recv_frame_view 会在内部
 *     继续循环等下一段 —— 这期间唤醒信号就被「顺带」消耗掉了，
 *     job 的响应会被拖到下一个 recv 超时才发出（500ms 级）。
 */
static int wait_readable2(int fd, int wake_fd, uint32_t timeout_ms)
{
    fd_set rfds;
    struct timeval tv;
    int rc;
    int maxfd = fd;

    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    if (wake_fd >= 0) {
        FD_SET(wake_fd, &rfds);
        if (wake_fd > maxfd) {
            maxfd = wake_fd;
        }
    }

    tv.tv_sec = (long)(timeout_ms / 1000u);
    tv.tv_usec = (long)((timeout_ms % 1000u) * 1000u);

#if defined(_WIN32) || defined(_WIN64)
    rc = select(0, &rfds, NULL, NULL, &tv);
#else
    rc = select(maxfd + 1, &rfds, NULL, NULL, &tv);
#endif
    if (rc < 0) {
        return -1;
    }
    if (rc == 0) {
        return 0;
    }
    if (wake_fd >= 0 && FD_ISSET(wake_fd, &rfds)) {
        (void)wake_channel_drain(wake_fd);
        return 2;
    }
    if (FD_ISSET(fd, &rfds)) {
        return 1;
    }
    return 0;
}

/*
 * 把解析器已交付的帧取走，拷进链路自有的 frame_buf。
 *
 * 存在的原因有两个，缺一不可：
 *   1. 解析器的契约是「下一次 feed 会丢弃已交付区」——
 *      所以交付之后必须**立刻**取走，隔一次 feed 就没了。
 *   2. 视图必须指向稳定缓冲：解析器内部缓冲会被后续 feed 覆盖，
 *      直接返回它的指针会把上一帧改成下一帧的内容。
 */
static int tcp_take_delivered(minirpc_tcp_link *tl, mrpc_frame_view *out)
{
    tl->frame_len = (uint16_t)tl->parser.delivered_len;
    if (tl->frame_len == 0u) {
        return MRPC_ERR_TIMEOUT;
    }
    memcpy(tl->frame_buf, tl->parser.buf, tl->frame_len);
#ifdef MRPC_TCP_DEBUG
    {
        char hex[128];
        uint16_t n = (tl->frame_len < 16u) ? tl->frame_len : 16u;
        for (uint16_t i = 0; i < n; ++i) {
            (void)snprintf(hex + i * 2, 3, "%02x", tl->frame_buf[i]);
        }
        hex[n * 2] = 0;
        printf("[tcp] RECV fd=%d len=%u : %s\n", tl->fd, (unsigned)tl->frame_len, hex);
        fflush(stdout);
    }
#endif
    out->frame = tl->frame_buf;
    out->frame_len = tl->frame_len;
    out->payload = tl->frame_buf + MRPC_FRAME_HEADER_SIZE;
    out->payload_len = (uint16_t)(tl->frame_len > MRPC_FRAME_HEADER_SIZE
                                      ? tl->frame_len - MRPC_FRAME_HEADER_SIZE
                                      : 0u);
    return MRPC_OK;
}

static int tcp_recv_frame_view(mrpc_link *link, mrpc_frame_view *out)
{
    minirpc_tcp_link *tl = (minirpc_tcp_link *)link->user;
    uint8_t chunk[512];

    if (tl == NULL || out == NULL) {
        return MRPC_ERR_DISPATCH;
    }
    memset(out, 0, sizeof(*out));

    for (;;) {
        /*
         * 步骤 1：看解析器缓冲里有没有已经成帧的字节。
         *
         * 这一步必须在读 socket 之前 —— 上一轮读进来的一批数据里
         * 可能已经含有一整帧（甚至多帧），不能白等一次 select。
         *
         * 注意 feed(NULL, 0) 的语义：它会**丢弃上一次已交付区**再扫描。
         * 所以只有在上一次交付的帧已经被取走时，这一步才是安全的；
         * 因此下面凡是 feed 之后拿到 OK，都必须立刻取走（见步骤 2 末尾）。
         */
        mrpc_parse_result pr = mrpc_frame_feed(&tl->parser, NULL, 0);
        if (pr == MRPC_PARSE_OK) {
            return tcp_take_delivered(tl, out);
        }
        if (pr == MRPC_PARSE_BAD) {
            /* 解析器自身出错（参数非法）——理论上不会发生 */
            return MRPC_ERR_BAD_FRAME;
        }

        /*
         * 步骤 2：缓冲里没有完整帧，去 socket 取数据。
         *
         * 先等可读（有界！），再 recv。
         * 直接 recv 在非阻塞 socket 上会立刻返回 EWOULDBLOCK，
         * 那会导致忙等把 CPU 烧满。
         *
         * 等的是**两个** fd：数据 socket + 适配层的唤醒通道。
         * 被唤醒（返回值 2）说明「有后台任务跑完了」——
         * 此时链路本身可能一帧都没有，但框架必须立刻回到
         * 「扫 job 池」那一步把响应发出去，等下一轮 recv 超时就是白等。
         */
        {
            int wr = wait_readable2(tl->fd, tl->wake_r, tl->recv_timeout_ms);
            if (wr < 0) {
                return MRPC_ERR_DISPATCH;
            }
            if (wr == 2) {
                /*
                 * 被唤醒：唤醒字节已在 wait_readable2 里排空。
                 * 返回 TIMEOUT 让框架去扫 job 池 —— 这一轮不取数据，
                 * 数据留在 socket 缓冲里，下一轮 poll 自然取到（不会丢）。
                 */
                return MRPC_ERR_TIMEOUT;
            }
            if (wr == 0) {
                /* 超时：链路安静。按契约返回 TIMEOUT，poll 会继续扫 job 池。 */
                return MRPC_ERR_TIMEOUT;
            }
        }

        {
            int n = (int)recv(tl->fd, (char *)chunk, sizeof(chunk), 0);
            if (n > 0) {
                /*
                 * 喂给解析器；可能凑出一帧，也可能还需要更多数据。
                 *
                 * **关键**：feed 交付的帧必须**立刻**取走。
                 * 若留到下一轮循环的 feed(NULL, 0)，那一调用会先把
                 * 已交付区丢掉 —— 帧就凭空消失了（这正是本文件早期版本的 bug：
                 * 服务端收不到任何请求帧，客户端收不到任何响应帧）。
                 */
                pr = mrpc_frame_feed(&tl->parser, chunk, (size_t)n);
                if (pr == MRPC_PARSE_OK) {
                    return tcp_take_delivered(tl, out);
                }
                if (pr == MRPC_PARSE_BAD) {
                    return MRPC_ERR_BAD_FRAME;
                }
                continue; /* 半包：回到步骤 1 继续等 */
            }
            if (n == 0) {
                /* 对端关闭 */
                return MRPC_ERR_DISPATCH;
            }
#if defined(_WIN32) || defined(_WIN64)
            {
                int e = WSAGetLastError();
                if (e == WSAEWOULDBLOCK) {
                    continue;
                }
            }
#else
            if (errno == EWOULDBLOCK || errno == EAGAIN) {
                continue;
            }
            if (errno == EINTR) {
                continue;
            }
#endif
            return MRPC_ERR_DISPATCH;
        }
    }
}

static void tcp_on_view_consumed(mrpc_link *link)
{
    (void)link;
    /* TCP 链路的视图指向自有缓冲，无需归还任何资源 */
}

static const mrpc_link_ops TCP_LINK_OPS = {
    tcp_send_frame,
    tcp_recv_frame_view,
    tcp_on_view_consumed
};

const mrpc_link_ops *minirpc_tcp_link_ops(void)
{
    return &TCP_LINK_OPS;
}

void minirpc_tcp_link_init(minirpc_tcp_link *tl, int fd)
{
    if (tl == NULL) {
        return;
    }
    memset(tl, 0, sizeof(*tl));
    tl->link.user = tl;
    tl->fd = fd;
    tl->recv_timeout_ms = MRPC_TCP_RECV_TIMEOUT_MS;
    /*
     * 唤醒通道：默认视为「未启用」。
     * 创建失败也保持 -1 —— 链路退化成「只等 socket 可读」，
     * 功能正常（响应会晚最多一个 recv 超时），只是慢一点。
     */
    tl->wake_r = -1;
    tl->wake_w = -1;
    (void)wake_channel_create(&tl->wake_r, &tl->wake_w);
    mrpc_frame_parser_init(&tl->parser);
}

void minirpc_tcp_link_close(minirpc_tcp_link *tl)
{
    if (tl == NULL) {
        return;
    }
    wake_channel_destroy(&tl->wake_r, &tl->wake_w);
    if (tl->fd >= 0) {
        MRPC_TCP_CLOSE(tl->fd);
        tl->fd = -1;
    }
}
