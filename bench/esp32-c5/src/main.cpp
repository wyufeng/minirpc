/*
 * minirpc - ESP32-C5 实测 demo
 *
 * 目标：回答「LAYOUT 直投相对 WIRE 编解码，到底省了多少」。
 *
 * 两组测量：
 *
 *   [1] 微基准（单任务）
 *       只测服务端热路径的编解码成本：decode_args() + encode_result()。
 *       WIRE  = nanopb 逐字段解码 + 逐字段编码
 *       LAYOUT= 整块结构体内存镜像 memcpy
 *       刻意不含帧构建 / CRC16 / 链路搬运 / 线程调度，
 *       因为那些开销与编码方式无关，混进来会把差异淹没成噪声。
 *
 *   [2] 端到端（两个 FreeRTOS 任务，模拟双核通信）
 *       客户端任务与服务端任务，通过一个共享内存槽位链路通信，
 *       走完整路径：组帧 → 共享内存 → 服务端 poll → dispatch →
 *       decode → 业务实现 → encode → 回帧 → 客户端 poll。
 *
 *       测两个量：
 *         - 端到端 RTT：客户端发出请求到收到响应的完整往返（含调度）
 *         - 服务端处理耗时：服务端从取帧到回帧的内部耗时（**这才是编码差异的真实体现**）
 *
 *       单核 C5 上两个任务靠优先级抢占来"模拟双核"，每次 RPC 有 2 次上下文切换，
 *       这部分固定开销与编码方式无关，会体现在 RTT 里，但不会出现在服务端处理耗时里。
 *
 * 编码路径的切换方式（走的是真实协商机制，不是手工绕过）：
 *   WIRE  阶段：客户端用**不同的布局哈希**初始化 → 协商发现哈希不一致 →
 *               双方 layout_ok=0 → 框架自动降级为 WIRE。
 *   LAYOUT 阶段：双方都用 MRPC_LAYOUT_HASH → 协商通过 → 框架自动选中 LAYOUT。
 *
 * 关键点：
 *   - 端点必须用 mrpc_endpoint_init_ex(..., MRPC_LAYOUT_HASH) 显式传布局哈希，
 *     传 0 不会自动取生成器默认值（见 minirpc_link.c:25）。
 *   - 请求侧用什么编码由**请求帧的 type 字节 bit7** 决定，
 *     响应侧用什么编码由**服务端端点的协商状态**决定。
 */

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_cpu.h"
#include "esp_timer.h"

#include "minirpc.h"
#include "minirpc_frame.h"
#include "minirpc_link.h"
#include "mrpc_service.h"
#include "minirpc.pb.h"
#include "bench_codec.h"
#include "tcp_server.h"

#include <pb_encode.h>

/* ================================================================== 配置 */

#define E2E_ITERS_PER_METHOD 200u
#define E2E_METHOD_COUNT 7u
#define E2E_TOTAL (E2E_ITERS_PER_METHOD * E2E_METHOD_COUNT)
#define MICRO_ITERS 20000u

/* 故意用错布局哈希，强制协商降级为 WIRE */
#define FAKE_LAYOUT_HASH 0xDEADBEEFu

/* ============================================================== 打印输出 */

static void out_write(const char *s, size_t n)
{
    /* UART0（USB-UART 桥）：主输出通道 */
    Serial0.write((const uint8_t *)s, n);
#if defined(ARDUINO_USB_CDC_ON_BOOT) && ARDUINO_USB_CDC_ON_BOOT
    /* 原生 USB CDC：没有主机打开端口时 availableForWrite()==0，跳过 */
    if (Serial.availableForWrite() > 0) {
        Serial.write((const uint8_t *)s, n);
    }
#endif
}

static void bench_print(const char *fmt, ...)
{
    char line[320];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    if (n >= (int)sizeof(line)) {
        n = (int)sizeof(line) - 1;
    }
    out_write(line, (size_t)n);
}

/*
 * TCP server 模式的日志。
 * 走同一套 out_write（UART0 + USB CDC），格式与 bench_print 一致。
 */
void c5_log(const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    if (n >= (int)sizeof(line)) {
        n = (int)sizeof(line) - 1;
    }
    out_write(line, (size_t)n);
}

/* ============================================================== 结构体布局 */
/*
 * 32 位目标上的结构体布局实测。
 *
 * 桌面（64 位）上 tests/test_async.c 会打印同一组量，但指针宽度不同，
 * sizeof/offsetof 结果不能直接套到 C5 上。这里在真机打印，用来核对
 * tools/compile.sh 的尺寸门禁公式在 32 位下是否成立：
 *   宏开：offsetof(async) + sizeof(async) == sizeof(endpoint)
 *
 * 只有 MRPC_ENABLE_ASYNC=1 时异步块才存在，所以整段用宏保护，
 * 保证基准 env（宏关）也能编译。
 */
static void print_layout(void)
{
    bench_print("\n[结构体布局 @ C5 32-bit / %u MHz]\n", (unsigned)ESP.getCpuFreqMHz());
    bench_print("  MRPC_ENABLE_ASYNC=%d  workers=%u  mq=%u  inflight/端点=%u  tx_depth=%u\n",
                (int)MRPC_ENABLE_ASYNC, (unsigned)MRPC_ASYNC_WORKERS,
                (unsigned)MRPC_ASYNC_MQ_DEPTH, (unsigned)MRPC_ASYNC_MAX_INFLIGHT,
                (unsigned)MRPC_ASYNC_TX_DEPTH);
#if MRPC_ENABLE_ASYNC
    bench_print("  sizeof(endpoint)=%u  sizeof(async)=%u  offsetof(async)=%u\n",
                (unsigned)sizeof(mrpc_endpoint), (unsigned)sizeof(mrpc_endpoint_async),
                (unsigned)offsetof(mrpc_endpoint, async));
    bench_print("  sizeof(mq_item)=%u  sizeof(flight_ent)=%u\n",
                (unsigned)sizeof(mrpc_mq_item), (unsigned)sizeof(mrpc_flight_ent));
    bench_print("  门禁 offsetof+sizeof(async)==sizeof(endpoint): %s\n",
                (offsetof(mrpc_endpoint, async) + sizeof(mrpc_endpoint_async) ==
                 sizeof(mrpc_endpoint))
                    ? "PASS"
                    : "FAIL");
#else
    bench_print("  sizeof(endpoint)=%u  (异步关闭，无 async 块)\n",
                (unsigned)sizeof(mrpc_endpoint));
#endif
}

/* ============================================================== 平台注入 */

/*
 * 周期计数器的实际频率。
 *
 * 不能直接信 ESP.getCpuFreqMHz()：ESP32-C5 的性能计数器（PCCR）与 CPU 主频
 * 不同频，直接换算出来的纳秒数会离谱（实测偏小约 30 倍）。
 * 所以用 esp_timer（µs 时基）现场标定一次，拿到 cycles-per-µs 再换算。
 */
static double g_cycles_per_us = 0.0;

static uint64_t bench_now_cycles(void)
{
    return (uint64_t)esp_cpu_get_cycle_count();
}

static double bench_cycles_to_us(uint64_t cycles)
{
    if (g_cycles_per_us <= 0.0) {
        return 0.0;
    }
    return (double)cycles / g_cycles_per_us;
}

static const bench_platform_t g_platform = {
    bench_now_cycles,
    bench_cycles_to_us,
    bench_print,
};

/* ============================================================== 标定 */

/*
 * 用 esp_timer（真实时间）与周期计数器同时包裹一段固定计算，
 * 反推周期计数器的真实频率。
 */
static void calibrate(void)
{
    volatile uint32_t sink = 0u;
    const uint32_t spin = 400000u;

    /* 先跑一次预热，避免第一次循环的 cache / 分支预测惩罚 */
    for (uint32_t i = 0; i < spin; ++i) {
        sink = sink + i;
    }

    uint64_t t0 = esp_timer_get_time();
    uint32_t c0 = esp_cpu_get_cycle_count();
    for (uint32_t i = 0; i < spin; ++i) {
        sink = sink + i;
    }
    uint32_t c1 = esp_cpu_get_cycle_count();
    uint64_t t1 = esp_timer_get_time();

    (void)sink;

    double us = (double)(t1 - t0);
    double cycles = (double)(c1 - c0);
    if (us <= 0.0) {
        us = 1.0;
    }
    g_cycles_per_us = cycles / us;

    bench_print("标定: 自旋 %u 次，实测 %llu µs，周期计数 %llu → %llu cycles\n", (unsigned)spin,
                (unsigned long long)(t1 - t0), (unsigned long long)(c1 - c0),
                (unsigned long long)(c1 - c0));
    bench_print("      周期计数器实际频率 = %.3f MHz（CPU 主频 %u MHz，比值 %.3f）\n",
                g_cycles_per_us, (unsigned)ESP.getCpuFreqMHz(),
                g_cycles_per_us / (double)ESP.getCpuFreqMHz());
}

/* ============================================================== 业务实现 */
/*
 * 7 个方法的实现由 tools/gen.py 生成原型，这里给出实体。
 * 注意：无参方法的 args 为 NULL（框架传下来的），不要解引用。
 */

static uint8_t g_led_on = 0u;
static uint32_t g_led_brightness = 0u;
static float g_motor_speed = 0.0f;

/*
 * 业务状态的互斥量。
 *
 * 并行调用异步化之后，**同一方法的多个实例可能并发进入 impl**
 * （并发度由异步 job 池容量与 OSAL worker 数量决定），
 * 因此共享状态必须自己加保护 —— 框架不感知资源，也不替用户加锁。
 *
 * 详见 docs/并行调用异步化设计.md §7.2。
 *
 * 注：g_ch.mutex 是共享内存链路用的，不能拿来保护业务状态
 *     （链路临界区里绝不能做耗时业务，否则会拖垮收发）。
 */
static SemaphoreHandle_t g_state_mutex = NULL;

static void state_lock(void)
{
    if (g_state_mutex != NULL) {
        xSemaphoreTake(g_state_mutex, portMAX_DELAY);
    }
}

static void state_unlock(void)
{
    if (g_state_mutex != NULL) {
        xSemaphoreGive(g_state_mutex);
    }
}

int mrpc_impl_Device_getInfo(minirpc_DeviceInfo *result)
{
    result->model = 0xC50001u;
    memset(result->name, 0, sizeof(result->name));
    memcpy(result->name, "esp32-c5-minirpc", 16);
    result->temp = 42.5f;
    return MRPC_OK;
}

int mrpc_impl_Device_setLed(const minirpc_SetLedReq *args, minirpc_IntResult *result)
{
    /* 共享全局量 → 必须加保护（异步化后可能并发进入） */
    state_lock();
    g_led_on = args->on ? 1u : 0u;
    g_led_brightness = args->brightness;
    state_unlock();

    result->code = (int32_t)g_led_brightness;
    return MRPC_OK;
}

int mrpc_impl_Device_scanStart(minirpc_IntResult *result)
{
    /*
     * 耗时方法（IDL 里标了 mrpc_async）：impl 必须线程安全。
     * 本实现不碰任何共享状态，因此天然线程安全。
     *
     * 这里用 vTaskDelay 而不是忙等自旋：
     * C5 是单核，「并发」是真并发不是真并行，
     * 异步化的价值就在于**耗时方法 sleep 时把 CPU 让给别的任务**。
     * 忙等会把唯一那颗核占死，反而看不到异步化的收益。
     */
    vTaskDelay(pdMS_TO_TICKS(MRPC_C5_SLOW_MS));
    result->code = 0;
    return MRPC_OK;
}

int mrpc_impl_Device_scanGet(const minirpc_IntResult *args, minirpc_ScanResult *result)
{
    result->count = 3u;
    result->ssid_hash = 0x12345678u ^ (uint32_t)(args ? args->code : 0);
    return MRPC_OK;
}

int mrpc_impl_Motor_setSpeed(const minirpc_FloatValue *args, minirpc_IntResult *result)
{
    /* 共享全局量 → 必须加保护（异步化后可能并发进入） */
    state_lock();
    g_motor_speed = args->value;
    state_unlock();

    result->code = 0;
    return MRPC_OK;
}

int mrpc_impl_Motor_getSpeed(minirpc_FloatValue *result)
{
    state_lock();
    result->value = g_motor_speed;
    state_unlock();
    return MRPC_OK;
}

int mrpc_impl_Motor_calibrate(minirpc_IntResult *result)
{
    /*
     * 耗时方法（IDL 里标了 mrpc_async）：impl 必须线程安全。
     * 本实现不碰任何共享状态，因此天然线程安全。
     * vTaskDelay 让出 CPU —— 见 scanStart 的说明。
     */
    vTaskDelay(pdMS_TO_TICKS(MRPC_C5_SLOW_MS));
    result->code = 0;
    return MRPC_OK;
}

/* ============================================================== 共享内存链路 */
/*
 * 用共享内存槽位模拟核间通信：
 *
 *   方向 0：client → server
 *   方向 1：server → client
 *
 * 每个方向 2 个缓冲（双缓冲）。接收方持有视图期间，发送方可以写另一个缓冲，
 * 不会出现"视图还没用完就被覆盖"的竞争。
 *
 * 帧视图的生命周期约定（框架要求）：
 *   链路自己把帧取出来（shm_take_frame）；
 *   框架 dispatch 完成后回调 on_view_consumed()，此时才把该帧标记为已消费。
 */

#define SHM_BUF_COUNT 2u

typedef struct {
    uint8_t buf[MRPC_MAX_FRAME_SIZE];
    uint16_t len;
} shm_slot;

typedef struct {
    SemaphoreHandle_t mutex;
    shm_slot slot[2][SHM_BUF_COUNT]; /* [方向][缓冲号] */
    uint8_t head[2];                 /* 下一帧写进哪个缓冲 */
    uint8_t tail[2];                 /* 下一帧从哪个缓冲读 */
    uint8_t pending[2];              /* 待读帧数 */
} shm_channel;

typedef struct {
    mrpc_link base;
    shm_channel *ch;
    uint8_t dir; /* 0 = client, 1 = server */
    uint16_t last_rx_payload_len;
    uint8_t last_rx_flags;
} shm_link;

static int shm_send_frame(mrpc_link *link, const uint8_t *frame, uint16_t len)
{
    shm_link *sl = (shm_link *)link->user;
    shm_channel *ch = sl->ch;

    if (ch == NULL || len > MRPC_MAX_FRAME_SIZE) {
        return MRPC_ERR_NO_SPACE;
    }

    xSemaphoreTake(ch->mutex, portMAX_DELAY);
    shm_slot *s = &ch->slot[sl->dir][ch->head[sl->dir]];
    memcpy(s->buf, frame, len);
    s->len = len;
    ch->head[sl->dir] = (uint8_t)((ch->head[sl->dir] + 1u) % SHM_BUF_COUNT);
    ch->pending[sl->dir]++;
    xSemaphoreGive(ch->mutex);
    return MRPC_OK;
}

/*
 * 取帧（**不是** vtable 成员）。
 *
 * poll 被删掉后收帧责任回到移植方：移植层自己把帧取出来，
 * 再显式交给 mrpc_endpoint_on_frame()。
 *
 * 视图指向共享内存槽位内部，dispatch 期间保持有效；
 * on_view_consumed() 负责归还槽位（pending--、tail++）。
 */
static int shm_take_frame(mrpc_link *link, mrpc_frame_view *out)
{
    shm_link *sl = (shm_link *)link->user;
    shm_channel *ch = sl->ch;

    if (ch == NULL || out == NULL) {
        return MRPC_ERR_BAD_FRAME;
    }

    xSemaphoreTake(ch->mutex, portMAX_DELAY);
    uint8_t peer = (uint8_t)(1u - sl->dir);
    if (ch->pending[peer] == 0u) {
        xSemaphoreGive(ch->mutex);
        return MRPC_ERR_TIMEOUT;
    }

    shm_slot *s = &ch->slot[peer][ch->tail[peer]];
    out->frame = s->buf;
    out->frame_len = s->len;
    out->payload = s->buf + MRPC_FRAME_HEADER_SIZE;
    out->payload_len = (uint16_t)(s->len - MRPC_FRAME_HEADER_SIZE);
    sl->last_rx_payload_len = out->payload_len;
    /* 帧头 type 字节的 bit7 就是 LAYOUT 标志（见 minirpc_frame.h） */
    sl->last_rx_flags = (uint8_t)(s->buf[MRPC_OFF_TYPE] & MRPC_FRAME_FLAG_LAYOUT);
    xSemaphoreGive(ch->mutex);
    return MRPC_OK;
}

static void shm_on_view_consumed(mrpc_link *link)
{
    shm_link *sl = (shm_link *)link->user;
    shm_channel *ch = sl->ch;
    uint8_t peer = (uint8_t)(1u - sl->dir);

    if (ch == NULL) {
        return;
    }
    xSemaphoreTake(ch->mutex, portMAX_DELAY);
    if (ch->pending[peer] > 0u) {
        ch->pending[peer]--;
        ch->tail[peer] = (uint8_t)((ch->tail[peer] + 1u) % SHM_BUF_COUNT);
    }
    xSemaphoreGive(ch->mutex);
}

static const mrpc_link_ops g_link_ops = {
    shm_send_frame,
    shm_on_view_consumed,
    NULL,
};

/*
 * 一轮「取帧 → 分发 → 推进时间」。
 *
 * poll 被拆掉后两条路径各自显式：
 *   - 数据路径：移植层取一帧 → mrpc_endpoint_on_frame()
 *   - 时间路径：mrpc_endpoint_tick()
 */
static void shm_pump(mrpc_endpoint *ep, mrpc_forward_table *fwd, uint32_t now_ms)
{
    mrpc_frame_view view;

    memset(&view, 0, sizeof(view));
    if (shm_take_frame(ep->link, &view) == MRPC_OK) {
        (void)mrpc_endpoint_on_frame(ep, fwd, &view);
    }
    mrpc_endpoint_tick(ep, now_ms);
}

/* ============================================================== 全局状态 */

static shm_channel g_ch;
static shm_link g_link_client;
static shm_link g_link_server;
static mrpc_endpoint g_ep_client;
static mrpc_endpoint g_ep_server;
static mrpc_forward_table g_fwd;
static QueueHandle_t g_q_req; /* client → server：有请求了 */
static QueueHandle_t g_q_rsp; /* server → client：响应好了 */

static volatile bool g_server_run = false;
static volatile bool g_client_done = false;
static volatile bool g_server_exited = false;

typedef struct {
    bool use_layout;
    uint32_t rtt[E2E_TOTAL];   /* 端到端往返（周期） */
    uint32_t svc[E2E_TOTAL];   /* 服务端处理耗时（周期） */
    uint16_t resp_len[E2E_TOTAL]; /* 响应 payload 字节数 */
    uint8_t resp_flags[E2E_TOTAL];/* 响应帧的 LAYOUT 标志 */
    uint32_t n;      /* 客户端已完成的请求数 */
    uint32_t n_svc;  /* 服务端已处理的请求数 */
} phase_ctx;

static phase_ctx g_ctx;

/* ============================================================== 方法表 */

static const uint16_t kMethods[E2E_METHOD_COUNT] = {
    MRPC_MID_Device_getInfo,
    MRPC_MID_Device_setLed,
    MRPC_MID_Device_scanStart,
    MRPC_MID_Device_scanGet,
    MRPC_MID_Motor_setSpeed,
    MRPC_MID_Motor_getSpeed,
    MRPC_MID_Motor_calibrate,
};

/* ------------------------------------------------------------ 构造请求 */

/*
 * 构造某个方法的请求 payload。
 *   use_layout = false → nanopb 线格式
 *   use_layout = true  → 结构体内存镜像（长度必须 == layout_args_size）
 * 无参方法返回 0 字节。
 */
static uint16_t build_args_payload(uint16_t mid, bool use_layout, uint8_t *buf, uint16_t cap)
{
    switch (mid) {
    case MRPC_MID_Device_setLed: {
        minirpc_SetLedReq a;
        a.on = true;
        a.brightness = 88u;
        if (use_layout) {
            if (cap < sizeof(a)) {
                return 0u;
            }
            memcpy(buf, &a, sizeof(a));
            return (uint16_t)sizeof(a);
        }
        pb_ostream_t s = pb_ostream_from_buffer(buf, (size_t)cap);
        if (!pb_encode(&s, &minirpc_SetLedReq_msg, &a)) {
            return 0u;
        }
        return (uint16_t)s.bytes_written;
    }
    case MRPC_MID_Device_scanGet: {
        minirpc_IntResult a;
        a.code = 1;
        if (use_layout) {
            if (cap < sizeof(a)) {
                return 0u;
            }
            memcpy(buf, &a, sizeof(a));
            return (uint16_t)sizeof(a);
        }
        pb_ostream_t s = pb_ostream_from_buffer(buf, (size_t)cap);
        if (!pb_encode(&s, &minirpc_IntResult_msg, &a)) {
            return 0u;
        }
        return (uint16_t)s.bytes_written;
    }
    case MRPC_MID_Motor_setSpeed: {
        minirpc_FloatValue a;
        a.value = 12.5f;
        if (use_layout) {
            if (cap < sizeof(a)) {
                return 0u;
            }
            memcpy(buf, &a, sizeof(a));
            return (uint16_t)sizeof(a);
        }
        pb_ostream_t s = pb_ostream_from_buffer(buf, (size_t)cap);
        if (!pb_encode(&s, &minirpc_FloatValue_msg, &a)) {
            return 0u;
        }
        return (uint16_t)s.bytes_written;
    }
    default:
        /* 无参方法 */
        return 0u;
    }
}

/* ============================================================== 任务 */

static void server_task(void *arg)
{
    phase_ctx *ctx = (phase_ctx *)arg;

    while (g_server_run) {
        uint32_t sig = 0;
        if (xQueueReceive(g_q_req, &sig, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (!g_server_run) {
            break;
        }

        uint32_t s0 = esp_cpu_get_cycle_count();
        shm_pump(&g_ep_server, &g_fwd, (uint32_t)millis());
        uint32_t s1 = esp_cpu_get_cycle_count();

        if (ctx->n_svc < E2E_TOTAL) {
            ctx->svc[ctx->n_svc] = s1 - s0;
        }
        ctx->n_svc++;

        uint32_t done = 1u;
        (void)xQueueSend(g_q_rsp, &done, 0);
    }

    g_server_exited = true;
    vTaskDelete(NULL);
}

static void client_task(void *arg)
{
    phase_ctx *ctx = (phase_ctx *)arg;

    uint8_t payload[MRPC_MAX_FRAME_SIZE - MRPC_FRAME_HEADER_SIZE];
    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    uint32_t idx = 0;

    for (uint32_t mi = 0; mi < E2E_METHOD_COUNT; ++mi) {
        uint16_t mid = kMethods[mi];

        for (uint32_t i = 0; i < E2E_ITERS_PER_METHOD; ++i) {
            uint16_t plen = build_args_payload(mid, ctx->use_layout, payload, sizeof(payload));
            uint8_t flags = ctx->use_layout ? MRPC_FRAME_FLAG_LAYOUT : 0u;

            uint16_t req_id = mrpc_endpoint_alloc_req_id(&g_ep_client);
            (void)mrpc_endpoint_track(&g_ep_client, req_id, (void *)(uintptr_t)(i + 1u));

            size_t n = mrpc_frame_build_ex(frame, sizeof(frame), mid, req_id, MRPC_MSG_REQUEST,
                                           flags, payload, plen);

            /* ---- 计时开始：发出请求 ---- */
            uint32_t t0 = esp_cpu_get_cycle_count();
            int rc = shm_send_frame(&g_link_client.base, frame, (uint16_t)n);
            uint32_t sig = 1u;
            (void)xQueueSend(g_q_req, &sig, 0);
            if (rc == MRPC_OK) {
                (void)xQueueReceive(g_q_rsp, &sig, portMAX_DELAY);
            }
            uint32_t t1 = esp_cpu_get_cycle_count();
            /* ---- 计时结束：收到响应 ---- */

            if (idx < E2E_TOTAL) {
                ctx->rtt[idx] = t1 - t0;
            }

            /* 消费响应帧（走框架的 RESPONSE 分发路径，配对 req_id） */
            shm_pump(&g_ep_client, NULL, (uint32_t)millis());

            if (idx < E2E_TOTAL) {
                ctx->resp_len[idx] = g_link_client.last_rx_payload_len;
                ctx->resp_flags[idx] = (uint8_t)(g_link_client.last_rx_flags &
                                                MRPC_FRAME_FLAG_LAYOUT);
            }
            idx++;
        }
    }

    ctx->n = idx;
    g_server_run = false;
    /* 叫醒阻塞中的服务端任务，让它退出 */
    uint32_t sig = 2u;
    (void)xQueueSend(g_q_req, &sig, 0);
    g_client_done = true;
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------ 统计辅助 */

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    return (x < y) ? -1 : ((x > y) ? 1 : 0);
}

/* 取分位数（就地排序后取下标） */
static uint32_t percentile(uint32_t *scratch, uint32_t n, uint32_t p)
{
    if (n == 0u) {
        return 0u;
    }
    qsort(scratch, n, sizeof(uint32_t), cmp_u32);
    uint32_t idx = (uint32_t)((uint64_t)n * p / 100u);
    if (idx >= n) {
        idx = n - 1u;
    }
    return scratch[idx];
}

/* ============================================================== 阶段驱动 */

static void channel_reset(void)
{
    xSemaphoreTake(g_ch.mutex, portMAX_DELAY);
    memset(g_ch.slot, 0, sizeof(g_ch.slot));
    memset(g_ch.head, 0, sizeof(g_ch.head));
    memset(g_ch.tail, 0, sizeof(g_ch.tail));
    memset(g_ch.pending, 0, sizeof(g_ch.pending));
    xSemaphoreGive(g_ch.mutex);
}

/*
 * 握手：双方各发一次 HELLO，交换能力位与布局哈希。
 * 走的是框架自带的对称握手，不是手工伪造状态。
 */
static void do_handshake(void)
{
    for (int i = 0; i < 32; ++i) {
        if (g_ep_client.neg.negotiated && g_ep_client.neg.hello_acked &&
            g_ep_server.neg.negotiated && g_ep_server.neg.hello_acked) {
            break;
        }
        (void)mrpc_negotiation_send_hello(&g_link_client.base, &g_link_ops, &g_ep_client.neg);
        (void)mrpc_negotiation_send_hello(&g_link_server.base, &g_link_ops, &g_ep_server.neg);
        shm_pump(&g_ep_client, NULL, (uint32_t)millis());
        shm_pump(&g_ep_server, &g_fwd, (uint32_t)millis());
    }
}

static void run_phase(bool use_layout, const char *title)
{
    bench_print("\n---------------------------------------------------------------\n");
    bench_print("阶段 %s\n", title);
    bench_print("---------------------------------------------------------------\n");

    channel_reset();
    memset(&g_ctx, 0, sizeof(g_ctx));
    g_ctx.use_layout = use_layout;

    mrpc_forward_init(&g_fwd);

    /*
     * 布局哈希：
     *   WIRE  阶段给客户端一个错的哈希 → 协商不一致 → 双方 layout_ok=0 → 降级 WIRE
     *   LAYOUT 阶段双方都用生成器哈希 → 协商通过 → 允许 LAYOUT
     */
    uint32_t client_hash = use_layout ? MRPC_LAYOUT_HASH : FAKE_LAYOUT_HASH;
    mrpc_endpoint_init_ex(&g_ep_client, "client", &g_link_client.base, &g_link_ops, client_hash);
    mrpc_endpoint_init_ex(&g_ep_server, "server", &g_link_server.base, &g_link_ops,
                          MRPC_LAYOUT_HASH);

    do_handshake();

    bench_print("协商结果: client.negotiated=%u client.layout_ok=%u | server.negotiated=%u "
                "server.layout_ok=%u\n",
                g_ep_client.neg.negotiated, g_ep_client.neg.layout_ok,
                g_ep_server.neg.negotiated, g_ep_server.neg.layout_ok);
    bench_print("         client.peer_caps=0x%02X server.peer_caps=0x%02X | "
                "client.hash=0x%08X server.hash=0x%08X\n",
                g_ep_client.neg.peer_caps, g_ep_server.neg.peer_caps,
                (unsigned)g_ep_client.neg.local_layout_hash,
                (unsigned)g_ep_server.neg.local_layout_hash);

    /* 阶段自检：协商状态必须符合预期，否则数据不可信 */
    if (use_layout && (g_ep_client.neg.layout_ok == 0u || g_ep_server.neg.layout_ok == 0u)) {
        bench_print("!! 异常：LAYOUT 阶段协商未通过，数据无效\n");
    }
    if (!use_layout && (g_ep_client.neg.layout_ok != 0u || g_ep_server.neg.layout_ok != 0u)) {
        bench_print("!! 异常：WIRE 阶段协商未降级，数据无效\n");
    }

    g_server_run = true;
    g_client_done = false;
    g_server_exited = false;

    /* 客户端优先级高于服务端：一次 RPC 只需 2 次抢占式上下文切换 */
    xTaskCreate(client_task, "mrpc_cli", 6144, &g_ctx, 3, NULL);
    xTaskCreate(server_task, "mrpc_srv", 6144, &g_ctx, 2, NULL);

    while (!g_client_done) {
        delay(1);
    }

    g_server_run = false;
    /* 等服务端任务真正退出，避免下一阶段与残留任务串扰 */
    while (!g_server_exited) {
        delay(1);
    }
    delay(5);

    /* 打印每个方法的统计 */
    uint32_t base = 0;
    for (uint32_t mi = 0; mi < E2E_METHOD_COUNT; ++mi) {
        const mrpc_method_entry *m = mrpc_method_find(kMethods[mi]);
        const char *mname = m ? m->name : "?";

        uint32_t rtt_sum = 0;
        uint32_t svc_sum = 0;
        uint32_t rtt_max = 0;
        uint32_t svc_max = 0;
        uint32_t resp_bytes = 0;
        uint32_t layout_flag = 0;

        for (uint32_t i = 0; i < E2E_ITERS_PER_METHOD; ++i) {
            uint32_t r = g_ctx.rtt[base + i];
            uint32_t s = g_ctx.svc[base + i];
            rtt_sum += r;
            svc_sum += s;
            if (r > rtt_max) rtt_max = r;
            if (s > svc_max) svc_max = s;
            resp_bytes = g_ctx.resp_len[base + i];
            layout_flag = g_ctx.resp_flags[base + i];
        }

        double rtt_avg_us = bench_cycles_to_us(rtt_sum) / (double)E2E_ITERS_PER_METHOD;
        double svc_avg_us = bench_cycles_to_us(svc_sum) / (double)E2E_ITERS_PER_METHOD;
        double rtt_max_us = bench_cycles_to_us(rtt_max);
        double svc_max_us = bench_cycles_to_us(svc_max);

        uint32_t *tmp = (uint32_t *)malloc(E2E_ITERS_PER_METHOD * sizeof(uint32_t) * 2u);
        double rtt_p50 = 0.0;
        double rtt_p99 = 0.0;
        double svc_p50 = 0.0;
        double svc_p99 = 0.0;
        if (tmp != NULL) {
            memcpy(tmp, &g_ctx.rtt[base], E2E_ITERS_PER_METHOD * sizeof(uint32_t));
            rtt_p50 = bench_cycles_to_us(percentile(tmp, E2E_ITERS_PER_METHOD, 50u));
            rtt_p99 = bench_cycles_to_us(percentile(tmp, E2E_ITERS_PER_METHOD, 99u));
            memcpy(tmp, &g_ctx.svc[base], E2E_ITERS_PER_METHOD * sizeof(uint32_t));
            svc_p50 = bench_cycles_to_us(percentile(tmp, E2E_ITERS_PER_METHOD, 50u));
            svc_p99 = bench_cycles_to_us(percentile(tmp, E2E_ITERS_PER_METHOD, 99u));
            free(tmp);
        }

        bench_print("%-16s RTT 均值 %6.2f p50 %6.2f p99 %6.2f 最大 %6.2f µs | "
                    "服务端 均值 %6.2f p50 %6.2f p99 %6.2f 最大 %6.2f µs | 响应 %3u B %s\n",
                    mname, rtt_avg_us, rtt_p50, rtt_p99, rtt_max_us, svc_avg_us, svc_p50, svc_p99,
                    svc_max_us, resp_bytes, layout_flag ? "LAYOUT" : "WIRE");
        base += E2E_ITERS_PER_METHOD;
    }
}

/* ============================================================== 微基准 */

static bench_case g_cases[E2E_METHOD_COUNT];
static uint8_t g_wire_args[E2E_METHOD_COUNT][64];

/* 各方法的请求参数结构体（LAYOUT 路径的镜像源） */
static minirpc_SetLedReq g_args_setled;
static minirpc_IntResult g_args_int;
static minirpc_FloatValue g_args_float;

/* 各方法的响应结构体（两条路径共同的编码源） */
static minirpc_DeviceInfo g_ret_info;
static minirpc_IntResult g_ret_int;
static minirpc_ScanResult g_ret_scan;
static minirpc_FloatValue g_ret_float;

static void run_micro_bench(void)
{
    bench_print("\n[1] 微基准：服务端热路径编解码（decode 请求 + encode 响应）\n");
    bench_print("     单位 ns/op，纯计算，不含帧构建 / CRC16 / 链路 / 调度\n");
    bench_print("     %-16s %12s %12s %10s %10s %10s\n", "method", "WIRE ns/op", "LAYOUT ns/op",
                "加速", "wire B", "layout B");
    bench_print("     ------------------------------------------------------------\n");

    /* 测试数据 */
    g_args_setled.on = true;
    g_args_setled.brightness = 88u;
    g_args_int.code = 1;
    g_args_float.value = 12.5f;

    memset(&g_ret_info, 0, sizeof(g_ret_info));
    g_ret_info.model = 0xC50001u;
    memcpy(g_ret_info.name, "esp32-c5-minirpc", 16);
    g_ret_info.temp = 42.5f;
    g_ret_int.code = 0;
    g_ret_scan.count = 3u;
    g_ret_scan.ssid_hash = 0x12345678u;
    g_ret_float.value = 12.5f;

    for (uint32_t i = 0; i < E2E_METHOD_COUNT; ++i) {
        uint16_t mid = kMethods[i];
        const mrpc_method_entry *m = mrpc_method_find(mid);
        bench_case *c = &g_cases[i];

        memset(c, 0, sizeof(*c));
        c->method_id = mid;
        c->name = m ? m->name : "?";

        if (m == NULL) {
            continue;
        }
        c->encode = m->encode;
        c->decode = m->decode;
        c->layout_args_size = m->layout_args_size;
        c->layout_ret_size = m->layout_ret_size;

        /* 请求参数：线格式 + 内存镜像 */
        switch (mid) {
        case MRPC_MID_Device_setLed: {
            c->args_img = &g_args_setled;
            pb_ostream_t s = pb_ostream_from_buffer(g_wire_args[i], sizeof(g_wire_args[i]));
            if (pb_encode(&s, &minirpc_SetLedReq_msg, &g_args_setled)) {
                c->wire_args = g_wire_args[i];
                c->wire_args_len = (uint16_t)s.bytes_written;
            }
            break;
        }
        case MRPC_MID_Device_scanGet: {
            c->args_img = &g_args_int;
            pb_ostream_t s = pb_ostream_from_buffer(g_wire_args[i], sizeof(g_wire_args[i]));
            if (pb_encode(&s, &minirpc_IntResult_msg, &g_args_int)) {
                c->wire_args = g_wire_args[i];
                c->wire_args_len = (uint16_t)s.bytes_written;
            }
            break;
        }
        case MRPC_MID_Motor_setSpeed: {
            c->args_img = &g_args_float;
            pb_ostream_t s = pb_ostream_from_buffer(g_wire_args[i], sizeof(g_wire_args[i]));
            if (pb_encode(&s, &minirpc_FloatValue_msg, &g_args_float)) {
                c->wire_args = g_wire_args[i];
                c->wire_args_len = (uint16_t)s.bytes_written;
            }
            break;
        }
        default:
            c->args_img = NULL;
            break;
        }

        /* 响应参数 */
        switch (mid) {
        case MRPC_MID_Device_getInfo:
            c->ret = &g_ret_info;
            break;
        case MRPC_MID_Device_scanGet:
            c->ret = &g_ret_scan;
            break;
        case MRPC_MID_Motor_getSpeed:
            c->ret = &g_ret_float;
            break;
        default:
            c->ret = &g_ret_int;
            break;
        }
    }

    (void)bench_compare(g_cases, E2E_METHOD_COUNT, MICRO_ITERS, &g_platform);
}

/* ============================================================== setup/loop */

/*
 * 一轮完整测试：微基准 + WIRE 端到端 + LAYOUT 端到端。
 *
 * 做成可重复执行：板子复位后 setup() 立刻跑完，串口监视器往往来不及打开，
 * 所以 loop() 里每隔几秒重跑一轮，方便随时抓到一份完整数据。
 */
/*
 * 运行模式：
 *   MRPC_C5_MODE_TCP_SERVER → 起 TCP server，等上位机连进来（并发联调用）
 *   否则                    → 跑原来的共享内存基准（编码性能实测）
 *
 * 用编译宏切换而不是运行时菜单：联调时要在串口上直接看到 server 起来，
 * 任何交互都只会拖慢流程。
 */
#ifndef MRPC_C5_MODE_TCP_SERVER
#define MRPC_C5_MODE_TCP_SERVER 0
#endif

#if !MRPC_C5_MODE_TCP_SERVER
static void run_all(void)
{
    calibrate();
    run_micro_bench();
    run_phase(false, "A：WIRE（布局哈希不一致 → 协商自动降级）");
    run_phase(true, "B：LAYOUT（布局哈希一致 → 协商通过，直投生效）");
}
#endif

void setup()
{
    Serial0.begin(115200);
#if defined(ARDUINO_USB_CDC_ON_BOOT) && ARDUINO_USB_CDC_ON_BOOT
    Serial.begin(115200);
#endif
    delay(300);

    bench_print("\n===========================================================\n");
    bench_print(" minirpc 实测 @ ESP32-C5  (RISC-V 单核 @ %u MHz)\n", (unsigned)ESP.getCpuFreqMHz());
#if MRPC_C5_MODE_TCP_SERVER
    bench_print(" TCP server 模式（适配层自唤醒 + FreeRTOS OSAL）\n");
#else
    bench_print(" 双 FreeRTOS 任务 + 共享内存槽位链路，模拟核间通信\n");
#endif
    bench_print("===========================================================\n");
    print_layout();

#if MRPC_C5_MODE_TCP_SERVER
    /*
     * TCP server 模式：
     *   - 业务状态互斥量（异步化后 impl 可能并发进入）
     *   - 起 TCP server（连 WiFi → listen → accept 任务）
     *
     * 异步化的关键链路在这里闭环（v2 架构：全局 MQ + 固定 worker 池）：
     *   耗时方法在 worker 任务里 vTaskDelay（让出 CPU），
     *   跑完由 worker **自己**判权并把响应帧写出去（经端点发送队列），
     *   不再需要 UDP 唤醒通道去叫醒 poll 线程。
     */
    g_state_mutex = xSemaphoreCreateMutex();
    if (g_state_mutex == NULL) {
        bench_print("!! 初始化失败\n");
        return;
    }

    if (!mrpc_c5_tcp_server_start()) {
        bench_print("!! TCP server 启动失败\n");
        return;
    }
#else
    calibrate();

    /* 共享内存链路 */
    g_ch.mutex = xSemaphoreCreateMutex();
    g_q_req = xQueueCreate(1, sizeof(uint32_t));
    g_q_rsp = xQueueCreate(1, sizeof(uint32_t));

    /* 业务状态互斥量（异步化后 impl 可能并发进入） */
    g_state_mutex = xSemaphoreCreateMutex();

    g_link_client.base.user = &g_link_client;
    g_link_client.ch = &g_ch;
    g_link_client.dir = 0u;

    g_link_server.base.user = &g_link_server;
    g_link_server.ch = &g_ch;
    g_link_server.dir = 1u;

    if (g_ch.mutex == NULL || g_q_req == NULL || g_q_rsp == NULL || g_state_mutex == NULL) {
        bench_print("!! 初始化失败\n");
        return;
    }

    run_all();
#endif
}

void loop()
{
#if MRPC_C5_MODE_TCP_SERVER
    /* TCP server 常驻：accept 任务自己跑，这里只保活 */
    delay(1000);
#else
    /* 每 5 秒重跑一轮，方便串口监视器随时接入抓取 */
    delay(5000);
    bench_print("\n<<< 重跑一轮 >>>\n");
    run_all();
#endif
}
