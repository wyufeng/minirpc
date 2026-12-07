/*
 * minirpc - WIRE vs LAYOUT 编解码基准实现（平台无关）
 *
 * 见 bench_codec.h 的测量口径说明。
 */

#include "bench_codec.h"

#include <string.h>

/*
 * 防止编译器把编解码结果当成无用代码优化掉。
 * 每次循环把结果的一个字节异或进来，循环结束后读一次。
 */
static volatile uint32_t g_sink;

#define BENCH_MAX_BUF 512u

/*
 * 对齐缓冲区。
 *
 * 为什么要强制 8 字节对齐：
 *   args_buf 会被 nanopb 的 pb_decode() 直接当作结构体指针写入，
 *   结构体里含 float / uint32_t 成员（minirpc_DeviceInfo.temp、
 *   minirpc_FloatValue.value 等），RISC-V 上未对齐访问会直接 trap。
 *   框架自身在 src/minirpc.c 里用同样的 union 技巧规避，本文件保持一致。
 */
typedef union {
    uint64_t align_;
    uint8_t bytes_[BENCH_MAX_BUF];
} bench_buf_t;

static void bench_finish(uint64_t cycles, uint64_t iters, const bench_platform_t *pf,
                         uint32_t wire_bytes, uint32_t layout_bytes, bench_result *out)
{
    memset(out, 0, sizeof(*out));
    out->iters = iters;
    out->cycles_total = cycles;
    out->wire_bytes = wire_bytes;
    out->layout_bytes = layout_bytes;
    out->us_per_op = (iters > 0) ? pf->cycles_to_us(cycles) / (double)iters : 0.0;
    out->ns_per_op = out->us_per_op * 1000.0;
    out->ops_per_sec = (out->us_per_op > 0.0) ? (1e6 / out->us_per_op) : 0.0;
    out->ok = 1;
}

void bench_run_wire(const bench_case *c, uint64_t iters, const bench_platform_t *pf,
                    bench_result *out)
{
    bench_buf_t wire_buf;
    bench_buf_t args_buf;
    uint16_t out_len = 0;
    uint32_t wire_bytes = 0;

    if (c == NULL || pf == NULL) {
        if (out != NULL) {
            memset(out, 0, sizeof(*out));
        }
        return;
    }

    /*
     * 预热：把编解码路径的指令与数据都拉进 cache，
     * 否则首轮开销会被误读成「编解码很慢」。
     */
    for (int i = 0; i < 64; ++i) {
        if (c->decode != NULL && c->wire_args != NULL) {
            (void)c->decode(c->wire_args, c->wire_args_len, args_buf.bytes_);
        }
        if (c->encode != NULL) {
            (void)c->encode(c->ret, wire_buf.bytes_, (uint16_t)sizeof(wire_buf.bytes_), &out_len);
        }
    }

    uint64_t t0 = pf->now_cycles();

    for (uint64_t i = 0; i < iters; ++i) {
        if (c->decode != NULL && c->wire_args != NULL) {
            (void)c->decode(c->wire_args, c->wire_args_len, args_buf.bytes_);
        }
        if (c->encode != NULL) {
            (void)c->encode(c->ret, wire_buf.bytes_, (uint16_t)sizeof(wire_buf.bytes_), &out_len);
        }
        g_sink ^= wire_buf.bytes_[0];
    }

    uint64_t t1 = pf->now_cycles();

    wire_bytes = (uint32_t)c->wire_args_len + (uint32_t)out_len;
    bench_finish(t1 - t0, iters, pf, wire_bytes, 0, out);
}

void bench_run_layout(const bench_case *c, uint64_t iters, const bench_platform_t *pf,
                       bench_result *out)
{
    bench_buf_t img_buf;
    bench_buf_t args_buf;
    uint32_t layout_bytes = 0;

    if (c == NULL || pf == NULL) {
        if (out != NULL) {
            memset(out, 0, sizeof(*out));
        }
        return;
    }

    /* 预热 */
    for (int i = 0; i < 64; ++i) {
        if (c->args_img != NULL && c->layout_args_size > 0) {
            memcpy(args_buf.bytes_, c->args_img, c->layout_args_size);
        }
        if (c->ret != NULL && c->layout_ret_size > 0) {
            memcpy(img_buf.bytes_, c->ret, c->layout_ret_size);
        }
    }

    uint64_t t0 = pf->now_cycles();

    for (uint64_t i = 0; i < iters; ++i) {
        if (c->args_img != NULL && c->layout_args_size > 0) {
            memcpy(args_buf.bytes_, c->args_img, c->layout_args_size);
        }
        if (c->ret != NULL && c->layout_ret_size > 0) {
            memcpy(img_buf.bytes_, c->ret, c->layout_ret_size);
        }
        g_sink ^= img_buf.bytes_[0];
    }

    uint64_t t1 = pf->now_cycles();

    layout_bytes = (uint32_t)c->layout_args_size + (uint32_t)c->layout_ret_size;
    bench_finish(t1 - t0, iters, pf, 0, layout_bytes, out);
}

double bench_compare(const bench_case *cases, size_t n_cases, uint64_t iters,
                     const bench_platform_t *pf)
{
    if (cases == NULL || pf == NULL || n_cases == 0) {
        return 0.0;
    }

    pf->print("\n%-16s %12s %12s %10s %10s %10s\n", "method", "WIRE ns/op", "LAYOUT ns/op",
              "speedup", "wire B", "layout B");
    pf->print("----------------------------------------------------------------------\n");

    double total_wire_us = 0.0;
    double total_layout_us = 0.0;

    for (size_t i = 0; i < n_cases; ++i) {
        bench_result w;
        bench_result l;

        bench_run_wire(&cases[i], iters, pf, &w);
        bench_run_layout(&cases[i], iters, pf, &l);

        double speedup = (l.us_per_op > 0.0) ? (w.us_per_op / l.us_per_op) : 0.0;

        pf->print("%-16s %12.1f %12.1f %9.2fx %10u %10u\n", cases[i].name, w.ns_per_op,
                  l.ns_per_op, speedup, w.wire_bytes, l.layout_bytes);

        total_wire_us += w.us_per_op;
        total_layout_us += l.us_per_op;
    }

    pf->print("----------------------------------------------------------------------\n");

    double overall = (total_layout_us > 0.0) ? (total_wire_us / total_layout_us) : 0.0;
    pf->print("合计: WIRE %.1f ns/op  vs  LAYOUT %.1f ns/op  →  整体加速 %.2fx\n",
              total_wire_us * 1000.0 / (double)n_cases, total_layout_us * 1000.0 / (double)n_cases,
              overall);

    return overall;
}
