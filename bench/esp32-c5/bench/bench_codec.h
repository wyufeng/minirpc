/*
 * minirpc - WIRE vs LAYOUT 编解码基准（平台无关核心）
 *
 * 目的
 *   回答「核间通信的序列化损耗到底有多大」这个问题。
 *
 * 测量口径（决定数字是否有意义）
 *   测的是**一次请求-响应里服务端热路径的编解码成本**，
 *   即 mrpc_dispatch_request() 里 decode_args() + encode_result() 这一段：
 *
 *     WIRE  : decode(wire_bytes) → 结构体 ； encode(结构体) → wire_bytes
 *     LAYOUT: memcpy(结构体镜像 → 结构体) ； memcpy(结构体 → 结构体镜像)
 *
 *   两者处理**同一个消息结构体、同样数量的字段**，
 *   唯一差别是「逐字段序列化」还是「整块内存直投」。
 *   所以两者的差值就是序列化本身的开销。
 *
 *   刻意**不含**帧构建、CRC16、链路搬运、线程调度：
 *   那些与编码方式无关的固定开销混进来，会把差异淹没成噪声。
 *   端到端层面的影响由另一组测试（双线程跨核模拟）单独衡量。
 *
 * 其他要点
 *   - 用 CPU 周期数计时，不用 wall clock：纳秒级编解码在毫秒级时基下会被量化误差吃掉。
 *   - 先预热再计时，避免首次调用的 cache miss / 分支预测惩罚计入。
 *   - 同时报告**字节数**：LAYOUT 传固定大小的结构体镜像，
 *     WIRE 传变长线格式（含字符串的消息尤其悬殊），字节数直接决定链路吞吐。
 */

#ifndef MINIRPC_BENCH_CODEC_H
#define MINIRPC_BENCH_CODEC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------ 平台注入 */

typedef struct {
    /* 取当前 CPU 周期数（越大越快） */
    uint64_t (*now_cycles)(void);
    /* 周期数 → 微秒 */
    double (*cycles_to_us)(uint64_t cycles);
    /* 输出一行文本 */
    void (*print)(const char *fmt, ...);
} bench_platform_t;

/* ------------------------------------------------------------ 用例描述 */

/*
 * 一个被测方法。
 *
 * WIRE 走方法表里的 decode/encode 函数；
 * LAYOUT 走等长 memcpy（结构体内存镜像直投）。
 */
typedef struct {
    const char *name; /* 方法名，用于打印 */
    uint16_t method_id;

    /* WIRE 编解码（取自 mrpc_method_entry：decode=请求参数，encode=响应） */
    int (*encode)(const void *result, uint8_t *buf, uint16_t cap, uint16_t *out_len);
    int (*decode)(const uint8_t *buf, uint16_t len, void *args);

    /* LAYOUT 直投字节数（= 结构体大小） */
    uint16_t layout_args_size;
    uint16_t layout_ret_size;

    /*
     * 测试数据（bench 只读，不改）：
     *   wire_args  —— 请求参数的线格式字节，供 WIRE 路径解码
     *   args_img   —— 请求参数的结构体内存镜像，供 LAYOUT 路径直接投送
     *   ret        —— 响应参数的结构体，两条路径的编码源
     */
    const uint8_t *wire_args;
    uint16_t wire_args_len;
    const void *args_img;
    const void *ret;
} bench_case;

/* ------------------------------------------------------------ 测量结果 */

typedef struct {
    uint64_t iters;        /* 迭代次数 */
    uint64_t cycles_total; /* 总周期数 */
    uint32_t wire_bytes;   /* WIRE 线格式字节数（请求+响应） */
    uint32_t layout_bytes; /* LAYOUT 直投字节数（请求+响应） */
    double us_per_op;      /* 每次调用耗时（微秒） */
    double ns_per_op;      /* 每次调用耗时（纳秒） */
    double ops_per_sec;    /* 每秒操作数 */
    int ok;                /* 0 = 数据校验失败 */
} bench_result;

/* ------------------------------------------------------------ 接口 */

/* 测单个用例的 WIRE 编解码耗时（decode 请求 + encode 响应）。 */
void bench_run_wire(const bench_case *c, uint64_t iters, const bench_platform_t *pf,
                    bench_result *out);

/* 测单个用例的 LAYOUT 直投耗时（等价 memcpy）。 */
void bench_run_layout(const bench_case *c, uint64_t iters, const bench_platform_t *pf,
                       bench_result *out);

/*
 * 跑一组用例的 WIRE vs LAYOUT 对比，打印对比表。
 * 返回整体加速比（WIRE 总用时 / LAYOUT 总用时），>1 表示 LAYOUT 更快。
 */
double bench_compare(const bench_case *cases, size_t n_cases, uint64_t iters,
                     const bench_platform_t *pf);

#ifdef __cplusplus
}
#endif

#endif /* MINIRPC_BENCH_CODEC_H */
