/*
 * minirpc - ESP32-S3 双核实测 demo
 *
 * 目标
 * ----
 * 在**真正的双核**上验证板内跨核 RPC，并把 C5 上「单核优先级抢占模拟双核」
 * 的结论做对照。C5 的那组数据（2026-12-07）有两个明确的局限：
 *
 *   1. 「双核」是用**单核上的优先级抢占**模拟的 —— 两个任务其实跑在同一颗核上，
 *      每次 RPC 有 2 次抢占式上下文切换。S3 上两个任务分绑两核，
 *      上下文切换的形态完全不同（一个核上的任务不会被另一个核抢走）。
 *   2. **跨核共享内存的 cache 一致性完全没被验证过**。单核时两个任务共享
 *      一份 cache，不存在脏数据问题；S3 上两个核各有自己的 L1 data cache，
 *      一个核写进去的字，另一个核可能**永远读不到**（除非做同步）。
 *      LAYOUT 直投尤其危险：它投的就是结构体内存镜像，
 *      一个字节读错就是字段值错乱，而不是像 WIRE 那样解码失败。
 *
 * 所以本实验真正要回答的是两个问题：
 *
 *   Q1  真正的跨核并行，相比单核模拟，端到端 RTT 差多少？
 *   Q2  **不做 cache 同步会出什么事？做了之后是否彻底干净？**
 *       —— 这是本实验最有价值的部分。
 *
 * Q2 的做法：把 MRPC_S3_CACHE_SYNC 编译宏做成开关，
 * 同一份固件可以编出「开同步」和「关同步」两个版本，
 * 关掉的那版如果数据校验失败 / 响应配不上，就直接证明了一致性问题的存在。
 *
 * 硬件拓扑
 * --------
 *   core0：客户端任务（发起 RPC、计时）
 *   core1：服务端任务（处理请求、回响应）
 *
 *   两核通过一段**内部 SRAM** 里的共享内存槽位通信：
 *     方向 0：client → server
 *     方向 1：server → client
 *   每个方向 2 个缓冲（双缓冲），接收方持有视图期间发送方可写另一缓冲。
 *
 * cache 一致性的处理
 * ------------------
 * 内部 SRAM 在 S3 上是 cacheable 的（S3 有 32KB L1 data cache / 384KB L2，
 * 且两个核共享 L2 —— 这一点很关键，见下方 sync 注释）。
 *
 * 共享内存严格按 cache line（64 字节）对齐：
 *   - 每个槽位的大小取整到 64 的倍数 → memcpy 不会跨 line 边界产生假共享
 *   - 写侧：写完做 **writeback**（把脏行刷回 SRAM）
 *   - 读侧：读之前做 **invalidate**（丢掉本地可能过期的副本）
 *
 * 为什么用 cache line 而不是一个字节的标志位：
 *   共享内存里的「pending 计数」这类元数据如果和帧数据挤在同一条 line，
 *   两个核会互相把对方的写 invalidate 掉（假共享），性能直接崩掉。
 *   所以元数据单独放一块，按 line 对齐。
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

/* S3 有 data cache，需要显式做 cache 同步 */
#include "esp_cache.h"

#include "minirpc.h"
#include "minirpc_frame.h"
#include "minirpc_link.h"
#include "mrpc_service.h"
#include "minirpc.pb.h"
#include "bench_codec.h"

/*
 * nanopb 的 pb_ostream_t / pb_ostream_from_buffer 声明在 pb_encode.h 里，
 * 且它们是**不完全类型** —— 只 include minirpc.pb.h 是不够的，
 * 用到 stream 的 .c 必须显式 include <pb_encode.h>。
 */
#include <pb_encode.h>

/* ================================================================== 配置 */

#define E2E_ITERS_PER_METHOD 200u
#define E2E_METHOD_COUNT 7u
#define E2E_TOTAL (E2E_ITERS_PER_METHOD * E2E_METHOD_COUNT)
#define MICRO_ITERS 20000u

/* 故意用错布局哈希，强制协商降级为 WIRE */
#define FAKE_LAYOUT_HASH 0xDEADBEEFu

/* 任务绑核（platformio.ini 里可用 -D 覆盖） */
#ifndef MRPC_S3_CLIENT_CORE
#define MRPC_S3_CLIENT_CORE 0
#endif
#ifndef MRPC_S3_SERVER_CORE
#define MRPC_S3_SERVER_CORE 1
#endif

/* cache 同步开关：0 = 关（对照实验），1 = 开 */
#ifndef MRPC_S3_CACHE_SYNC
#define MRPC_S3_CACHE_SYNC 1
#endif

/* 耗时方法的模拟时长（毫秒）—— 与 C5 bench 保持一致，便于横向对比 */
/*
 * 慢方法的模拟耗时（毫秒）。
 *
 * scanStart / calibrate 故意睡这么久，用来验证：
 *   - 服务端任务阻塞时，客户端的超时/等待路径是否健壮；
 *   - 跨核共享内存链路在长延迟场景下不会丢帧。
 *
 * 300ms × 200 次 × 2 个方法 = 120 秒/阶段，太慢；
 * 实验跑批时在 platformio.ini 里降到 20ms（依然远超普通方法的 100µs 级）。
 */
#ifndef MRPC_S3_SLOW_MS
#define MRPC_S3_SLOW_MS 300u
#endif

/* S3 的 cache line 是 32 字节还是 64 字节？按 64 保守取（对齐到 64 更安全）。 */
#define CACHE_LINE 64u

/* ============================================================== 打印输出 */

static void out_write(const char *s, size_t n)
{
    /*
     * 日志通道：Serial。
     *
     * S3 这块板子**没有 USB-UART 桥**，Serial0 是物理 UART0（排针），
     * 电脑上根本收不到。所以主通道必须是 Serial（USB）。
     *
     * 同时写 Serial0（万一板子接了桥），并且在 setup 早期
     * 有一次「等枚举」的窗口 —— 见 setup()。
     */
#if defined(ARDUINO_USB_CDC_ON_BOOT) && ARDUINO_USB_CDC_ON_BOOT
    /*
     * 当前：ARDUINO_USB_MODE=1 -> Serial = HWCDCSerial（USB-Serial/JTAG，
     * VID 303A:1001）。这块板子只有 JTAG USB 口，原生 CDC（303A:1002）
     * 枚举不出来，所以不切。
     *
     * ★ 关键：**不要**用 availableForWrite() 当写入门槛。
     *   HWCDC::availableForWrite() 只看 tx ring buffer 空不空，
     *   与主机是否连接**完全无关** —— 主机没连上时它照样 > 0，
     *   但真正的坑是：某些情况下它为 0，用它当条件会把日志全丢掉
     *   （实测踩过：连口后抓到 0 字节）。
     *
     *   HWCDC::write() 在主机未连接时会把数据 flush 进 ring buffer，
     *   等主机连上来再发出去 —— 所以这里应该无条件写。
     */
    Serial.write((const uint8_t *)s, n);
#endif
    Serial0.write((const uint8_t *)s, n);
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

/* ============================================================== 结构体布局 */

static void print_layout(void)
{
    bench_print("\n[结构体布局 @ S3 32-bit / %u MHz]\n", (unsigned)ESP.getCpuFreqMHz());
    bench_print("  核绑定: client=core%d  server=core%d\n", (int)MRPC_S3_CLIENT_CORE,
                (int)MRPC_S3_SERVER_CORE);
    bench_print("  cache 同步: %s（MRPC_S3_CACHE_SYNC=%d）\n",
                MRPC_S3_CACHE_SYNC ? "开启" : "关闭（对照）", (int)MRPC_S3_CACHE_SYNC);
#if MRPC_ENABLE_ASYNC
    bench_print("  MRPC_ENABLE_ASYNC=%d  workers=%u  mq=%u  inflight/端点=%u  tx_depth=%u\n",
                (int)MRPC_ENABLE_ASYNC, (unsigned)MRPC_ASYNC_WORKERS,
                (unsigned)MRPC_ASYNC_MQ_DEPTH, (unsigned)MRPC_ASYNC_MAX_INFLIGHT,
                (unsigned)MRPC_ASYNC_TX_DEPTH);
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
    bench_print("  MRPC_ENABLE_ASYNC=0（异步池未启用）\n");
    bench_print("  sizeof(endpoint)=%u\n", (unsigned)sizeof(mrpc_endpoint));
#endif
}

/* ============================================================== 平台注入 */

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

static void calibrate(void)
{
    volatile uint32_t sink = 0u;
    const uint32_t spin = 400000u;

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
                (unsigned long long)(t1 - t0), (unsigned long long)(c0),
                (unsigned long long)(c1));
    bench_print("      周期计数器实际频率 = %.3f MHz（CPU 主频 %u MHz，比值 %.3f）\n",
                g_cycles_per_us, (unsigned)ESP.getCpuFreqMHz(),
                g_cycles_per_us / (double)ESP.getCpuFreqMHz());
}

/* ============================================================== 业务实现 */

static uint8_t g_led_on = 0u;
static uint32_t g_led_brightness = 0u;
static float g_motor_speed = 0.0f;

/*
 * 业务状态的互斥量。
 *
 * 注意：这份状态**只被服务端任务访问**（core1），客户端不碰，
 * 所以在本实验里它不会产生跨核竞争 —— 但保留互斥量是因为
 * 异步 job 池模式下同一方法的多个实例可能并发进入 impl。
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
    result->model = 0x5330001u; /* 'S3' + 0x0001 */
    memset(result->name, 0, sizeof(result->name));
    memcpy(result->name, "esp32-s3-minirpc", 16);
    result->temp = 42.5f;
    return MRPC_OK;
}

int mrpc_impl_Device_setLed(const minirpc_SetLedReq *args, minirpc_IntResult *result)
{
    state_lock();
    g_led_on = args->on ? 1u : 0u;
    g_led_brightness = args->brightness;
    state_unlock();

    result->code = (int32_t)g_led_brightness;
    return MRPC_OK;
}

int mrpc_impl_Device_scanStart(minirpc_IntResult *result)
{
    vTaskDelay(pdMS_TO_TICKS(MRPC_S3_SLOW_MS));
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
    vTaskDelay(pdMS_TO_TICKS(MRPC_S3_SLOW_MS));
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
 *
 * ── cache 一致性（本实验的核心）────────────────────────────────────────
 *
 * S3 的两个核各自有 L1 data cache，共享 L2。共享内存放在内部 SRAM 里，
 * 两个核都能 cache 它。**默认情况下写进 cache 的脏数据不会自动对另一个核可见**，
 * 必须显式同步，否则会读到旧值。
 *
 * 这里的做法：
 *   写侧（shm_send_frame）：写完槽位 → writeback（刷回 SRAM）
 *   读侧（shm_take_frame）：读之前 → invalidate（丢掉本地过期副本）
 *
 * S3 的 esp_cache_msync() 的两个方向：
 *   C2M（cache → memory，写回）：ESP_CACHE_MSYNC_FLAG_DIR_C2M
 *   M2C（memory → cache，失效）：ESP_CACHE_MSYNC_FLAG_DIR_M2C
 *
 * 注意 S3 的 L2 是**两个核共享**的，所以 writeback 后另一个核可能仍持有
 * 一条脏的 L1 副本 —— 因此读侧必须 invalidate，不能只靠写侧 writeback。
 *
 * 元数据（head/tail/pending）与帧数据分开放，并按 cache line 对齐：
 * 帧数据槽位大小取整到 CACHE_LINE 的倍数，避免假共享。
 */

/*
 * 每个方向的槽位数（双缓冲）。
 *
 * 默认 2 —— 写侧在读侧还没消费上一帧时，可以写另一个槽位。
 *
 * ★ 这也是「为什么关掉 cache 同步看起来仍然正确」的原因：
 *
 * 双缓冲轮转下，读核每次读的都是**新地址**（slot0、slot1 交替），
 * L1 必然 miss → 从共享的 L2 取到写核刚写入的最新值。
 * 于是即便不做显式 writeback/invalidate，数据照样是对的。
 *
 * 改成 1（单缓冲）后，读核每次读**同一地址**：
 * 第一次 miss 从 L2 取到值并缓存在本核 L1；
 * 写核随后写同一地址时，若本核 L1 仍持有旧副本且未被作废，
 * 读核下一次读就会命中 L1 的**旧数据** —— 脏数据暴露。
 * 单缓冲因此是「cache 同步是否真的必需」的**决定性对照组**。
 */
#ifndef SHM_BUF_COUNT
#define SHM_BUF_COUNT 2u
#endif

/* 槽位大小取整到 cache line 边界 —— 避免 memcpy 跨 line 造成假共享 */
#define SHM_SLOT_BYTES \
    ((sizeof(uint8_t[MRPC_MAX_FRAME_SIZE]) + CACHE_LINE - 1u) / CACHE_LINE * CACHE_LINE)

typedef struct {
    uint8_t buf[MRPC_MAX_FRAME_SIZE];
    uint16_t len;
    uint8_t pad[CACHE_LINE - 2u];
} shm_slot;

/*
 * ★ v3：计数彻底拆成「写侧独占」与「读侧独占」两条 cache line。
 *
 * 坑（实测踩过两次）：原来 head/tail/pending 挤在一条 line 里。
 * 第一次修法是按方向拆成 meta[2]（每方向一条）—— 但这只解决了
 * **方向之间**的伪共享，**同一方向内仍然是两个核共写同一条 line**：
 *
 *   写侧（dir）：写 head++、pending++
 *   读侧（1-dir）：写 pending--、tail++
 *
 * 读侧的 writeback 会把写侧刚提交的 head 覆盖成旧值
 * （读侧 L1 里那份 head 是它 invalidate 之前读到的快照），
 * 于是写指针被回退 → 帧被重复投递或丢失 → 双方计数错乱 → 死锁。
 *
 * 现在的做法：每个方向两条 line，各由一个核独占写。
 *   wmeta[dir].seq —— 单调递增的**写序号**，只有写侧改
 *   rmeta[dir].seq —— 单调递增的**读序号**，只有读侧改
 * 读侧判断有无帧 = rseq != wseq，彻底不需要 pending 计数。
 * 两条 line 谁也不写对方的，所以不存在互相覆盖。
 */
typedef struct {
    uint32_t seq; /* 单调递增写序号，仅写侧修改 */
    uint8_t pad[CACHE_LINE - 4u];
} shm_wmeta;

typedef struct {
    uint32_t seq; /* 单调递增读序号，仅读侧修改 */
    uint8_t pad[CACHE_LINE - 4u];
} shm_rmeta;

typedef struct {
    SemaphoreHandle_t mutex;

    /* 帧数据：按 cache line 对齐，与元数据隔离，避免假共享 */
    shm_slot slot[2][SHM_BUF_COUNT] __attribute__((aligned(CACHE_LINE)));

    shm_wmeta wmeta[2] __attribute__((aligned(CACHE_LINE)));
    shm_rmeta rmeta[2] __attribute__((aligned(CACHE_LINE)));
} shm_channel;

typedef struct {
    mrpc_link base;
    shm_channel *ch;
    uint8_t dir; /* 0 = client, 1 = server */
    uint16_t last_rx_payload_len;
    uint8_t last_rx_flags;
} shm_link;

static shm_channel g_ch;
static shm_link g_link_client;
static shm_link g_link_server;

/* ------------------------------------------------------- cache 同步封装 */

/*
 * 把一段内存的**脏数据写回** SRAM（写侧用）。
 */
static void shm_writeback(void *addr, size_t size)
{
#if MRPC_S3_CACHE_SYNC
    (void)esp_cache_msync(addr, size, ESP_CACHE_MSYNC_FLAG_DIR_C2M |
                                      ESP_CACHE_MSYNC_FLAG_TYPE_DATA);
#else
    (void)addr;
    (void)size;
#endif
}

/*
 * 把一段内存的**本地副本作废**（读侧用）。
 *
 * 这是必需的：即使写侧已经 writeback，本核的 L1 里可能还留着旧副本
 * （比如本核之前读过那块地址），另一个核的 writeback 不会自动让本核失效。
 */
static void shm_invalidate(void *addr, size_t size)
{
#if MRPC_S3_CACHE_SYNC
    (void)esp_cache_msync(addr, size, ESP_CACHE_MSYNC_FLAG_DIR_M2C |
                                      ESP_CACHE_MSYNC_FLAG_TYPE_DATA |
                                      ESP_CACHE_MSYNC_FLAG_INVALIDATE);
#else
    (void)addr;
    (void)size;
#endif
}

/* ------------------------------------------------------------ 链路实现 */

static int shm_send_frame(mrpc_link *link, const uint8_t *frame, uint16_t len)
{
    shm_link *sl = (shm_link *)link->user;
    shm_channel *ch = sl->ch;

    if (ch == NULL || len > MRPC_MAX_FRAME_SIZE) {
        return MRPC_ERR_NO_SPACE;
    }

    xSemaphoreTake(ch->mutex, portMAX_DELAY);

    uint32_t wseq = ch->wmeta[sl->dir].seq;

    /*
     * 槽位不能被覆盖：读侧还剩多少没消费。
     * rmeta[sl->dir].seq 由读侧独占写，这里只读 —— 必须先 invalidate，
     * 否则本核 L1 里那份是旧快照，会误判「满」。
     */
    for (int guard = 0; guard < 200; ++guard) {
        shm_invalidate(&ch->rmeta[sl->dir], CACHE_LINE);
        uint32_t rseq = ch->rmeta[sl->dir].seq;
        if ((wseq - rseq) < SHM_BUF_COUNT) {
            break;
        }
        /* 缓冲满：读侧还没消费上一帧，等它 */
        xSemaphoreGive(ch->mutex);
        vTaskDelay(pdMS_TO_TICKS(1));
        xSemaphoreTake(ch->mutex, portMAX_DELAY);
        wseq = ch->wmeta[sl->dir].seq;
    }

    shm_slot *s = &ch->slot[sl->dir][wseq % SHM_BUF_COUNT];
    memcpy(s->buf, frame, len);
    s->len = len;
    /*
     * ★ 写侧：整个槽位写回 SRAM，让另一个核能看到。
     *
     * 坑（实测踩过）：buf 大小 256 正好是 cache line 的整数倍，
     * 而 len 字段落在**下一条 line**（offset 256）。只 writeback
     * s->buf 的话，len 永远留在写侧 L1 里，读侧 invalidate 不到，
     * 另一个核会读到 len=0 的旧值 -> 帧长下溢 -> 服务端不产生响应
     * -> 客户端永久阻塞。必须连 len 一起同步。
     */
    shm_writeback(s, sizeof(shm_slot));

    /* 数据先落 SRAM，再发布序号 —— 顺序不能反 */
    wseq++;
    ch->wmeta[sl->dir].seq = wseq;
    shm_writeback(&ch->wmeta[sl->dir], CACHE_LINE);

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

    /*
     * ★ 读侧：只 invalidate **对方方向**的写序号那条 line。
     *
     * 读序号 rseq 是本核独占写的（就在本核内存里），
     * 但仍然要 invalidate 一次，防止本核之前读到的旧值残留在 L1。
     */
    shm_invalidate(&ch->wmeta[peer], CACHE_LINE);

    uint32_t rseq = ch->rmeta[peer].seq;
    uint32_t wseq = ch->wmeta[peer].seq;

    if (rseq == wseq) {
        /* 无新帧 */
        xSemaphoreGive(ch->mutex);
        return MRPC_ERR_TIMEOUT;
    }

    shm_slot *s = &ch->slot[peer][rseq % SHM_BUF_COUNT];

    /*
     * ★ 读侧：帧数据 + len 字段的本地副本都要作废，否则读到的是旧值。
     *
     * 同写侧的坑：len 在 buf 之后的另一条 cache line 上，
     * 只 invalidate s->buf 的话 len 会是脏的。
     */
    shm_invalidate(s, sizeof(shm_slot));

    out->frame = s->buf;
    out->frame_len = s->len;
    out->payload = s->buf + MRPC_FRAME_HEADER_SIZE;
    out->payload_len = (uint16_t)(s->len - MRPC_FRAME_HEADER_SIZE);
    sl->last_rx_payload_len = out->payload_len;
    /* 帧头 type 字节的 bit7 就是 LAYOUT 标志（见 minirpc_frame.h） */
    sl->last_rx_flags = (uint8_t)(s->buf[MRPC_OFF_TYPE] & MRPC_FRAME_FLAG_LAYOUT);

    /*
     * ★ 读序号**不能在这里推进**！
     *
     * 视图 out->frame 指向槽位内部，框架还要用它做 dispatch
     * （解码、执行 impl、发响应）。如果此时就把 rseq 推进，
     * 写侧会认为这个槽位已空闲，**在 dispatch 期间把它覆盖掉**，
     * 服务端读到的就是半新半旧的帧。
     *
     * 真正的归还动作在 shm_on_view_consumed() 里 ——
     * 那是框架 dispatch 完之后的回调，时机正确。
     */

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

    /*
     * ★ 帧已被框架消费完，现在才归还槽位：推进本方向的读序号。
     *
     * rmeta[peer] 由读侧（也就是本核）独占写，但**必须 writeback**：
     * 写侧（另一个核）要读它来判断缓冲是否满，它读之前只会
     * invalidate 自己的 L1 副本 —— 那只能作废本核的旧副本，
     * 不能把另一个核 L1 里尚未落 SRAM 的新值拉过来。
     * 不 writeback 的话，写侧永远读到旧的 rseq → 误判缓冲已满 → 死锁。
     */
    ch->rmeta[peer].seq++;
    shm_writeback(&ch->rmeta[peer], CACHE_LINE);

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
 * 返回值：1 = 取到并分发了一帧，0 = 当前没有可取的帧。
 * 服务端要靠它把队列里堆积的帧**一次排空**（见 server_task）。
 */
static int shm_pump(mrpc_endpoint *ep, mrpc_forward_table *fwd, uint32_t now_ms)
{
    mrpc_frame_view view;

    memset(&view, 0, sizeof(view));
    int got = 0;
    if (shm_take_frame(ep->link, &view) == MRPC_OK) {
        got = 1;
        (void)mrpc_endpoint_on_frame(ep, fwd, &view);
    }
    mrpc_endpoint_tick(ep, now_ms);
    return got;
}

/* ============================================================== 全局状态 */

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
    uint32_t rtt[E2E_TOTAL];     /* 端到端往返（周期） */
    uint32_t svc[E2E_TOTAL];     /* 服务端处理耗时（周期） */
    uint16_t resp_len[E2E_TOTAL]; /* 响应 payload 字节数 */
    uint8_t resp_flags[E2E_TOTAL];/* 响应帧的 LAYOUT 标志 */
    uint32_t n;      /* 客户端已完成的请求数 */
    uint32_t n_svc;  /* 服务端已处理的请求数 */
    uint32_t n_bad;  /* ★ 数据校验失败的次数（本实验的关键指标） */
} phase_ctx;

static phase_ctx g_ctx;

/*
 * ★ 响应投递回调（客户端端点）。
 *
 * 这是「响应确实到达且 req_id 配对成功」的**权威判据**。
 *
 * 之前用链路的 last_rx_payload_len 做校验有两个致命缺陷：
 *   1. 它是链路的全局状态，排空循环里消费多帧时会被**后面的帧覆盖**，
 *      校验的其实是最后一帧而不是本次请求的响应；
 *   2. 用「payload 长度 > 0」当合法性判据是错的 ——
 *      protobuf 编码会省略默认值字段，result.code=0 时
 *      响应 payload 合法地长度为 0。三个慢方法
 *      （scanStart / setSpeed / calibrate）全部误判为失败。
 *
 * 框架在收到属于本端点的 RESPONSE / ERROR 帧、
 * 并按 req_id 找回 mrpc_endpoint_track() 登记的上下文后，
 * 必定回调本函数 —— 走的是 pending 表分支（见 minirpc.c 的 RESPONSE 分支）。
 */
static volatile uint32_t g_resp_seen = 0;   /* 收到的响应帧计数 */
static volatile uint32_t g_resp_matched = 0;/* req_id 配对成功的计数 */
static volatile uint32_t g_resp_type_err = 0;/* 收到 ERROR 帧的计数 */
static volatile uint16_t g_resp_last_len = 0;
static volatile uint8_t g_resp_last_flags = 0;
static volatile uint32_t g_resp_content_bad = 0; /* 内容比对失败次数 */
static volatile uint16_t g_resp_bad_method = 0;  /* 最近一次内容出错的方法号 */

/*
 * ★★ 内容级校验（本实验的核心指标）★★
 *
 * 只查「长度对不对」是不够的 —— 关闭 cache 同步时，
 * 长度往往照样是对的（槽位结构没变），但**字段内容是脏的**。
 * 所以必须做**逐字节比对**：用期望值编出期望字节，与收到的 payload 比。
 *
 * 期望值怎么来？客户端知道自己发出去什么请求，因此能推出服务端该回什么：
 *   getInfo    → model=0x5330001, name="esp32-s3-minirpc", temp=42.5
 *   setLed     → code = 请求里的 brightness = 88
 *   scanStart  → code = 0
 *   scanGet    → count=3, ssid_hash = 0x12345678 ^ 请求的 code(=1)
 *   setSpeed   → code = 0
 *   getSpeed   → value = 之前 setSpeed 设的 12.5
 *   calibrate  → code = 0
 *
 * 两条路径分别处理：
 *   WIRE   → 调方法表的 m->encode 把期望结构体编成线格式字节，再 memcmp
 *   LAYOUT → payload 就是结构体内存镜像，直接 memcmp 结构体
 *
 * 期望值由 build_expected() 按 method_id 现算，存进 g_expect，
 * 回调里拿来比对（回调只知道 method_id）。
 */
static uint8_t g_expect[MRPC_MAX_FRAME_SIZE - MRPC_FRAME_HEADER_SIZE];
static uint16_t g_expect_len = 0;
static volatile bool g_expect_valid = false;

/* 客户端「上一次」setSpeed 设的值 —— getSpeed 的期望值依赖它 */
static float g_last_set_speed = 0.0f;
/* 客户端「上一次」setLed 设的亮度 —— setLed 的期望值依赖它 */
static uint32_t g_last_set_brightness = 0u;

static void on_client_response(mrpc_endpoint *ep, void *ctx, uint16_t method_id, uint16_t req_id,
                               mrpc_msg_type type, const uint8_t *payload, uint16_t payload_len)
{
    (void)ep;
    (void)ctx;
    (void)method_id;
    (void)req_id;

    g_resp_seen++;
    if (type == MRPC_MSG_RESPONSE) {
        g_resp_matched++;
    } else {
        g_resp_type_err++;
    }
    g_resp_last_len = payload_len;

    /*
     * ★ 内容级比对：收到的 payload 与期望字节逐字节比。
     *
     * 这是「跨核 cache 不一致」唯一能被抓到的判据 ——
     * 长度、req_id 配对在脏数据场景下往往**照样是对的**，
     * 只有字段内容会露出马脚。
     */
    if (type == MRPC_MSG_RESPONSE && g_expect_valid && payload != NULL) {
        if (payload_len != g_expect_len) {
            g_resp_content_bad++;
            g_resp_bad_method = method_id;
        } else if (memcmp(payload, g_expect, payload_len) != 0) {
            g_resp_content_bad++;
            g_resp_bad_method = method_id;
        }
    }
}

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

/* ---------------------------------------------------- 期望响应（内容校验） */

/*
 * 按方法算出「服务端应该返回的结构体」。
 * 返回 false 表示该方法没有可校验的返回结构体。
 */
static bool build_expected_struct(uint16_t mid, void *out, uint16_t cap)
{
    switch (mid) {
    case MRPC_MID_Device_getInfo: {
        if (cap < sizeof(minirpc_DeviceInfo)) {
            return false;
        }
        minirpc_DeviceInfo *r = (minirpc_DeviceInfo *)out;
        memset(r, 0, sizeof(*r));
        r->model = 0x5330001u;
        memcpy(r->name, "esp32-s3-minirpc", 16);
        r->temp = 42.5f;
        return true;
    }
    case MRPC_MID_Device_setLed: {
        if (cap < sizeof(minirpc_IntResult)) {
            return false;
        }
        minirpc_IntResult *r = (minirpc_IntResult *)out;
        r->code = (int32_t)g_last_set_brightness;
        return true;
    }
    case MRPC_MID_Device_scanStart: {
        if (cap < sizeof(minirpc_IntResult)) {
            return false;
        }
        ((minirpc_IntResult *)out)->code = 0;
        return true;
    }
    case MRPC_MID_Device_scanGet: {
        if (cap < sizeof(minirpc_ScanResult)) {
            return false;
        }
        minirpc_ScanResult *r = (minirpc_ScanResult *)out;
        r->count = 3u;
        r->ssid_hash = 0x12345678u ^ 1u; /* 请求里的 code = 1 */
        return true;
    }
    case MRPC_MID_Motor_setSpeed: {
        if (cap < sizeof(minirpc_IntResult)) {
            return false;
        }
        ((minirpc_IntResult *)out)->code = 0;
        return true;
    }
    case MRPC_MID_Motor_getSpeed: {
        if (cap < sizeof(minirpc_FloatValue)) {
            return false;
        }
        ((minirpc_FloatValue *)out)->value = g_last_set_speed;
        return true;
    }
    case MRPC_MID_Motor_calibrate: {
        if (cap < sizeof(minirpc_IntResult)) {
            return false;
        }
        ((minirpc_IntResult *)out)->code = 0;
        return true;
    }
    default:
        return false;
    }
}

/*
 * 构造「期望的响应 payload 字节」，供 on_response 逐字节比对。
 *
 * WIRE   → 调方法表的 m->encode 编码
 * LAYOUT → 直接拷贝结构体内存镜像
 */
static bool build_expected_payload(uint16_t mid, bool use_layout)
{
    union {
        minirpc_DeviceInfo a;
        minirpc_IntResult b;
        minirpc_ScanResult c;
        minirpc_FloatValue d;
    } u;
    uint8_t *out = (uint8_t *)&u;

    if (!build_expected_struct(mid, out, (uint16_t)sizeof(u))) {
        g_expect_valid = false;
        return false;
    }

    if (use_layout) {
        const mrpc_method_entry *m = mrpc_method_find(mid);
        uint16_t sz = (m != NULL) ? m->layout_ret_size : 0u;
        if (sz == 0u || sz > sizeof(g_expect)) {
            g_expect_valid = false;
            return false;
        }
        memcpy(g_expect, out, sz);
        g_expect_len = sz;
        g_expect_valid = true;
        return true;
    }

    /* WIRE：用方法表的 encode 编出期望线格式字节 */
    const mrpc_method_entry *m = mrpc_method_find(mid);
    if (m == NULL || m->encode == NULL) {
        g_expect_valid = false;
        return false;
    }
    uint16_t n = 0;
    if (m->encode(out, g_expect, (uint16_t)sizeof(g_expect), &n) != 0) {
        g_expect_valid = false;
        return false;
    }
    g_expect_len = n;
    g_expect_valid = true;
    return true;
}

/* ------------------------------------------------------------ 构造请求 */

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
        /*
         * ★ 必须把队列里的帧一次排空。
         *
         * 握手阶段往队列里留了若干 hello 帧；如果这里只 pump 一次，
         * 服务端消费到的是**握手遗留的旧帧**，真正的请求还排在后面，
         * 于是响应发不出去 -> 客户端永久阻塞在等响应。
         */
        uint32_t drain = 0;
        while (shm_pump(&g_ep_server, &g_fwd, (uint32_t)millis()) == 1) {
            /* 排空为止 */
            if (++drain > 64u) {
                break;
            }
        }
        uint32_t s1 = esp_cpu_get_cycle_count();

        if (ctx->n_svc < E2E_TOTAL) {
            ctx->svc[ctx->n_svc] = s1 - s0;
        }
        ctx->n_svc++;

        uint32_t done = 1u;
        /*
         * ★ 绝不能用 0 超时。
         *
         * 队列深度只有 1。若此刻客户端还没走到 xQueueReceive，
         * 非阻塞发送会**直接丢弃信号**，客户端就永久阻塞在等响应
         * —— 表现为「跑到第 N 次迭代突然停住，不再有任何输出」。
         *
         * 队列满说明上一轮响应还没被取走，等它即可（客户端一定会来取）。
         */
        (void)xQueueSend(g_q_rsp, &done, pdMS_TO_TICKS(1000));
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

            /*
             * ★ 先更新客户端侧的业务状态，再构造期望响应。
             *
             * setSpeed 的响应不依赖请求参数（code 固定 0），
             * 但 getSpeed 的响应依赖「上一次 setSpeed 设的值」；
             * setLed 的响应依赖「本次请求的 brightness」。
             */
            if (mid == MRPC_MID_Motor_setSpeed) {
                g_last_set_speed = 12.5f;
            } else if (mid == MRPC_MID_Device_setLed) {
                g_last_set_brightness = 88u;
            }

            /* 构造期望响应字节（内容级校验用） */
            (void)build_expected_payload(mid, ctx->use_layout);

            uint16_t req_id = mrpc_endpoint_alloc_req_id(&g_ep_client);
            (void)mrpc_endpoint_track(&g_ep_client, req_id, (void *)(uintptr_t)(i + 1u));

            size_t n = mrpc_frame_build_ex(frame, sizeof(frame), mid, req_id, MRPC_MSG_REQUEST,
                                           flags, payload, plen);

            /* ---- 计时开始：发出请求 ---- */
            uint32_t t0 = esp_cpu_get_cycle_count();
            int rc = shm_send_frame(&g_link_client.base, frame, (uint16_t)n);
            uint32_t sig = 1u;
            /*
             * 同 server 侧的响应信号：不能用 0 超时。
             * 队列深度 1，满了说明服务端还在处理上一轮，等它即可。
             */
            (void)xQueueSend(g_q_req, &sig, pdMS_TO_TICKS(1000));
            if (rc == MRPC_OK) {
                (void)xQueueReceive(g_q_rsp, &sig, portMAX_DELAY);
            }
            uint32_t t1 = esp_cpu_get_cycle_count();
            /* ---- 计时结束：收到响应 ---- */

            if (idx < E2E_TOTAL) {
                ctx->rtt[idx] = t1 - t0;
            }

            /* 消费响应帧（走框架的 RESPONSE 分发路径，配对 req_id） */
            /* 同 server：把队列里的响应帧一次排空 */
            /*
             * ★ 快照必须在排空**之前**取。
             *
             * on_response 回调是在 shm_pump() 里同步触发的，
             * 排空结束后再取快照就永远是「没变化」了。
             */
            uint32_t seen_before = g_resp_seen;
            uint32_t matched_before = g_resp_matched;
            uint32_t content_bad_before = g_resp_content_bad;

            uint32_t drain = 0;
            while (shm_pump(&g_ep_client, NULL, (uint32_t)millis()) == 1) {
                /* 排空为止 */
                if (++drain > 64u) {
                    break;
                }
            }

            /*
             * ★ 数据校验（本实验的关键）。
             *
             * 判据分三层：
             *  1) 响应到达 + req_id 配对成功 → 由 on_response 回调计数保证；
             *  2) 载荷长度符合该方法的返回结构体 → LAYOUT 路径要求严格相等，
             *     WIRE（protobuf）路径允许为 0（默认值被省略是合法的）；
             *  3) ★ 内容逐字节相等 → 由 on_response 回调里的 memcmp 保证。
             *     这一层才是「跨核 cache 脏数据」唯一能露出的地方 ——
             *     脏数据场景下长度和 req_id 往往照样是对的。
             */
            {
                /* 排空循环里消费了响应帧，回调此时已经跑完 */
                bool got_rsp = (g_resp_seen != seen_before) && (g_resp_matched != matched_before);
                bool content_ok = (g_resp_content_bad == content_bad_before);

                uint16_t exp_len = 0;
                if (mid == MRPC_MID_Device_getInfo) {
                    exp_len = (uint16_t)sizeof(minirpc_DeviceInfo);
                } else if (mid == MRPC_MID_Device_scanGet) {
                    exp_len = (uint16_t)sizeof(minirpc_ScanResult);
                } else if (mid == MRPC_MID_Motor_getSpeed) {
                    exp_len = (uint16_t)sizeof(minirpc_FloatValue);
                } else {
                    exp_len = (uint16_t)sizeof(minirpc_IntResult);
                }

                /* LAYOUT 路径下响应长度必须严格等于结构体大小 */
                bool len_ok;
                if (ctx->use_layout) {
                    len_ok = (g_resp_last_len == exp_len);
                } else {
                    /*
                     * WIRE 路径：protobuf 编码省略默认值字段，
                     * 长度为 0 是合法的（比如 result.code == 0）。
                     * 真正的合法性判据是「响应到达且 req_id 配对成功」。
                     */
                    len_ok = true;
                }

                bool flag_ok;
                if (ctx->use_layout) {
                    flag_ok = (g_link_client.last_rx_flags & MRPC_FRAME_FLAG_LAYOUT) != 0u;
                } else {
                    flag_ok = (g_link_client.last_rx_flags & MRPC_FRAME_FLAG_LAYOUT) == 0u;
                }

                if (!got_rsp || !len_ok || !flag_ok || !content_ok) {
                    ctx->n_bad++;
                }
            }

            if (idx < E2E_TOTAL) {
                /* 载荷长度取回调记录的（准确对应当次响应） */
                ctx->resp_len[idx] = g_resp_last_len;
                ctx->resp_flags[idx] = (uint8_t)(g_link_client.last_rx_flags &
                                                MRPC_FRAME_FLAG_LAYOUT);
            }
            idx++;
        }
    }

    ctx->n = idx;
    g_server_run = false;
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
    memset(g_ch.wmeta, 0, sizeof(g_ch.wmeta));
    memset(g_ch.rmeta, 0, sizeof(g_ch.rmeta));
    shm_writeback(g_ch.slot, sizeof(g_ch.slot));
    shm_writeback(g_ch.wmeta, sizeof(g_ch.wmeta));
    shm_writeback(g_ch.rmeta, sizeof(g_ch.rmeta));
    xSemaphoreGive(g_ch.mutex);
}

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

    uint32_t client_hash = use_layout ? MRPC_LAYOUT_HASH : FAKE_LAYOUT_HASH;
    mrpc_endpoint_init_ex(&g_ep_client, "client", &g_link_client.base, &g_link_ops, client_hash);
    mrpc_endpoint_init_ex(&g_ep_server, "server", &g_link_server.base, &g_link_ops,
                          MRPC_LAYOUT_HASH);

    /* 挂响应回调（数据校验的权威判据）并清零计数 */
    g_ep_client.on_response = on_client_response;
    g_resp_seen = 0u;
    g_resp_content_bad = 0u;
    g_resp_bad_method = 0u;
    g_resp_matched = 0u;
    g_resp_type_err = 0u;
    g_resp_last_len = 0u;

    do_handshake();

    /*
     * ★ 握手结束后把队列里残留的 hello 帧排空。
     *
     * 握手是双向的，双方各发若干 hello，这些帧留在队列里没被消费。
     * 阶段测试开始后，服务端会先读到这些**旧的 hello 帧**，
     * 真正的请求排在后面 —— 表现就是「服务端处理数不对」，
     * 或者响应发错 req_id，客户端配对失败。
     */
    while (shm_pump(&g_ep_client, NULL, (uint32_t)millis()) == 1) {
    }
    while (shm_pump(&g_ep_server, &g_fwd, (uint32_t)millis()) == 1) {
    }

    bench_print("协商结果: client.negotiated=%u client.layout_ok=%u | server.negotiated=%u "
                "server.layout_ok=%u\n",
                g_ep_client.neg.negotiated, g_ep_client.neg.layout_ok,
                g_ep_server.neg.negotiated, g_ep_server.neg.layout_ok);
    bench_print("         client.peer_caps=0x%02X server.peer_caps=0x%02X | "
                "client.hash=0x%08X server.hash=0x%08X\n",
                g_ep_client.neg.peer_caps, g_ep_server.neg.peer_caps,
                (unsigned)g_ep_client.neg.local_layout_hash,
                (unsigned)g_ep_server.neg.local_layout_hash);

    if (use_layout && (g_ep_client.neg.layout_ok == 0u || g_ep_server.neg.layout_ok == 0u)) {
        bench_print("!! 异常：LAYOUT 阶段协商未通过，数据无效\n");
    }
    if (!use_layout && (g_ep_client.neg.layout_ok != 0u || g_ep_server.neg.layout_ok != 0u)) {
        bench_print("!! 异常：WIRE 阶段协商未降级，数据无效\n");
    }

    g_server_run = true;
    g_client_done = false;
    g_server_exited = false;

    /*
     * ★ 双核绑定：客户端钉在 core0，服务端钉在 core1。
     *
     * 用 xTaskCreatePinnedToCore 而不是 xTaskCreate —— 后者只保证
     * 「任务创建时在哪个核」，不保证运行期不迁移；绑核后两个任务
     * 真正并行执行，跨核通信才是真跨核。
     *
     * 栈给到 12288：xtensa 的栈溢出检查（xtensa_context.S）比 RISC-V 严格，
     * 6144 会直接触发崩溃重启（实测 Saved PC 落在 xtensa_context.S:19x）。
     * 客户端任务栈上有 payload[244] + frame[256] 两个大数组。
     */
    xTaskCreatePinnedToCore(client_task, "mrpc_cli", 12288, &g_ctx, 3, NULL, MRPC_S3_CLIENT_CORE);
    xTaskCreatePinnedToCore(server_task, "mrpc_srv", 12288, &g_ctx, 2, NULL, MRPC_S3_SERVER_CORE);

    while (!g_client_done) {
        delay(1);
    }

    g_server_run = false;
    while (!g_server_exited) {
        delay(1);
    }
    delay(5);

    bench_print("请求总数 %u，服务端已处理 %u\n", g_ctx.n, g_ctx.n_svc);
    bench_print("  响应到达 %u，配对成功 %u，ERROR 帧 %u，内容比对失败 %u\n",
                (unsigned)g_resp_seen, (unsigned)g_resp_matched, (unsigned)g_resp_type_err,
                (unsigned)g_resp_content_bad);
    if (g_ctx.n_bad > 0u) {
        bench_print("!! 数据校验失败 %u 次 —— %s\n", g_ctx.n_bad,
                    MRPC_S3_CACHE_SYNC ? "开了 cache 同步仍出错，说明还有别的问题"
                                        : "符合预期：未做 cache 同步导致跨核读到脏数据");
    } else {
        bench_print("数据校验全部通过（0 失败）\n");
    }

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

/* ============================================================== setup/loop */

static void run_all(void)
{
    calibrate();
    run_phase(false, "A：WIRE（布局哈希不一致 → 协商自动降级）");
    run_phase(true, "B：LAYOUT（布局哈希一致 → 协商通过，直投生效）");
}

void setup()
{
    Serial.begin(115200);
    Serial0.begin(115200);

    /*
     * 等 USB CDC 枚举完成。
     *
     * 没有这一步的话，开头几行日志会全丢 —— 因为固件起来时
     * 主机还没打开 CDC 口，availableForWrite()==0 直接跳过。
     * 等到口可用再开始打，串口监视器才能拿到完整的启动横幅。
     */
#if defined(ARDUINO_USB_CDC_ON_BOOT) && ARDUINO_USB_CDC_ON_BOOT
    {
        /*
         * 等 USB-Serial/JTAG 主机开口。
         *
         * ★ 判据用 HWCDC::isConnected()，不能用 availableForWrite()。
         *   availableForWrite() 只反映 tx ring buffer 余量，与主机是否
         *   连接无关；而 USBCDC::availableForWrite() 才是「已连接」语义
         *   （内部检查 tud_cdc_n_connected()）。两个通道的语义相反，
         *   混用会导致「等不到」或「日志被丢」。
         *
         * 加 10 秒超时兜底：没插线时不能把板子卡死在这。
         */
        uint32_t wait_start = millis();
        while (!HWCDC::isConnected() && (millis() - wait_start) < 10000u) {
            delay(50);
        }
        delay(200);
    }
#endif

    bench_print("\n===========================================================\n");
    bench_print(" minirpc 实测 @ ESP32-S3  (Xtensa 双核 @ %u MHz)\n",
                (unsigned)ESP.getCpuFreqMHz());
    bench_print(" client=core%d  server=core%d  cache 同步=%s\n", (int)MRPC_S3_CLIENT_CORE,
                (int)MRPC_S3_SERVER_CORE, MRPC_S3_CACHE_SYNC ? "开" : "关");
    bench_print("===========================================================\n");
    print_layout();

    g_ch.mutex = xSemaphoreCreateMutex();
    g_q_req = xQueueCreate(1, sizeof(uint32_t));
    g_q_rsp = xQueueCreate(1, sizeof(uint32_t));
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
}

void loop()
{
    delay(5000);
    /*
     * 等主机开口再重跑。
     *
     * USB CDC 未连接时 write() 会直接丢弃数据（USBCDC::write 内部检查
     * tud_cdc_n_connected()），所以每轮跑之前先确认主机在听，
     * 否则这一轮的日志全丢。
     */
#if defined(ARDUINO_USB_CDC_ON_BOOT) && ARDUINO_USB_CDC_ON_BOOT
    {
        /*
         * 等主机开口再重跑。
         *
         * HWCDC 主机没开口时 write() 会把数据留在 ring buffer 里，
         * 但保险起见每轮跑之前先确认主机在听，否则这一轮可能整轮丢失。
         */
        uint32_t wait_start = millis();
        while (!HWCDC::isConnected() && (millis() - wait_start) < 10000u) {
            delay(50);
        }
    }
#endif
    bench_print("\n<<< 重跑一轮 >>>\n");
    run_all();
}
