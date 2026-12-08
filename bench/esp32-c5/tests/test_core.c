/*
 * minirpc - 核心运行时测试
 *
 * 覆盖：
 *   1. req_id 分配与在途避让
 *   2. 转发映射表的增删查与超时清理
 *   3. 本地方法分发 → 正确响应
 *   4. 未知方法 → 错误响应
 *   5. remote 方法 → 转发到目标端点，且 req_id 被重映射
 *   6. 目标端点响应回来 → 通过映射还原成主控端点的 req_id
 *
 * 用内存队列模拟链路，不依赖硬件。
 */

#include <stdio.h>
#include <string.h>

#include "minirpc.h"
#include "mrpc_service.h"

#include <pb_decode.h>
#include <pb_encode.h>

static int g_fail = 0;

#define CHECK(cond, msg)                                    \
    do {                                                     \
        if (!(cond)) {                                       \
            printf("  [FAIL] %s  (%s:%d)\n", msg, __FILE__, __LINE__); \
            g_fail++;                                        \
        } else {                                             \
            printf("  [ ok ] %s\n", msg);                    \
        }                                                    \
    } while (0)

/* ------------------------------------------------------------ 内存链路 */

typedef struct {
    uint8_t data[4096];
    uint16_t len;
} mem_queue;

/* mrpc_link 作为第一个成员嵌入，实现 user 回指 */
typedef struct {
    mrpc_link link;
    mem_queue tx;
    mem_queue rx;
} mem_link;

static void mem_link_init(mem_link *ml)
{
    memset(ml, 0, sizeof(*ml));
    ml->link.user = ml;
}

static int mem_send(mrpc_link *link, const uint8_t *frame, uint16_t len)
{
    mem_link *ml = (mem_link *)link->user;
    if (ml->tx.len + len > (uint16_t)sizeof(ml->tx.data)) {
        return MRPC_ERR_NO_SPACE;
    }
    memcpy(ml->tx.data + ml->tx.len, frame, len);
    ml->tx.len = (uint16_t)(ml->tx.len + len);
    return MRPC_OK;
}

/*
 * 取帧视图：直接指向 rx 缓冲，不拷贝。
 * 这正是 L1 原地解码的前提——上层 pb_decode 直接读这里。
 *
 * 注意：这不是 vtable 成员 —— poll 被删掉后收帧责任回到移植方/测试，
 * 链路自己把帧准备好，调用方显式取出来交给 mrpc_endpoint_on_frame()。
 */
static int mem_take_frame(mrpc_link *link, mrpc_frame_view *out)
{
    mem_link *ml = (mem_link *)link->user;
    if (ml->rx.len == 0) {
        out->frame = NULL;
        out->frame_len = 0;
        out->payload = NULL;
        out->payload_len = 0;
        return MRPC_ERR_TIMEOUT;
    }
    out->frame = ml->rx.data;
    out->frame_len = ml->rx.len;
    out->payload = ml->rx.data + MRPC_FRAME_HEADER_SIZE;
    out->payload_len = (uint16_t)(ml->rx.len - MRPC_FRAME_HEADER_SIZE);
    return MRPC_OK;
}

/* 视图用完：丢弃已消费的帧（模拟共享内存链路释放槽位） */
static void mem_view_consumed(mrpc_link *link)
{
    mem_link *ml = (mem_link *)link->user;
    ml->rx.len = 0;
}

static const mrpc_link_ops g_mem_ops = {mem_send, mem_view_consumed, NULL};

/*
 * 一轮「取帧 → 分发 → 推进时间」。
 *
 * poll 被拆掉后两条路径各自显式：
 *   - 数据路径：链路取一帧 → mrpc_endpoint_on_frame()
 *   - 时间路径：mrpc_endpoint_tick()
 *
 * 返回 MRPC_OK 表示本轮处理了一帧；MRPC_ERR_TIMEOUT 表示本轮无数据。
 */
static int pump(mrpc_endpoint *ep, mem_link *ml, mrpc_forward_table *fwd)
{
    mrpc_frame_view view;
    int rc;

    memset(&view, 0, sizeof(view));
    rc = mem_take_frame(&ml->link, &view);
    if (rc == MRPC_OK) {
        rc = mrpc_endpoint_on_frame(ep, fwd, &view);
    }
    mrpc_endpoint_tick(ep, ep->now_ms);
    return rc;
}

/* 端点 A 的链路数据搬到端点 B 的接收队列 */
/* 把 from 的发送队列搬到 to 的接收队列 */
static void transfer(mem_link *from, mem_link *to)
{
    uint16_t n = from->tx.len;
    if (n == 0) {
        return;
    }
    if (to->rx.len + n > (uint16_t)sizeof(to->rx.data)) {
        return;
    }
    memcpy(to->rx.data + to->rx.len, from->tx.data, n);
    to->rx.len = (uint16_t)(to->rx.len + n);
    from->tx.len = 0;
}

/* ------------------------------------------------------------ 方法实现 */

static int g_impl_getInfo_called = 0;
static int g_impl_setLed_on = 0;
static int g_impl_setSpeed_rpm = 0;

int mrpc_impl_Device_getInfo(minirpc_DeviceInfo *result)
{
    g_impl_getInfo_called++;
    memset(result, 0, sizeof(*result));
    result->model = 0x12345678u;
    strncpy(result->name, "minirpc-dev", sizeof(result->name) - 1);
    result->temp = 36.5f;
    return MRPC_OK;
}

int mrpc_impl_Device_setLed(const minirpc_SetLedReq *args, minirpc_IntResult *result)
{
    g_impl_setLed_on = args->on ? 1 : 0;
    result->code = 0;
    return MRPC_OK;
}

int mrpc_impl_Device_scanStart(minirpc_IntResult *result)
{
    result->code = 0;
    return MRPC_OK;
}

int mrpc_impl_Device_scanGet(const minirpc_IntResult *args, minirpc_ScanResult *result)
{
    (void)args;
    result->count = 7;
    result->ssid_hash = 0xABCDEF01u;
    return MRPC_OK;
}

int mrpc_impl_Motor_setSpeed(const minirpc_FloatValue *args, minirpc_IntResult *result)
{
    g_impl_setSpeed_rpm = (int)args->value;
    result->code = 0;
    return MRPC_OK;
}

int mrpc_impl_Motor_getSpeed(minirpc_FloatValue *result)
{
    result->value = (float)g_impl_setSpeed_rpm;
    return MRPC_OK;
}

int mrpc_impl_Motor_calibrate(minirpc_IntResult *result)
{
    result->code = 0;
    return MRPC_OK;
}

/* ------------------------------------------------------------ 路由 */

/* Device.setLed 标记为 remote，实际实现放在"从核"端点上 */
static int g_route_to_slave = 1;
static mrpc_endpoint *g_slave_ep = NULL;

static int route_fn(uint16_t method_id, mrpc_forward_route *out)
{
    if (g_route_to_slave && method_id == MRPC_MID_Device_setLed) {
        out->target = g_slave_ep;
        out->target_method_id = method_id;
        return MRPC_OK;
    }
    return MRPC_ERR_DISPATCH;
}

/* ------------------------------------------------------------ 测试 */

static void test_req_id_alloc(mrpc_endpoint *ep)
{
    printf("[测试] req_id 分配\n");

    uint16_t a = mrpc_endpoint_alloc_req_id(ep);
    uint16_t b = mrpc_endpoint_alloc_req_id(ep);
    CHECK(a != 0 && b != 0 && a != b, "连续分配得到不同的非零 req_id");

    /* 登记 a 后再分配，应跳过 a */
    mrpc_endpoint_track(ep, a, (void *)0x1234);
    uint16_t c = mrpc_endpoint_alloc_req_id(ep);
    CHECK(c != a, "在途的 req_id 被避开");

    void *ctx = mrpc_endpoint_find(ep, a);
    CHECK(ctx == (void *)0x1234, "能按 req_id 找回上下文");

    mrpc_endpoint_untrack(ep, a);
    CHECK(mrpc_endpoint_find(ep, a) == NULL, "注销后找不到上下文");
}

static void test_forward_table(void)
{
    printf("[测试] 转发映射表\n");
    mrpc_forward_table t;
    mrpc_forward_init(&t);

    CHECK(mrpc_forward_add(&t, 100, 200, 5, 1000, 500) == MRPC_OK, "登记映射成功");
    CHECK(mrpc_forward_lookup(&t, 200) == 100, "由目标 req_id 反查主控 req_id");
    CHECK(mrpc_forward_target(&t, 100) == 200, "由主控 req_id 查目标 req_id");

    mrpc_forward_add(&t, 101, 201, 5, 1000, 500);
    CHECK(mrpc_forward_expire(&t, 1400) == 0, "未到期不清理");
    CHECK(mrpc_forward_expire(&t, 1500) == 2, "到期后清理 2 条");
    CHECK(mrpc_forward_lookup(&t, 200) == 0, "清理后查不到");
}

static void test_local_dispatch(mrpc_endpoint *ep, mem_link *ml)
{
    printf("[测试] 本地方法分发\n");
    mrpc_forward_table fwd;
    mrpc_forward_init(&fwd);

    /* 构造一个 getInfo 请求帧 */
    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build(frame, sizeof(frame), MRPC_MID_Device_getInfo, 42,
                                MRPC_MSG_REQUEST, NULL, 0);
    CHECK(n > 0, "构造请求帧成功");

    int rc = mrpc_dispatch(ep, &fwd, frame, (uint16_t)n);
    CHECK(rc == MRPC_OK, "分发返回 OK");
    CHECK(g_impl_getInfo_called == 1, "实现被调用一次");
    CHECK(ml->tx.len > 0, "产生了响应帧");

    /* 解析响应，校验内容 */
    mrpc_msg_type type;
    uint16_t method_id, req_id, payload_len;
    CHECK(mrpc_frame_parse_header(ml->tx.data, &type, &method_id, &req_id, &payload_len),
          "响应帧头合法");
    CHECK(type == MRPC_MSG_RESPONSE, "响应类型正确");
    CHECK(req_id == 42, "响应 req_id 与请求一致");
    CHECK(method_id == MRPC_MID_Device_getInfo, "响应 method_id 正确");

    minirpc_DeviceInfo ret;
    memset(&ret, 0, sizeof(ret));
    {
        pb_istream_t s = pb_istream_from_buffer(mrpc_frame_payload(ml->tx.data), payload_len);
        CHECK(pb_decode(&s, &minirpc_DeviceInfo_msg, &ret), "响应 payload 解码成功");
    }
    CHECK(ret.model == 0x12345678u, "返回值 model 正确");
    CHECK(strcmp(ret.name, "minirpc-dev") == 0, "返回值 name 正确");
    CHECK(ret.temp > 36.4f && ret.temp < 36.6f, "返回值 temp 正确");

    ml->tx.len = 0;
}

static void test_unknown_method(mrpc_endpoint *ep, mem_link *ml)
{
    printf("[测试] 未知方法\n");
    mrpc_forward_table fwd;
    mrpc_forward_init(&fwd);

    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build(frame, sizeof(frame), 9999, 7, MRPC_MSG_REQUEST, NULL, 0);
    int rc = mrpc_dispatch(ep, &fwd, frame, (uint16_t)n);
    CHECK(rc == MRPC_OK, "分发返回 OK（错误以响应帧形式返回）");
    CHECK(ml->tx.len > 0, "产生了错误响应帧");

    mrpc_msg_type type;
    uint16_t method_id, req_id, payload_len;
    mrpc_frame_parse_header(ml->tx.data, &type, &method_id, &req_id, &payload_len);
    CHECK(type == MRPC_MSG_ERROR, "错误帧类型正确");
    CHECK(req_id == 7, "错误帧 req_id 一致");

    uint16_t code = (uint16_t)(mrpc_frame_payload(ml->tx.data)[0] |
                                (mrpc_frame_payload(ml->tx.data)[1] << 8));
    CHECK((int16_t)code == MRPC_ERR_UNKNOWN_METHOD, "错误码为 UNKNOWN_METHOD");

    ml->tx.len = 0;
}

static void test_forward_flow(mrpc_endpoint *master, mem_link *m_ml, mrpc_endpoint *slave,
                               mem_link *s_ml)
{
    printf("[测试] 转发流（主核网关）\n");
    mrpc_forward_table fwd;
    mrpc_forward_init(&fwd);

    /* 主核端点设置路由：从核端点 */
    master->route = route_fn;

    /* 上位机 → 主核：setLed(true) */
    minirpc_SetLedReq args;
    memset(&args, 0, sizeof(args));
    args.on = true;
    args.brightness = 100;
    uint8_t payload[32];
    uint16_t payload_len = 0;
    {
        pb_ostream_t s = pb_ostream_from_buffer(payload, sizeof(payload));
        CHECK(pb_encode(&s, &minirpc_SetLedReq_msg, &args), "编码 setLed 请求参数");
        payload_len = (uint16_t)s.bytes_written;
    }

    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build(frame, sizeof(frame), MRPC_MID_Device_setLed, 55,
                                MRPC_MSG_REQUEST, payload, payload_len);
    int rc = mrpc_dispatch(master, &fwd, frame, (uint16_t)n);
    CHECK(rc == MRPC_OK, "主核分发返回 OK");
    CHECK(m_ml->tx.len == 0, "主核未直接回响应（先转发）");
    CHECK(s_ml->tx.len > 0, "请求被转发到从核端点");

    /* 校验转发帧的 req_id 已重映射（不同于 55） */
    mrpc_msg_type type;
    uint16_t fwd_method, fwd_req, fwd_plen;
    CHECK(mrpc_frame_parse_header(s_ml->tx.data, &type, &fwd_method, &fwd_req, &fwd_plen),
          "转发帧头合法");
    CHECK(type == MRPC_MSG_REQUEST, "转发帧是请求");
    CHECK(fwd_req != 55, "转发帧 req_id 已重映射");
    CHECK(fwd_method == MRPC_MID_Device_setLed, "转发帧 method_id 正确");
    CHECK(mrpc_forward_lookup(&fwd, fwd_req) == 55, "映射表记录了主控 req_id=55");

    /* 从核执行 */
    transfer(s_ml, s_ml);
    int rc2 = pump(slave, s_ml, &fwd);
    CHECK(rc2 == MRPC_OK, "从核分发返回 OK");
    CHECK(g_impl_setLed_on == 1, "从核执行了实现（on=true）");
    CHECK(s_ml->tx.len > 0, "从核产生响应");

    /*
     * 从核响应 → 主核：主核 dispatch 时按映射把 req_id 还原为主控侧的 55，
     * 并把重映射后的帧转发回主控端点（主核自己的链路）。
     */
    transfer(s_ml, m_ml);
    int rc3 = pump(master, m_ml, &fwd);
    CHECK(rc3 == MRPC_OK, "主核处理响应帧");
    CHECK(mrpc_forward_lookup(&fwd, fwd_req) == 0, "映射已摘除");

    CHECK(m_ml->tx.len > 0, "主核已发出重映射后的响应");
    mrpc_msg_type rtype;
    uint16_t rmethod, rreq, rplen;
    CHECK(mrpc_frame_parse_header(m_ml->tx.data, &rtype, &rmethod, &rreq, &rplen),
          "重映射后的帧头合法");
    CHECK(rtype == MRPC_MSG_RESPONSE, "是响应帧");
    CHECK(rreq == 55, "req_id 已还原为主控侧的 55");
}

/* ------------------------------------------------------------ 协商与编码选择 */

static void test_codec_select(void)
{
    printf("[测试] 编码选择规则\n");
    mrpc_negotiation neg;

    /* 1) 未协商 → 只能 WIRE */
    mrpc_negotiation_init(&neg, 0x1234u);
    CHECK(mrpc_codec_select(&neg, 1) == MRPC_CODEC_WIRE, "未协商时退回 WIRE");

    /* 2) 方法不可直投 → 只能 WIRE */
    mrpc_negotiation_init(&neg, 0x1234u);
    neg.negotiated = 1;
    neg.layout_ok = 1;
    neg.peer_caps = MRPC_CAP_LAYOUT;
    CHECK(mrpc_codec_select(&neg, 0) == MRPC_CODEC_WIRE, "方法不可直投时退回 WIRE");

    /* 3) 对端不支持 LAYOUT → 只能 WIRE */
    mrpc_negotiation_init(&neg, 0x1234u);
    neg.negotiated = 1;
    neg.layout_ok = 1;
    neg.peer_caps = 0;
    CHECK(mrpc_codec_select(&neg, 1) == MRPC_CODEC_WIRE, "对端不支持 LAYOUT 时退回 WIRE");

    /* 4) 全部条件满足 → LAYOUT */
    mrpc_negotiation_init(&neg, 0x1234u);
    neg.negotiated = 1;
    neg.layout_ok = 1;
    neg.peer_caps = MRPC_CAP_LAYOUT;
    CHECK(mrpc_codec_select(&neg, 1) == MRPC_CODEC_LAYOUT, "条件全满足时选 LAYOUT");
}

/* 清空链路的收发队列，避免用例之间串扰 */
static void mem_link_clear(mem_link *ml)
{
    ml->tx.len = 0;
    ml->rx.len = 0;
}

/* 布局哈希不一致 → 降级 WIRE，不拒服务 */
static void test_handshake_hash_mismatch(mrpc_endpoint *a, mrpc_endpoint *b, mem_link *a_ml,
                                        mem_link *b_ml)
{
    printf("[测试] 握手：布局哈希不一致\n");

    mem_link_clear(a_ml);
    mem_link_clear(b_ml);

    /* 双方用不同的本地哈希 */
    mrpc_endpoint_init_ex(a, "a", &a_ml->link, &g_mem_ops, 0xAAAA0001u);
    mrpc_endpoint_init_ex(b, "b", &b_ml->link, &g_mem_ops, 0xBBBB0002u);

    /* A 发 HELLO */
    CHECK(mrpc_negotiation_send_hello(&a_ml->link, &g_mem_ops, &a->neg) == MRPC_OK, "A 发出握手");
    CHECK(a_ml->tx.len > 0, "握手帧已生成");

    /* A → B */
    transfer(a_ml, b_ml);
    CHECK(pump(b, b_ml, NULL) == MRPC_OK, "B 处理握手");
    CHECK(b->neg.negotiated == 1, "B 已完成协商");
    CHECK(b->neg.layout_ok == 0, "哈希不一致 → 布局不可用（降级而非拒服务）");
    CHECK(mrpc_codec_select(&b->neg, 1) == MRPC_CODEC_WIRE, "降级后走 WIRE");
    CHECK(b->neg.peer_layout_hash == 0xAAAA0001u, "B 记录了对端布局哈希");
}

static void test_handshake_match(mrpc_endpoint *a, mrpc_endpoint *b, mem_link *a_ml, mem_link *b_ml)
{
    printf("[测试] 握手：布局哈希一致\n");

    mem_link_clear(a_ml);
    mem_link_clear(b_ml);

    mrpc_endpoint_init_ex(a, "a", &a_ml->link, &g_mem_ops, 0x1234ABCDu);
    mrpc_endpoint_init_ex(b, "b", &b_ml->link, &g_mem_ops, 0x1234ABCDu);

    CHECK(mrpc_negotiation_send_hello(&a_ml->link, &g_mem_ops, &a->neg) == MRPC_OK, "A 发出握手");
    transfer(a_ml, b_ml);
    CHECK(pump(b, b_ml, NULL) == MRPC_OK, "B 处理握手");
    CHECK(b->neg.layout_ok == 1, "哈希一致 → 布局可用");
    CHECK(mrpc_codec_select(&b->neg, 1) == MRPC_CODEC_LAYOUT, "编码选 LAYOUT");

    /* B 会回应一个 HELLO 给 A */
    CHECK(b_ml->tx.len > 0, "B 回了一个握手");
    transfer(b_ml, a_ml);
    CHECK(pump(a, a_ml, NULL) == MRPC_OK, "A 处理 B 的握手");
    CHECK(a->neg.layout_ok == 1, "A 侧布局也可用");
}

/* LAYOUT 直投路径：协商完成后走布局编码，payload 就是结构体镜像 */
static void test_layout_direct(mrpc_endpoint *master, mem_link *m_ml, mrpc_endpoint *slave,
                               mem_link *s_ml)
{
    printf("[测试] LAYOUT 直投路径\n");
    mrpc_forward_table fwd;
    mrpc_forward_init(&fwd);

    mem_link_clear(m_ml);
    mem_link_clear(s_ml);

    /* 两端哈希一致，协商完成 */
    mrpc_endpoint_init_ex(master, "master", &m_ml->link, &g_mem_ops, 0x77778888u);
    mrpc_endpoint_init_ex(slave, "slave", &s_ml->link, &g_mem_ops, 0x77778888u);
    master->neg.negotiated = 1;
    master->neg.layout_ok = 1;
    master->neg.peer_caps = MRPC_CAP_LAYOUT;
    slave->neg.negotiated = 1;
    slave->neg.layout_ok = 1;
    slave->neg.peer_caps = MRPC_CAP_LAYOUT;

    /* 请求：参数结构体的内存镜像直接当 payload */
    minirpc_SetLedReq args;
    memset(&args, 0, sizeof(args));
    args.on = true;
    args.brightness = 77;
    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build_ex(frame, sizeof(frame), MRPC_MID_Device_setLed, 77,
                                   MRPC_MSG_REQUEST, MRPC_FRAME_FLAG_LAYOUT,
                                   (const uint8_t *)&args, (uint16_t)sizeof(args));
    CHECK(n > 0, "构造 LAYOUT 请求帧");

    /* 检查帧头：type 的 bit7 是编码标志，帧头仍是 12 字节 */
    CHECK((frame[MRPC_OFF_TYPE] & MRPC_FRAME_FLAG_LAYOUT) != 0u, "帧头带上 LAYOUT 标志");
    CHECK((frame[MRPC_OFF_TYPE] & MRPC_FRAME_TYPE_MASK) == MRPC_MSG_REQUEST, "低 7 位仍是帧类型");

    memcpy(s_ml->rx.data, frame, n);
    s_ml->rx.len = (uint16_t)n;

    int rc = pump(slave, s_ml, &fwd);
    CHECK(rc == MRPC_OK, "从核分发返回 OK");
    CHECK(g_impl_setLed_on == 1, "LAYOUT 直投解码出正确的参数");

    /* 响应也应带 LAYOUT 标志 */
    CHECK(s_ml->tx.len > 0, "从核产生响应");
    CHECK((s_ml->tx.data[MRPC_OFF_TYPE] & MRPC_FRAME_FLAG_LAYOUT) != 0u, "响应也走 LAYOUT 编码");
}

int main(void)
{
    printf("=== minirpc 核心运行时测试 ===\n");

    static mem_link m_ml, s_ml;
    static mrpc_endpoint master, slave;

    mem_link_init(&m_ml);
    mem_link_init(&s_ml);
    mrpc_endpoint_init(&master, "master", &m_ml.link, &g_mem_ops);
    mrpc_endpoint_init(&slave, "slave", &s_ml.link, &g_mem_ops);

    g_slave_ep = &slave;

    test_req_id_alloc(&master);
    test_forward_table();
    test_local_dispatch(&master, &m_ml);
    test_unknown_method(&master, &m_ml);
    test_forward_flow(&master, &m_ml, &slave, &s_ml);
    test_codec_select();
    test_handshake_hash_mismatch(&master, &slave, &m_ml, &s_ml);
    test_handshake_match(&master, &slave, &m_ml, &s_ml);
    test_layout_direct(&master, &m_ml, &slave, &s_ml);

    printf("=== %s ===\n", g_fail == 0 ? "全部通过" : "存在失败");
    return g_fail == 0 ? 0 : 1;
}
