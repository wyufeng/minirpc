/*
 * minirpc - 核心运行时安全回归测试（S-3）
 *
 * 缺陷 S-3：解码暂存区只有 MRPC_MAX_FRAME_SIZE - MRPC_FRAME_HEADER_SIZE（244）字节，
 * 而生成代码的 decode 回调按 **消息结构体的大小** 清零（memset(args, 0, sizeof(T))），
 * 两者毫无关系。只要有一个方法的请求/响应结构体超过暂存区容量，
 * 解码就会写穿栈（ASAN: stack-buffer-overflow WRITE of size 512）。
 *
 * 本测试构造三个方法：
 *   - 正常方法：结构体 8 字节，走完整流程
 *   - 大请求方法：请求结构体 512 字节（> MRPC_MAX_STRUCT_SIZE）
 *   - 大响应方法：响应结构体 512 字节
 * 断言：超限方法被拒绝（回 MRPC_ERR_NO_SPACE 错误帧），
 * 且 decode 回调**根本没被调用**，栈不被写穿。
 *
 * 编译：
 *   gcc -std=c99 -Wall -Wextra -Iinclude tests/test_runtime_safety.c \
 *       src/minirpc.c src/minirpc_frame.c src/minirpc_link.c -o test_runtime_safety
 *
 * 建议配合 ASAN 运行：
 *   gcc -std=c99 -g -fsanitize=address,undefined ...
 */

#include "minirpc.h"

#include <stdio.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, fmt, ...)                                     \
    do                                                            \
    {                                                             \
        if (cond)                                                 \
        {                                                         \
            g_pass++;                                             \
        }                                                         \
        else                                                      \
        {                                                         \
            g_fail++;                                             \
            printf("  [FAIL] " fmt "\n", ##__VA_ARGS__);         \
        }                                                         \
    } while (0)

/* ------------------------------------------------------------ 测试用方法表 */

/* 正常方法：8 字节请求 */
typedef struct {
    uint32_t value;
} small_req;

/* 超限方法：512 字节请求 / 响应（模拟 char buf[512] 字段） */
typedef struct {
    char blob[512];
} big_msg;

static int g_big_decode_called = 0;
static int g_small_impl_called = 0;
static int g_big_impl_called = 0;

static int small_decode(const uint8_t *buf, uint16_t len, void *args)
{
    /* 与生成代码同形：按结构体大小清零 */
    memset(args, 0, sizeof(small_req));
    if (len >= sizeof(small_req)) {
        memcpy(args, buf, sizeof(small_req));
    }
    return 0;
}

static int small_encode(const void *result, uint8_t *buf, uint16_t cap, uint16_t *out_len)
{
    (void)result;
    if (cap < sizeof(small_req)) {
        return -1;
    }
    memcpy(buf, result, sizeof(small_req));
    *out_len = (uint16_t)sizeof(small_req);
    return 0;
}

static int small_impl(const void *args, void *result)
{
    (void)args;
    g_small_impl_called++;
    if (result != NULL) {
        memset(result, 0, sizeof(small_req));
    }
    return MRPC_OK;
}

/* 危险回调：若框架真的调用它，就会往 512 字节处写 —— 越界 */
static int big_decode(const uint8_t *buf, uint16_t len, void *args)
{
    (void)buf;
    (void)len;
    g_big_decode_called++;
    memset(args, 0, sizeof(big_msg)); /* ← 早期版本在这里踩烂栈 */
    return 0;
}

static int big_impl(const void *args, void *result)
{
    (void)args;
    (void)result;
    g_big_impl_called++;
    return MRPC_OK;
}

#define MID_SMALL 1u
#define MID_BIG_REQ 2u
#define MID_BIG_RET 3u

const mrpc_method_entry mrpc_methods[] = {
    {
        MID_SMALL, "T", "small",
        (uint16_t)sizeof(small_req), (uint16_t)sizeof(small_req), 0u, 1u,
        small_decode, small_encode,
        (uint16_t)sizeof(small_req), (uint16_t)sizeof(small_req),
        small_impl
    },
    {
        MID_BIG_REQ, "T", "bigReq",
        (uint16_t)sizeof(big_msg), 0u, 0u, 0u,
        big_decode, NULL,
        (uint16_t)sizeof(big_msg), 0u,
        big_impl
    },
    {
        MID_BIG_RET, "T", "bigRet",
        0u, (uint16_t)sizeof(big_msg), 0u, 0u,
        NULL, NULL,
        0u, (uint16_t)sizeof(big_msg),
        big_impl
    },
};

const uint16_t mrpc_method_count = (uint16_t)(sizeof(mrpc_methods) / sizeof(mrpc_methods[0]));

const mrpc_method_entry *mrpc_method_find(uint16_t method_id)
{
    for (uint16_t i = 0; i < mrpc_method_count; ++i) {
        if (mrpc_methods[i].method_id == method_id) {
            return &mrpc_methods[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------ 测试链路 */

typedef struct {
    uint8_t tx[MRPC_MAX_FRAME_SIZE];
    uint16_t tx_len;
    int tx_count;
} test_link;

static int test_send_frame(mrpc_link *link, const uint8_t *frame, uint16_t len)
{
    test_link *tl = (test_link *)link->user;
    if (len > sizeof(tl->tx)) {
        return MRPC_ERR_DISPATCH;
    }
    memcpy(tl->tx, frame, len);
    tl->tx_len = len;
    tl->tx_count++;
    return MRPC_OK;
}

static int test_recv_frame_view(mrpc_link *link, mrpc_frame_view *out)
{
    (void)link;
    memset(out, 0, sizeof(*out));
    return MRPC_ERR_TIMEOUT;
}

static const mrpc_link_ops TEST_OPS = {
    test_send_frame,
    test_recv_frame_view,
    NULL,
    NULL
};

/* 从收到的帧里取出错误码（ERROR 帧的 payload 前 2 字节，小端有符号） */
static int sent_error_code(const test_link *tl)
{
    mrpc_msg_type type;
    uint16_t mid = 0, rid = 0, plen = 0;
    if (!mrpc_frame_parse_header(tl->tx, &type, &mid, &rid, &plen)) {
        return 0x7FFF; /* 不是合法帧 */
    }
    if (type != MRPC_MSG_ERROR || plen < 2) {
        return 0x7FFF;
    }
    int code = (int)(int16_t)((uint16_t)tl->tx[MRPC_FRAME_HEADER_SIZE] |
                              ((uint16_t)tl->tx[MRPC_FRAME_HEADER_SIZE + 1] << 8));
    return code;
}

/* ------------------------------------------------------------ 用例 */

static void test_normal_method(void)
{
    printf("\n=== 用例 1：正常方法走完整流程 ===\n");

    test_link tl;
    memset(&tl, 0, sizeof(tl));
    mrpc_link link;
    link.user = &tl;

    mrpc_endpoint ep;
    mrpc_endpoint_init(&ep, "test", &link, &TEST_OPS);

    uint8_t payload[8];
    memset(payload, 0x11, sizeof(payload));

    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build(frame, sizeof(frame), MID_SMALL, 7u, MRPC_MSG_REQUEST, payload,
                                (uint16_t)sizeof(payload));
    CHECK(n > 0, "应能组出请求帧");

    g_small_impl_called = 0;
    int rc = mrpc_dispatch(&ep, NULL, frame, (uint16_t)n);
    CHECK(rc == MRPC_OK, "分发应成功，得到 %d", rc);
    CHECK(g_small_impl_called == 1, "实现应被调用一次，得到 %d", g_small_impl_called);
    CHECK(tl.tx_count == 1, "应回一帧响应，得到 %d", tl.tx_count);

    mrpc_msg_type type;
    uint16_t mid = 0, rid = 0, plen = 0;
    CHECK(mrpc_frame_parse_header(tl.tx, &type, &mid, &rid, &plen) == 1, "响应帧头应合法");
    CHECK(type == MRPC_MSG_RESPONSE, "应回响应帧");
    CHECK(rid == 7u, "响应 req_id 应为 7，得到 %u", rid);
}

static void test_oversized_request_struct(void)
{
    printf("\n=== 用例 2：请求结构体超限必须被拒绝（S-3） ===\n");

    test_link tl;
    memset(&tl, 0, sizeof(tl));
    mrpc_link link;
    link.user = &tl;

    mrpc_endpoint ep;
    mrpc_endpoint_init(&ep, "test", &link, &TEST_OPS);

    /* 一个合法但很小的 WIRE 载荷：危险点在结构体大小，不在载荷 */
    uint8_t payload[4] = {1, 2, 3, 4};
    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build(frame, sizeof(frame), MID_BIG_REQ, 9u, MRPC_MSG_REQUEST, payload,
                                (uint16_t)sizeof(payload));
    CHECK(n > 0, "应能组出请求帧");

    g_big_decode_called = 0;
    g_big_impl_called = 0;
    int rc = mrpc_dispatch(&ep, NULL, frame, (uint16_t)n);
    CHECK(rc == MRPC_OK, "分发本身不应报错，得到 %d", rc);
    CHECK(g_big_decode_called == 0, "超限方法的 decode 绝不能被调用（否则写穿栈），得到 %d",
          g_big_decode_called);
    CHECK(g_big_impl_called == 0, "超限方法的实现不应被执行，得到 %d", g_big_impl_called);
    CHECK(tl.tx_count == 1, "应回一帧错误响应，得到 %d", tl.tx_count);
    CHECK(sent_error_code(&tl) == MRPC_ERR_NO_SPACE, "错误码应为 MRPC_ERR_NO_SPACE(%d)，得到 %d",
          MRPC_ERR_NO_SPACE, sent_error_code(&tl));
}

static void test_oversized_layout_struct(void)
{
    printf("\n=== 用例 3：LAYOUT 请求结构体超限必须被拒绝（S-3） ===\n");

    test_link tl;
    memset(&tl, 0, sizeof(tl));
    mrpc_link link;
    link.user = &tl;

    mrpc_endpoint ep;
    mrpc_endpoint_init(&ep, "test", &link, &TEST_OPS);

    uint8_t payload[4] = {1, 2, 3, 4};
    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build_ex(frame, sizeof(frame), MID_BIG_REQ, 11u, MRPC_MSG_REQUEST,
                                   MRPC_FRAME_FLAG_LAYOUT, payload, (uint16_t)sizeof(payload));
    CHECK(n > 0, "应能组出 LAYOUT 请求帧");

    g_big_impl_called = 0;
    int rc = mrpc_dispatch(&ep, NULL, frame, (uint16_t)n);
    CHECK(rc == MRPC_OK, "分发本身不应报错，得到 %d", rc);
    CHECK(g_big_impl_called == 0, "超限方法的实现不应被执行，得到 %d", g_big_impl_called);
    CHECK(sent_error_code(&tl) == MRPC_ERR_NO_SPACE, "错误码应为 MRPC_ERR_NO_SPACE(%d)，得到 %d",
          MRPC_ERR_NO_SPACE, sent_error_code(&tl));
}

static void test_oversized_response_struct(void)
{
    printf("\n=== 用例 4：响应结构体超限必须被拒绝（S-3） ===\n");

    test_link tl;
    memset(&tl, 0, sizeof(tl));
    mrpc_link link;
    link.user = &tl;

    mrpc_endpoint ep;
    mrpc_endpoint_init(&ep, "test", &link, &TEST_OPS);

    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build(frame, sizeof(frame), MID_BIG_RET, 13u, MRPC_MSG_REQUEST, NULL, 0u);
    CHECK(n > 0, "应能组出请求帧");

    g_big_impl_called = 0;
    int rc = mrpc_dispatch(&ep, NULL, frame, (uint16_t)n);
    CHECK(rc == MRPC_OK, "分发本身不应报错，得到 %d", rc);
    CHECK(g_big_impl_called == 0, "超限方法的实现不应被执行，得到 %d", g_big_impl_called);
    CHECK(tl.tx_count == 1, "应回一帧错误响应，得到 %d", tl.tx_count);
    CHECK(sent_error_code(&tl) == MRPC_ERR_NO_SPACE, "错误码应为 MRPC_ERR_NO_SPACE(%d)，得到 %d",
          MRPC_ERR_NO_SPACE, sent_error_code(&tl));
}

static void test_method_table_check(void)
{
    printf("\n=== 用例 5：方法表自检 ===\n");

    /* 本测试的方法表里有两个方法超限 → 自检必须报错 */
    int rc = mrpc_method_table_check();
    CHECK(rc == MRPC_ERR_NO_SPACE, "方法表含超限方法时自检应返回 MRPC_ERR_NO_SPACE，得到 %d", rc);

    /* 单独看每个方法：正常方法必须放得下 */
    const mrpc_method_entry *m = mrpc_method_find(MID_SMALL);
    CHECK(m != NULL, "应能查到正常方法");
    if (m != NULL) {
        CHECK(m->args_size <= MRPC_MAX_STRUCT_SIZE, "正常方法的请求结构体应放得下暂存区");
    }
    m = mrpc_method_find(MID_BIG_REQ);
    CHECK(m != NULL, "应能查到超限方法");
    if (m != NULL) {
        CHECK(m->args_size > MRPC_MAX_STRUCT_SIZE, "超限方法的请求结构体确实超过暂存区");
    }
}

static void test_short_frame_rejected(void)
{
    printf("\n=== 用例 6：短帧（不足一个帧头）必须被拒绝，不得越界读（M-11） ===\n");

    test_link tl;
    memset(&tl, 0, sizeof(tl));
    mrpc_link link;
    link.user = &tl;

    mrpc_endpoint ep;
    mrpc_endpoint_init(&ep, "test", &link, &TEST_OPS);

    /* 只有 5 个字节：帧头解析会读满 12 字节，必须在解析前就被拦下 */
    uint8_t short_frame[5] = {0xA5u, 0x5Au, 0x01u, 0x00u, 0x11u};
    g_small_impl_called = 0;
    int rc = mrpc_dispatch(&ep, NULL, short_frame, (uint16_t)sizeof(short_frame));
    CHECK(rc == MRPC_ERR_BAD_FRAME, "短帧应返回 MRPC_ERR_BAD_FRAME，得到 %d", rc);
    CHECK(tl.tx_count == 0, "短帧不应触发任何响应，得到 %d", tl.tx_count);
    CHECK(g_small_impl_called == 0, "短帧绝不能被执行，得到 %d", g_small_impl_called);

    /* 长度恰好差一个字节也一样 */
    uint8_t almost[MRPC_FRAME_HEADER_SIZE - 1];
    memset(almost, 0, sizeof(almost));
    rc = mrpc_dispatch(&ep, NULL, almost, (uint16_t)sizeof(almost));
    CHECK(rc == MRPC_ERR_BAD_FRAME, "差一个字节的帧也应被拒绝，得到 %d", rc);
}

int main(void)
{
    printf("minirpc 核心运行时安全测试（S-3 回归）\n");
    printf("=====================================\n");
    printf("MRPC_MAX_STRUCT_SIZE = %u\n", (unsigned)MRPC_MAX_STRUCT_SIZE);

    test_normal_method();
    test_oversized_request_struct();
    test_oversized_layout_struct();
    test_oversized_response_struct();
    test_method_table_check();
    test_short_frame_rejected();

    printf("\n=====================================\n");
    printf("通过 %d，失败 %d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
