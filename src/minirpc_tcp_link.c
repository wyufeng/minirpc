/*
 * minirpc - TCP 链路实现
 *
 * 见 include/minirpc_tcp_link.h 的设计说明。
 *
 * 四条硬约束（改动时不要碰）：
 *   1. recv_frame_view 必须**有界返回**：无数据时返回 MRPC_ERR_TIMEOUT，
 *      不得无限阻塞（异步路径的必要条件，见设计契约 §8）。
 *   2. 返回的视图必须指向链路自有的稳定缓冲（frame_buf），
 *      不能指向解析器内部 —— 解析器的已交付区会被下一次 feed 丢弃。
 *   3. 不得把 socket 的 EAGAIN/EWOULDBLOCK 当成错误帧处理：
 *      「暂时没数据」与「链路坏了」是两回事。
 *   4. **发送不得阻塞**：一次 send() 写不完就把剩下的留在 txbuf 里，
 *      绝不 select 等可写 —— 在全局 worker 池下，阻塞写会拖死整个系统。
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
    if (WSAStartup(MAKE(2, 2), &wsa) != 0) {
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

/* ------------------------------------------------------------ 发送 */

/*
 * 把链路内部发送缓冲里的待发字节推出去（非阻塞）。
 *
 * 只调一次 send，能写多少写多少；EWOULDBLOCK 就停下，剩下的留着。
 * **绝不 select 等可写** —— 那会把 worker 卡死（见文件头约束 4）。
 */
static int tcp_flush_tx(minirpc_tcp_link *tl)
{
    while (tl->tx_off < tl->tx_len) {
        int n = (int)send(tl->fd, (const char *)(tl->txbuf + tl->tx_off),
                          (size_t)(tl->tx_len - tl->tx_off), 0);
        if (n > 0) {
            tl->tx_off = (uint16_t)(tl->tx_off + n);
            continue;
        }
        if (n < 0) {
#if defined(_WIN32) || defined(_WIN64)
            int e = WSAGetLastError();
            if (e == WSAEWOULDBLOCK) {
                break; /* 发送缓冲满：留着，等下一轮 */
            }
            if (e == WSAEINTR) {
                continue;
            }
#else
            int e = errno;
            if (e == EWOULDBLOCK || e == EAGAIN) {
                break; /* 发送缓冲满：留着，等下一轮 */
            }
            if (e == EINTR) {
                continue;
            }
#endif
        }
        return MRPC_ERR_DISPATCH;
    }
    if (tl->tx_off >= tl->tx_len) {
        tl->tx_off = 0;
        tl->tx_len = 0;
    }
    return MRPC_OK;
}

int minirpc_tcp_link_flush_tx(minirpc_tcp_link *tl)
{
    if (tl == NULL) {
        return MRPC_ERR_DISPATCH;
    }
    return tcp_flush_tx(tl);
}

/*
 * 发送一整帧。
 *
 * 语义：**「已被链路接收」**，不等于「已经离开网卡」。
 *   - 帧先整体进入 txbuf；
 *   - 立刻尝试非阻塞地推出去，能写多少写多少；
 *   - 剩下的字节留在 txbuf 里，由 flush_tx() 在后续轮次推。
 *
 * 返回 MRPC_ERR_NO_SPACE 表示 txbuf 装不下（对端根本不在读），
 * 调用方据此决定丢弃或重试 —— 框架的上层绝不会因此阻塞 worker。
 */
static int tcp_send_frame(mrpc_link *link, const uint8_t *frame, uint16_t len)
{
    minirpc_tcp_link *tl = (minirpc_tcp_link *)link->user;
    size_t pending;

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

    /* 上一帧还有没写完的字节：先尽力推一把，推不动就得等 */
    pending = (size_t)(tl->tx_len - tl->tx_off);
    if (pending > 0u) {
        (void)tcp_flush_tx(tl);
        if ((size_t)(tl->tx_len - tl->tx_off) > 0u) {
            return MRPC_ERR_NO_SPACE;
        }
    }

    if ((size_t)len > sizeof(tl->txbuf)) {
        return MRPC_ERR_NO_SPACE;
    }
    if ((size_t)(tl->tx_len - tl->tx_off) + (size_t)len > sizeof(tl->txbuf)) {
        return MRPC_ERR_NO_SPACE;
    }

    memcpy(tl->txbuf + tl->tx_len, frame, len);
    tl->tx_len = (uint16_t)(tl->tx_len + len);

    /* 尽力写出去；写不完的留在缓冲里，不阻塞 */
    (void)tcp_flush_tx(tl);
    return MRPC_OK;
}

/* ------------------------------------------------------------ 收帧 */

/*
 * 等 socket 可读（**有界**）。
 *
 * 返回：1 = 数据可读；0 = 超时；-1 = 出错。
 *
 * 没有「唤醒通道」了：响应由 worker 自己写出去，poll 线程不需要被叫醒。
 */
static int wait_readable(int fd, uint32_t timeout_ms)
{
    fd_set rfds;
    struct timeval tv;
    int rc;

    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);

    tv.tv_sec = (long)(timeout_ms / 1000u);
    tv.tv_usec = (long)((timeout_ms % 1000u) * 1000u);

#if defined(_WIN32) || defined(_WIN64)
    rc = select(0, &rfds, NULL, NULL, &tv);
#else
    rc = select(fd + 1, &rfds, NULL, NULL, &tv);
#endif
    if (rc < 0) {
        return -1;
    }
    if (rc == 0) {
        return 0;
    }
    return FD_ISSET(fd, &rfds) ? 1 : 0;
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
         */
        {
            int wr = wait_readable(tl->fd, tl->recv_timeout_ms);
            if (wr < 0) {
                return MRPC_ERR_DISPATCH;
            }
            if (wr == 0) {
                /* 超时：链路安静。按契约返回 TIMEOUT，poll 会继续扫在途表。 */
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

static int tcp_link_flush_tx(mrpc_link *link)
{
    minirpc_tcp_link *tl = (minirpc_tcp_link *)link->user;

    if (tl == NULL) {
        return MRPC_ERR_DISPATCH;
    }
    return tcp_flush_tx(tl);
}

static const mrpc_link_ops TCP_LINK_OPS = {
    tcp_send_frame,
    tcp_recv_frame_view,
    tcp_on_view_consumed,
    tcp_link_flush_tx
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
    mrpc_frame_parser_init(&tl->parser);
}

void minirpc_tcp_link_close(minirpc_tcp_link *tl)
{
    if (tl == NULL) {
        return;
    }
    if (tl->fd >= 0) {
        MRPC_TCP_CLOSE(tl->fd);
        tl->fd = -1;
    }
}
