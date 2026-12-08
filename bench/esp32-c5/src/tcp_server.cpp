/*
 * minirpc - ESP32-C5 TCP server（适配层样板）
 *
 * 这个文件是「OSAL v2 契约」在 FreeRTOS 上的**具体实现样板**，
 * 与 tests/test_concurrent_tcp.c 里的 pthread OSAL 样板是同一件事的两种落地。
 *
 * ---------------------------------------------------------------------------
 * v2 架构（2026-12-07，MQ+Lock 路线）
 * ---------------------------------------------------------------------------
 * 框架侧持有：
 *   - 全局 MQ（唯一一份，深度 D=8，元素内嵌 args）
 *   - 固定 M=4 个常驻 worker（由 spawn_workers 起，框架给入口函数）
 *
 * 适配层只提供三样东西：
 *   [1] 临界区：互斥量（保护全局 MQ + 各端点在途表 + 端点发送队列）
 *   [2] 常驻 worker：起 M 个 FreeRTOS 任务，反复调框架给的 fn(arg)
 *   [3] 队列事件：**计数信号量**（每入队一次 give 一次，取件一次 take 一次）
 *
 * 与 v1 的差别（v1 是 task-per-job + UDP 唤醒通道）：
 *   - **不再有 UDP 回环唤醒 socket 对** → 一条连接只占 1 个 socket
 *     （C5 的 socket 是全局有限资源，CONFIG_LWIP_MAX_SOCKETS=16，泄漏代价极高）
 *   - **不再每个 job 建任务** → 固定 M 个常驻任务，栈占用恒定
 *   - worker 判权后**自己把响应帧写出去**，不依赖 poll 线程被叫醒
 *
 * 关键点（C5 是单核）
 * ------------------
 * C5 只有一颗 RISC-V 核，「并发」是真并发不是真并行：
 * 异步化的价值不在于同时算，而在于**耗时方法 sleep 时把 CPU 让给别的任务**。
 * 所以这里的耗时 impl 用 vTaskDelay（阻塞让出）而不是忙等自旋。
 *
 * 端点生命周期
 * ------------
 * 全局队列元素持有 ep 指针 → 端点不能在队列里还有它的元素时被销毁。
 * 所以连接任务退出前必须 mrpc_async_endpoint_close() 端点，
 * 再等 mrpc_async_endpoint_pending() 归零，然后才能关 socket、释放端点。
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
#include <stdlib.h>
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

/*
 * tick 周期（毫秒）：时间驱动（异步 job 超时判定 / 客户端调用回收）
 * 挂独立低优先级任务，与收帧任务彻底解耦。
 *
 * 旧版是每 5ms 在 conn 收帧循环里顺带 tick，空连接也在空转。
 * 现在 conn 任务纯阻塞 recv（无帧时不醒），只有 tick 任务按这个周期跑。
 * 20ms 足够：异步超时默认 5000ms，精度要求远没到毫秒级。
 */
#ifndef MRPC_C5_TICK_PERIOD_MS
#define MRPC_C5_TICK_PERIOD_MS 20u
#endif

/* 活跃连接表上限：lwIP 的 socket 总数有限（CONFIG_LWIP_MAX_SOCKETS 默认 16），
 * 扣掉监听 socket 与几个系统占用，8 条并发连接是安全值。 */
#define MRPC_C5_MAX_CONNS 8

/*
 * worker 任务栈大小。
 *
 * 3072 太小：v2 架构下 worker 入口自己在栈上放了一份 mrpc_mq_item
 * （280 B，含 256 B 的 args 内嵌缓冲）+ ret 缓冲（256 B），
 * 还要留给 FreeRTOS 上下文切换与被调用的 impl。
 * 这里给到 4096。
 */
#define MRPC_C5_WORKER_STACK 4096

/* worker 任务优先级：与 conn 任务同级，靠时间片轮转 */
#define MRPC_C5_WORKER_PRIO 2

/*
 * 耗时方法的 sleep 时长见 tcp_server.h（MRPC_C5_SLOW_MS），
 * 那边与 main.cpp 的 impl 共用同一个定义。
 */

/* ============================================================== 状态 */

static volatile bool g_c5_tcp_running = false;
static int g_c5_listen_fd = -1;
static uint16_t g_c5_port = MRPC_C5_TCP_PORT;

/*
 * 全局 OSAL 上下文。
 *
 * 必须是**静态/长生命周期**的：全局池一直持有 osal_user 指针，
 * 指向栈对象（或已释放的堆对象）就是 use-after-free。
 */
typedef struct c5_osal_ctx {
    SemaphoreHandle_t mutex;  /* 临界区：保护全局 MQ + 在途表 + 发送队列 */
    SemaphoreHandle_t events;  /* 计数信号量：未消费的队列元素数 */
    uint32_t spawned;          /* 已起的 worker 数（诊断用） */
} c5_osal_ctx;

static c5_osal_ctx g_c5_osal = {NULL, NULL, 0};

/* ============================================================== OSAL v2 实现 */

/*
 * [1] 临界区。
 *
 * 框架保证持锁期间不做阻塞式 socket 写，所以锁很短。
 */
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

/*
 * [3] 队列事件：计数信号量。
 *
 * 每入队一个元素 give 一次，每取件一次 take 一次 ——
 * 「队列里有几个元素」与「信号量计数」天然对齐，**不会丢唤醒**。
 *
 * 如果这里换成二值信号量（只表示「有活」），就会出现：
 *   入队 3 个元素只记了 1 次唤醒 → worker 只被叫醒 1 次 → 剩下 2 个元素卡在队列里
 * 直到下一次入队才被顺带取走。这在低流量下会表现为「响应莫名延迟」。
 */
static int c5_osal_notify_post(void *user)
{
    c5_osal_ctx *ctx = (c5_osal_ctx *)user;
    if (ctx == NULL || ctx->events == NULL) {
        return MRPC_ERR_DISPATCH;
    }
    if (xSemaphoreGive(ctx->events) != pdTRUE) {
        return MRPC_ERR_NO_SPACE;
    }
    return MRPC_OK;
}

static int c5_osal_notify_wait(void *user, uint32_t timeout_ms)
{
    c5_osal_ctx *ctx = (c5_osal_ctx *)user;
    TickType_t ticks;

    if (ctx == NULL || ctx->events == NULL) {
        return MRPC_ERR_DISPATCH;
    }

    ticks = (timeout_ms == 0u) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    if (ticks == 0) {
        ticks = 1; /* pdMS_TO_TICKS 对极小值会返回 0，那样就是纯忙等 */
    }

    /*
     * 超时返回非 MRPC_OK —— 框架会继续等，不应因此退出循环。
     * 注意：框架的 worker 入口在超时时还会检查一次池是否已关闭，
     * 所以这里的超时**不会**导致 worker 卡死。
     */
    if (xSemaphoreTake(ctx->events, ticks) != pdTRUE) {
        return MRPC_ERR_TIMEOUT;
    }
    return MRPC_OK;
}

/*
 * [2] 常驻 worker。
 *
 * 框架给的 fn(arg) 自己就是常驻循环（取件 → 执行 → 取件 …），
 * 返回即代表「池已关闭，该退出」。
 *
 * 所以适配层只需要：起 count 个任务，每个任务反复调 fn(arg) 直到它返回。
 */
static void c5_worker_task_body(void *arg)
{
    void (*fn)(void *) = (void (*)(void *))arg;
    if (fn == NULL) {
        vTaskDelete(NULL);
        return;
    }
    fn(NULL);
    /* fn 返回 = 池关闭，任务退出 */
    vTaskDelete(NULL);
}

/*
 * 全局只有一个池、只有一个 worker 入口，所以入口函数指针放在文件作用域即可。
 */
static void (*g_c5_worker_entry)(void *) = NULL;

static int c5_osal_spawn_workers(void *user, void (*fn)(void *), void *arg, uint32_t count)
{
    c5_osal_ctx *ctx = (c5_osal_ctx *)user;
    uint32_t i;

    if (ctx == NULL || fn == NULL) {
        return MRPC_ERR_DISPATCH;
    }
    if (count == 0u) {
        return MRPC_ERR_DISPATCH;
    }

    g_c5_worker_entry = fn;
    (void)arg; /* 框架的 worker 入口自己带上下文，不需要透传 */

    for (i = 0; i < count; ++i) {
        if (xTaskCreate(c5_worker_task_body, "mrpc_wrk", MRPC_C5_WORKER_STACK,
                        (void *)g_c5_worker_entry, MRPC_C5_WORKER_PRIO, NULL) != pdPASS) {
            ctx->spawned = i;
            return MRPC_ERR_NO_SPACE;
        }
    }
    ctx->spawned = count;
    return MRPC_OK;
}

static const mrpc_osal_ops g_c5_osal_ops = {
    c5_osal_lock,
    c5_osal_unlock,
    c5_osal_spawn_workers,
    c5_osal_notify_post,
    c5_osal_notify_wait,
};

/* ============================================================== 连接处理 */

typedef struct c5_conn {
    minirpc_tcp_link link;
    mrpc_endpoint ep;
    struct sockaddr_in peer;
    /* 用 C11 原子而非 volatile：跨任务握手需要 happens-before，
     * volatile 只保证不被优化掉，TSAN 会报竞态（同 test_concurrent_tcp.c 的教训）。 */
    int tick_stop;   /* conn 置 1 = 请求 tick 退出 */
    int tick_done;   /* tick 置 1 = 已真正退出（conn 等它，防 UAF） */
} c5_conn;

/* 活跃连接表（静态，用于 stop 时唤醒阻塞在 recv 上的 conn 任务）。
 * 由 g_c5_osal.mutex 保护：accept 登记、conn 退出摘除、stop 遍历。 */
static c5_conn *g_c5_conns[MRPC_C5_MAX_CONNS];

/*
 * 把 conn 登记进活跃表（供 stop 遍历唤醒）。
 * 返回 0 表示表满 —— 此时连接必须拒绝，否则 stop 时会漏唤醒、任务卡死。
 */
static int c5_conn_register(c5_conn *cn)
{
    int ok = 0;
    xSemaphoreTake(g_c5_osal.mutex, portMAX_DELAY);
    for (int i = 0; i < MRPC_C5_MAX_CONNS; ++i) {
        if (g_c5_conns[i] == NULL) {
            g_c5_conns[i] = cn;
            ok = 1;
            break;
        }
    }
    xSemaphoreGive(g_c5_osal.mutex);
    return ok;
}

static void c5_conn_unregister(c5_conn *cn)
{
    xSemaphoreTake(g_c5_osal.mutex, portMAX_DELAY);
    for (int i = 0; i < MRPC_C5_MAX_CONNS; ++i) {
        if (g_c5_conns[i] == cn) {
            g_c5_conns[i] = NULL;
            break;
        }
    }
    xSemaphoreGive(g_c5_osal.mutex);
}

/*
 * 时间路径：每个端点一个 tick 任务。
 *
 * 旧版把 tick 塞在 conn 的收帧循环里，5ms 一次，空连接也空转。
 * 现在收帧改为纯阻塞 recv（无帧不醒），时间驱动独立成这个低优先级任务。
 * 与收帧任务并发访问 ep->now_ms / 在途表是安全的 —— 框架内部已加锁
 * （见 98449bc 的时钟锁修复与 test_concurrent_tcp.c C6 用例）。
 */
static void c5_tick_task(void *arg)
{
    c5_conn *cn = (c5_conn *)arg;
    const TickType_t period = pdMS_TO_TICKS(MRPC_C5_TICK_PERIOD_MS);

    while (g_c5_tcp_running && !__atomic_load_n(&cn->tick_stop, __ATOMIC_ACQUIRE)) {
        mrpc_endpoint_tick(&cn->ep, (uint32_t)millis());
        vTaskDelay(period);
    }

    __atomic_store_n(&cn->tick_done, 1, __ATOMIC_RELEASE); /* conn 据此确认可安全 free(cn) */
    vTaskDelete(NULL);
}

/*
 * 一个连接 = 两条任务 = 一个端点 = 一条链路：
 *   - conn 任务：纯阻塞 recv → on_frame（无帧时完全不占 CPU）
 *   - tick 任务：MRPC_C5_TICK_PERIOD_MS 周期推进端点时钟
 *
 * 耗时方法在**全局 worker 任务**里跑（sleep 让出 CPU），
 * 判权后由 worker 自己把响应帧写出去（经端点发送队列）。
 *
 * 端点时钟在 tick 任务启动**之前**先对齐一次：deadline 用相对时钟算，
 * tick 喂的是绝对 millis()，不同步会让首个请求被秒判超时。
 */
static void c5_conn_task(void *arg)
{
    c5_conn *cn = (c5_conn *)arg;
    TaskHandle_t tick_handle = NULL;

    mrpc_endpoint_init(&cn->ep, "c5srv", &cn->link.link, minirpc_tcp_link_ops());
    mrpc_endpoint_set_async_timeout(&cn->ep, 5000u);
    mrpc_endpoint_set_time(&cn->ep, (uint32_t)millis());

    __atomic_store_n(&cn->tick_stop, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&cn->tick_done, 0, __ATOMIC_RELEASE);
    if (xTaskCreate(c5_tick_task, "mrpc_tick", 2048, cn, 1, &tick_handle) != pdPASS) {
        c5_log("!! tick task create failed\n");
        __atomic_store_n(&cn->tick_done, 1, __ATOMIC_RELEASE); /* 无 tick 任务，收尾无需等 */
    }

    /*
     * 数据路径：纯阻塞 recv，一帧都不落就一直睡。
     * MRPC_TCP_RECV_BLOCK 让 select(timeval=NULL) 无限等，彻底消除 5ms 空转。
     * stop 时由 mrpc_c5_tcp_server_stop() shutdown socket 唤醒这里。
     */
    while (g_c5_tcp_running) {
        mrpc_frame_view view;
        int rc;

        memset(&view, 0, sizeof(view));
        rc = minirpc_tcp_link_recv(&cn->link, &view, MRPC_TCP_RECV_BLOCK);

        if (rc == MRPC_OK) {
            (void)mrpc_endpoint_on_frame(&cn->ep, NULL, &view);
        } else if (rc == MRPC_ERR_DISPATCH) {
            /*
             * 链路不可用（对端关闭 / stop 时 socket 被 shutdown / socket 错误）。
             * 必须退出循环走清理：关 socket、摘表、释放端点。
             * socket 是全局有限资源（CONFIG_LWIP_MAX_SOCKETS=16），
             * 泄漏几条后续 accept() 就会静默失败。
             */
            c5_log("conn closed by peer\n");
            break;
        }
        /* MRPC_ERR_TIMEOUT 在阻塞模式下不会出现；其余错误继续等 */
    }

    /* 停 tick 任务并等它真正退出 —— 否则它会访问已 free 的 cn */
    __atomic_store_n(&cn->tick_stop, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&cn->tick_done, __ATOMIC_ACQUIRE)) {
        vTaskDelay(1);
    }

    c5_conn_unregister(cn);

    /*
     * 端点销毁前的收尾（v2 架构）：
     *   1. close：端点不再接受新提交（in-flight 的请求继续跑完）
     *   2. 等 pending 归零：全局队列里不再有指向本端点的元素
     *      —— 否则 worker 之后取到它就是 use-after-free
     *
     * mrpc_async_endpoint_pending() 是**唯一事实源**（async_refs），
     * 不需要适配层自己再维护一份 active 计数。
     */
    mrpc_async_endpoint_close(&cn->ep);
    {
        uint32_t waited = 0;
        while (mrpc_async_endpoint_pending(&cn->ep) > 0u && waited < 5000u) {
            vTaskDelay(1);
            waited++;
        }
    }

    minirpc_tcp_link_close(&cn->link);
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
        cn->peer = peer;
        __atomic_store_n(&cn->tick_stop, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&cn->tick_done, 0, __ATOMIC_RELEASE);

        /* 先登记再起任务：表满时 conn 无法被 stop 唤醒，必须拒绝连接 */
        if (!c5_conn_register(cn)) {
            c5_log("!! too many connections (max %d), reject\n", MRPC_C5_MAX_CONNS);
            close(fd);
            free(cn);
            continue;
        }

        /* 链路初始化：v2 架构下只建 TCP socket，不再建 UDP 唤醒通道 */
        minirpc_tcp_link_init(&cn->link, fd);

        if (xTaskCreate(c5_conn_task, "mrpc_conn", 6144, cn, 3, NULL) != pdPASS) {
            c5_conn_unregister(cn);
            minirpc_tcp_link_close(&cn->link);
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

    /*
     * 初始化全局 OSAL 上下文 + 全局池。
     *
     * 顺序很重要：先建好互斥量与信号量，再交给框架 ——
     * 框架的 pool_init 会立刻起 worker，worker 马上就会用这两个原语。
     */
    g_c5_osal.mutex = xSemaphoreCreateMutex();
    g_c5_osal.events = xSemaphoreCreateCounting(64, 0);
    if (g_c5_osal.mutex == NULL || g_c5_osal.events == NULL) {
        c5_log("!! OSAL 原语创建失败\n");
        return false;
    }

    if (mrpc_async_pool_init(&g_c5_osal_ops, &g_c5_osal) != MRPC_OK) {
        c5_log("!! 异步池初始化失败\n");
        return false;
    }
    c5_log("async pool ready (workers=%u, mq=%u)\n", (unsigned)MRPC_ASYNC_WORKERS,
           (unsigned)MRPC_ASYNC_MQ_DEPTH);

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

    /*
     * 唤醒所有阻塞在 recv 上的 conn 任务。
     * conn 现在是纯阻塞 recv（MRPC_TCP_RECV_BLOCK），不 shutdown 的话
     * 它们会永远卡在 select(timeval=NULL) 里，任务与 socket 全泄漏。
     * shutdown(SHUT_RDWR) 让 recv 返回 0 → conn 走 MRPC_ERR_DISPATCH 清理路径。
     */
    if (g_c5_osal.mutex != NULL) {
        xSemaphoreTake(g_c5_osal.mutex, portMAX_DELAY);
        for (int i = 0; i < MRPC_C5_MAX_CONNS; ++i) {
            c5_conn *cn = g_c5_conns[i];
            if (cn != NULL) {
                shutdown(cn->link.fd, SHUT_RDWR);
            }
        }
        xSemaphoreGive(g_c5_osal.mutex);
    }

    if (g_c5_listen_fd >= 0) {
        close(g_c5_listen_fd);
        g_c5_listen_fd = -1;
    }
    /* 关池：worker 会在下一次 notify_wait 超时后自行退出 */
    mrpc_async_pool_shutdown();
}

uint16_t mrpc_c5_tcp_server_port(void)
{
    return g_c5_port;
}
