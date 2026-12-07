/*
 * minirpc - ESP32-C5 TCP server（适配层样板）
 *
 * 这个文件是「适配层自唤醒闭环」在 FreeRTOS 上的**具体实现样板**，
 * 与 tests/test_concurrent_tcp.c 里的 pthread OSAL 样板是同一件事的两种落地：
 *
 *   框架侧（零改动）：
 *     post(user, fn, arg) 把 worker 函数交给适配层；
 *     适配层在 worker 上下文调 fn(arg)；
 *     fn 返回时 job 的 state 已是 READY（在框架的 job_lock 临界区内置位）；
 *     适配层此刻敲自己的唤醒通道 → poll 线程被叫醒 → 扫 job 池 → 回包发出。
 *
 *   框架**不知道**「有后台任务结束了」这件事，也不需要知道：
 *   触发源属于执行上下文领域，不属于传输层。
 *
 * 关键点（C5 是单核）
 * ------------------
 * C5 只有一颗 RISC-V 核，「并发」是真并发不是真并行：
 * 异步化的价值不在于同时算，而在于**耗时方法 sleep 时把 CPU 让给别的任务**。
 * 所以这里的耗时 impl 用 vTaskDelay（阻塞让出）而不是忙等自旋。
 *
 * 唤醒通道
 * --------
 * 用 minirpc_tcp_link 自带的 UDP 回环 socket 对（ESP-IDF 不提供 pipe()）。
 * ESP32 走 UDP 分支见 src/minirpc_tcp_link.c 的 MRPC_TCP_WAKE_UDP 判据。
 *
 * 端点生命周期
 * ------------
 * worker 跑完还要用 job->ep 敲唤醒，端点若先销毁就是 use-after-free。
 * 所以每个连接有自己的 osal_ctx.active 原子计数，
 * 连接任务退出前必须等它归零。
 */

#include <Arduino.h>
#include <WiFi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <lwip/inet.h>
#include <lwip/sockets.h>
#include <stdio.h>
#include <string.h>

#include "esp_wifi.h"
#include "esp_event.h"

#include "minirpc.h"
#include "minirpc_client.h"
#include "minirpc_frame.h"
#include "minirpc_link.h"
#include "minirpc_osal.h"
#include "minirpc_tcp_link.h"
#include "mrpc_service.h"

#include "tcp_server.h"

/* ============================================================== 配置 */

#ifndef MRPC_C5_WIFI_SSID
#define MRPC_C5_WIFI_SSID "minirpc-c5"
#endif
#ifndef MRPC_C5_WIFI_PASS
#define MRPC_C5_WIFI_PASS "minirpc1234"
#endif

#ifndef MRPC_C5_TCP_PORT
#define MRPC_C5_TCP_PORT 7788u
#endif

/* recv 超时（毫秒）：决定 poll 的空转粒度 */
#ifndef MRPC_C5_RECV_TIMEOUT_MS
#define MRPC_C5_RECV_TIMEOUT_MS 5u
#endif

/* worker 任务栈大小 */
#define MRPC_C5_WORKER_STACK 3072

/*
 * 耗时方法的 sleep 时长见 tcp_server.h（MRPC_C5_SLOW_MS），
 * 那边与 main.cpp 的 impl 共用同一个定义。
 */

/* ============================================================== 状态 */

static volatile bool g_c5_tcp_running = false;
static int g_c5_listen_fd = -1;
static uint16_t g_c5_port = MRPC_C5_TCP_PORT;

/* 端点级 OSAL 上下文：唤醒目标随任务走 */
typedef struct c5_osal_ctx {
    minirpc_tcp_link *link; /* 本端点的链路：唤醒目标 */
    int active;             /* 在途 job 数（原子）：端点销毁前必须归零 */
    SemaphoreHandle_t mutex;
} c5_osal_ctx;

/* worker 任务体：post 投递的活儿 */
typedef struct c5_worker_task {
    void (*fn)(void *);
    void *arg;
    c5_osal_ctx *ctx;
} c5_worker_task;

static c5_osal_ctx *c5_ctx_alloc(minirpc_tcp_link *link)
{
    c5_osal_ctx *ctx = (c5_osal_ctx *)calloc(1, sizeof(c5_osal_ctx));
    if (ctx == NULL) {
        return NULL;
    }
    ctx->link = link;
    ctx->active = 0;
    ctx->mutex = xSemaphoreCreateMutex();
    if (ctx->mutex == NULL) {
        free(ctx);
        return NULL;
    }
    return ctx;
}

static void c5_ctx_free(c5_osal_ctx *ctx)
{
    if (ctx == NULL) {
        return;
    }
    if (ctx->mutex != NULL) {
        vSemaphoreDelete(ctx->mutex);
    }
    free(ctx);
}

/* ============================================================== OSAL 实现 */

/*
 * post：每个 job 新建一个 FreeRTOS 任务（task-per-job 形态）。
 *
 * 另一种合法形态是共享 worker 池（N 个任务阻塞在队列上）——
 * 框架不关心，适配层自选。这里选 task-per-job 是因为：
 *   - C5 单核，任务少时最简单；
 *   - 每个 job 一个任务，天然并发（靠时间片轮转 + sleep 让出）。
 *
 * 任务体在跑完 fn(arg) 后**敲唤醒通道**——这就是适配层自闭环的全部秘密。
 */
static void c5_worker_task_body(void *p)
{
    c5_worker_task *t = (c5_worker_task *)p;

    /* 框架给的 worker 函数：返回时 job 的 state 已是 READY */
    t->fn(t->arg);

    /*
     * 叫醒 poll 线程：它下一轮就会扫 job 池并把响应发出去。
     * 唤醒失败也不要紧：最差是等 recv 超时后再扫，延迟变大但不出错。
     */
    minirpc_tcp_link_wake(t->ctx->link);

    __atomic_sub_fetch(&t->ctx->active, 1, __ATOMIC_RELEASE);
    free(t);
    vTaskDelete(NULL);
}

static int c5_osal_post(void *user, void (*fn)(void *), void *arg)
{
    c5_osal_ctx *ctx = (c5_osal_ctx *)user;
    c5_worker_task *t;

    if (ctx == NULL || fn == NULL) {
        return MRPC_ERR_DISPATCH;
    }

    t = (c5_worker_task *)calloc(1, sizeof(c5_worker_task));
    if (t == NULL) {
        return MRPC_ERR_NO_SPACE;
    }
    t->fn = fn;
    t->arg = arg;
    t->ctx = ctx;

    __atomic_add_fetch(&ctx->active, 1, __ATOMIC_ACQ_REL);

    if (xTaskCreate(c5_worker_task_body, "mrpc_wrk", MRPC_C5_WORKER_STACK, t, 2, NULL) != pdPASS) {
        __atomic_sub_fetch(&ctx->active, 1, __ATOMIC_RELEASE);
        free(t);
        return MRPC_ERR_NO_SPACE;
    }
    return MRPC_OK;
}

static void c5_osal_lock(void *user)
{
    c5_osal_ctx *ctx = (c5_osal_ctx *)user;
    if (ctx != NULL && ctx->mutex != NULL) {
        xSemaphoreTake(ctx->mutex, portMAX_DELAY);
    }
}

static void c5_osal_unlock(void *user)
{
    c5_osal_ctx *ctx = (c5_osal_ctx *)user;
    if (ctx != NULL && ctx->mutex != NULL) {
        xSemaphoreGive(ctx->mutex);
    }
}

static const mrpc_osal_ops g_c5_osal_ops = {
    c5_osal_post,
    c5_osal_lock,
    c5_osal_unlock,
};

/* ============================================================== 连接处理 */

typedef struct c5_conn {
    minirpc_tcp_link link;
    mrpc_endpoint ep;
    c5_osal_ctx *ctx;
    struct sockaddr_in peer;
} c5_conn;

/*
 * 一个连接 = 一个任务 = 一个端点 = 一条链路。
 *
 * poll 循环：
 *   收帧分发 → 扫 job 池 → 扫客户端在途表
 * 耗时方法在 worker 任务里跑（sleep 让出 CPU），完成后敲唤醒通道，
 * poll 线程被叫醒立刻扫 job 池回包。
 */
static void c5_conn_task(void *arg)
{
    c5_conn *cn = (c5_conn *)arg;
    uint32_t last_time = 0;

    mrpc_endpoint_init(&cn->ep, "c5srv", &cn->link.link, minirpc_tcp_link_ops());
    mrpc_endpoint_set_osal(&cn->ep, &g_c5_osal_ops);
    mrpc_endpoint_set_osal_user(&cn->ep, cn->ctx);
    mrpc_endpoint_set_async_timeout(&cn->ep, 5000u);

    while (g_c5_tcp_running) {
        uint32_t now = (uint32_t)millis();

        /* 端点时钟要推进，否则异步 job 的超时判定不生效 */
        if (now != last_time) {
            mrpc_endpoint_set_time(&cn->ep, now);
            last_time = now;
        }

        (void)mrpc_endpoint_poll(&cn->ep, NULL);

        /*
         * poll 的 recv 超时很短（默认 5ms），这里再让出一下 CPU。
         * 单核上不能让 poll 任务霸占 CPU，否则 worker 任务跑不起来。
         */
        vTaskDelay(1);
    }

    /*
     * 端点销毁前必须等本端点所有异步 job 收尾：
     * worker 跑完还要用 job->ep 敲唤醒，端点先销毁就是 use-after-free。
     */
    for (int i = 0; i < 5000; ++i) {
        if (__atomic_load_n(&cn->ctx->active, __ATOMIC_ACQUIRE) == 0) {
            break;
        }
        vTaskDelay(1);
    }

    minirpc_tcp_link_close(&cn->link);
    c5_ctx_free(cn->ctx);
    free(cn);
    vTaskDelete(NULL);
}

/* ============================================================== accept 循环 */

static void c5_accept_task(void *arg)
{
    (void)arg;

    while (g_c5_tcp_running) {
        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);
        c5_conn *cn;
        int fd;

        fd = accept(g_c5_listen_fd, (struct sockaddr *)&peer, &len);
        if (fd < 0) {
            if (!g_c5_tcp_running) {
                break;
            }
            vTaskDelay(10);
            continue;
        }

        cn = (c5_conn *)calloc(1, sizeof(c5_conn));
        if (cn == NULL) {
            close(fd);
            continue;
        }

        cn->ctx = c5_ctx_alloc(&cn->link);
        if (cn->ctx == NULL) {
            close(fd);
            free(cn);
            continue;
        }
        cn->peer = peer;

        /* 链路初始化：内部会建 UDP 回环唤醒通道 */
        minirpc_tcp_link_init(&cn->link, fd);
        cn->link.recv_timeout_ms = MRPC_C5_RECV_TIMEOUT_MS;

        if (xTaskCreate(c5_conn_task, "mrpc_conn", 6144, cn, 3, NULL) != pdPASS) {
            minirpc_tcp_link_close(&cn->link);
            c5_ctx_free(cn->ctx);
            free(cn);
            continue;
        }

        {
            char ipbuf[INET_ADDRSTRLEN];
            if (inet_ntop(AF_INET, &peer.sin_addr, ipbuf, sizeof(ipbuf)) == NULL) {
                (void)snprintf(ipbuf, sizeof(ipbuf), "?");
            }
            c5_log("accepted connection from %s:%u\n", ipbuf, (unsigned)ntohs(peer.sin_port));
        }
    }

    vTaskDelete(NULL);
}

/* ============================================================== WiFi */

static void c5_wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)id;
    (void)data;
}

static bool c5_wifi_connect(void)
{
    int tries = 0;

    c5_log("connecting to WiFi ssid=%s ...\n", MRPC_C5_WIFI_SSID);

    WiFi.mode(WIFI_STA);
    WiFi.begin(MRPC_C5_WIFI_SSID, MRPC_C5_WIFI_PASS);

    while (WiFi.status() != WL_CONNECTED && tries < 200) {
        delay(250);
        tries++;
        if ((tries % 8) == 0) {
            c5_log("  ... waiting (%d/200)\n", tries);
        }
    }

    if (WiFi.status() != WL_CONNECTED) {
        c5_log("!! WiFi connect FAILED\n");
        return false;
    }

    c5_log("WiFi connected, ip=%s\n", WiFi.localIP().toString().c_str());
    return true;
}

/* ============================================================== 入口 */

bool mrpc_c5_tcp_server_start(void)
{
    if (!c5_wifi_connect()) {
        return false;
    }

    g_c5_listen_fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (g_c5_listen_fd < 0) {
        c5_log("!! socket() failed\n");
        return false;
    }

    {
        struct sockaddr_in sa;
        int opt = 1;
        socklen_t alen = sizeof(sa);

        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_ANY);
        sa.sin_port = htons(MRPC_C5_TCP_PORT);

        setsockopt(g_c5_listen_fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&opt, sizeof(opt));
        if (bind(g_c5_listen_fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
            c5_log("!! bind() failed\n");
            close(g_c5_listen_fd);
            g_c5_listen_fd = -1;
            return false;
        }
        if (listen(g_c5_listen_fd, 4) != 0) {
            c5_log("!! listen() failed\n");
            close(g_c5_listen_fd);
            g_c5_listen_fd = -1;
            return false;
        }
        if (getsockname(g_c5_listen_fd, (struct sockaddr *)&sa, &alen) == 0) {
            g_c5_port = ntohs(sa.sin_port);
        }
    }

    g_c5_tcp_running = true;
    if (xTaskCreate(c5_accept_task, "mrpc_acc", 4096, NULL, 3, NULL) != pdPASS) {
        c5_log("!! accept task create failed\n");
        g_c5_tcp_running = false;
        close(g_c5_listen_fd);
        g_c5_listen_fd = -1;
        return false;
    }

    c5_log("TCP server listening on port %u (ip=%s)\n",
           (unsigned)g_c5_port, WiFi.localIP().toString().c_str());
    return true;
}

void mrpc_c5_tcp_server_stop(void)
{
    g_c5_tcp_running = false;
    if (g_c5_listen_fd >= 0) {
        close(g_c5_listen_fd);
        g_c5_listen_fd = -1;
    }
}

uint16_t mrpc_c5_tcp_server_port(void)
{
    return g_c5_port;
}
