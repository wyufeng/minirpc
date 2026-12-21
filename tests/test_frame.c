/*
 * minirpc - 帧格式层 C 侧测试
 *
 * 1. 读取 tests/vectors.json，逐条重新组帧，与向量里的 frame_hex 比对，
 *    验证 C 与 Python 生成的字节完全一致。
 * 2. 解析器行为测试：粘包、半包、丢字节重同步、payload 含 magic 陷阱。
 *
 * 编译：
 *   gcc -std=c99 -Wall -Wextra -I include tests/test_frame.c src/minirpc_frame.c -o test_frame
 *
 * 运行：
 *   ./test_frame tests/vectors.json
 */

#include "minirpc_frame.h"

#include <stdio.h>
#include <stdlib.h>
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

/* ---------- 极简 JSON 提取：只处理本测试需要的固定结构 ---------- */

/* 在文本中找 "key":  后的字符串值（假设是十六进制串） */
static int json_find_hex(const char *text, const char *key, char *out, size_t out_cap)
{
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\": \"", key);

    const char *p = strstr(text, pattern);
    if (p == NULL)
    {
        return 0;
    }
    p += strlen(pattern);

    size_t i = 0;
    while (p[i] != '"' && p[i] != '\0' && i < out_cap - 1)
    {
        out[i] = p[i];
        i++;
    }
    out[i] = '\0';
    return 1;
}

static int json_find_int(const char *text, const char *key, long *out)
{
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\": ", key);

    const char *p = strstr(text, pattern);
    if (p == NULL)
    {
        return 0;
    }
    p += strlen(pattern);
    *out = strtol(p, NULL, 10);
    return 1;
}

static int hex_to_bytes(const char *hex, uint8_t *out, size_t out_cap, size_t *out_len)
{
    size_t n = strlen(hex);
    if ((n % 2) != 0 || n / 2 > out_cap)
    {
        return 0;
    }
    for (size_t i = 0; i < n / 2; i++)
    {
        unsigned v = 0;
        if (sscanf(hex + i * 2, "%2x", &v) != 1)
        {
            return 0;
        }
        out[i] = (uint8_t)v;
    }
    *out_len = n / 2;
    return 1;
}

/* ---------- 测试 1：跨语言一致性 ---------- */

static void test_vectors(const char *path)
{
    printf("\n=== 测试 1：C / Python 帧字节一致性 ===\n");

    FILE *f = fopen(path, "rb");
    if (f == NULL)
    {
        printf("  [FAIL] 找不到向量文件 %s\n", path);
        g_fail++;
        return;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    char *text = (char *)malloc((size_t)size + 1);
    if (text == NULL)
    {
        fclose(f);
        printf("  [FAIL] 内存分配失败\n");
        g_fail++;
        return;
    }
    size_t got = fread(text, 1, (size_t)size, f);
    text[got] = '\0';
    fclose(f);

    /* 按 "name": "..." 逐条切分 */
    const char *cursor = text;
    int count = 0;

    while (1)
    {
        const char *name_p = strstr(cursor, "\"name\": \"");
        if (name_p == NULL)
        {
            break;
        }
        name_p += strlen("\"name\": \"");

        char name[128];
        size_t i = 0;
        while (name_p[i] != '"' && name_p[i] != '\0' && i < sizeof(name) - 1)
        {
            name[i] = name_p[i];
            i++;
        }
        name[i] = '\0';

        /* 找到本条的 name 之后、下一个 name 之前的片段 */
        const char *next = strstr(name_p, "\"name\": \"");
        size_t seg_len = (next != NULL) ? (size_t)(next - name_p) : strlen(name_p);
        char *seg = (char *)malloc(seg_len + 1);
        memcpy(seg, name_p, seg_len);
        seg[seg_len] = '\0';

        long method_id = 0, req_id = 0, msg_type = 0, flags = 0;
        char frame_hex[1024];
        char payload_hex[1024];

        if (!json_find_int(seg, "method_id", &method_id) ||
            !json_find_int(seg, "req_id", &req_id) ||
            !json_find_int(seg, "type", &msg_type) ||
            !json_find_int(seg, "flags", &flags) ||
            !json_find_hex(seg, "frame_hex", frame_hex, sizeof(frame_hex)) ||
            !json_find_hex(seg, "payload_hex", payload_hex, sizeof(payload_hex)))
        {
            printf("  [FAIL] 向量 %s 解析失败\n", name);
            g_fail++;
            free(seg);
            break;
        }

        uint8_t payload[512];
        size_t payload_len = 0;
        hex_to_bytes(payload_hex, payload, sizeof(payload), &payload_len);

        uint8_t expect[1024];
        size_t expect_len = 0;
        if (!hex_to_bytes(frame_hex, expect, sizeof(expect), &expect_len))
        {
            printf("  [FAIL] 向量 %s 的 frame_hex 解析失败\n", name);
            g_fail++;
            free(seg);
            break;
        }

        uint8_t built[1024];
        size_t built_len = mrpc_frame_build_ex(built, sizeof(built), (uint16_t)method_id,
                                               (uint16_t)req_id, (mrpc_msg_type)msg_type,
                                               (uint8_t)flags, payload, (uint16_t)payload_len);

        CHECK(built_len == expect_len, "%s: 长度不一致 C=%zu Python=%zu", name, built_len,
              expect_len);
        if (built_len == expect_len)
        {
            CHECK(memcmp(built, expect, built_len) == 0, "%s: 字节不一致", name);
        }

        /* 回读验证 */
        mrpc_msg_type rt_type;
        uint16_t rt_method = 0, rt_req = 0, rt_plen = 0;
        uint8_t rt_flags = 0;
        CHECK(mrpc_frame_parse_header_ex(built, &rt_type, &rt_method, &rt_req, &rt_plen,
                                         &rt_flags) == 1,
              "%s: 帧头解析失败", name);
        CHECK(rt_type == (mrpc_msg_type)msg_type, "%s: type 不一致", name);
        CHECK(rt_flags == (uint8_t)flags, "%s: 编码标志不一致", name);
        CHECK(rt_method == (uint16_t)method_id, "%s: method_id 不一致", name);
        CHECK(rt_req == (uint16_t)req_id, "%s: req_id 不一致", name);
        CHECK(rt_plen == payload_len, "%s: payload 长度不一致", name);

        count++;
        free(seg);
        if (next == NULL)
        {
            break;
        }
        cursor = next;
    }

    printf("  比对向量 %d 条\n", count);
    CHECK(count > 0, "没有解析到任何向量");
    free(text);
}

/* ---------- 测试 2：解析器行为 ---------- */

static void test_parser_behaviors(void)
{
    printf("\n=== 测试 2：解析器行为 ===\n");

    uint8_t payload[64];
    for (size_t i = 0; i < sizeof(payload); i++)
    {
        payload[i] = (uint8_t)i;
    }

    uint8_t frame_a[256], frame_b[256];
    size_t len_a = mrpc_frame_build(frame_a, sizeof(frame_a), 1, 1, MRPC_MSG_REQUEST, payload, 8);
    size_t len_b = mrpc_frame_build(frame_b, sizeof(frame_b), 2, 2, MRPC_MSG_RESPONSE, payload, 4);

    mrpc_frame_parser p;

    /* 2.1 粘包：一次喂两帧，应依次取出 */
    printf("  -- 粘包 --\n");
    uint8_t both[512];
    memcpy(both, frame_a, len_a);
    memcpy(both + len_a, frame_b, len_b);

    mrpc_frame_parser_init(&p);
    mrpc_parse_result r = mrpc_frame_feed(&p, both, len_a + len_b);
    CHECK(r == MRPC_PARSE_OK, "粘包：第一帧应解析成功");
    uint16_t m1 = 0;
    mrpc_frame_parse_header(p.buf, NULL, &m1, NULL, NULL);
    CHECK(m1 == 1, "粘包：第一帧 method_id 应为 1，得到 %u", m1);

    r = mrpc_frame_feed(&p, NULL, 0);
    CHECK(r == MRPC_PARSE_OK, "粘包：第二帧应解析成功");
    uint16_t m2 = 0;
    mrpc_frame_parse_header(p.buf, NULL, &m2, NULL, NULL);
    CHECK(m2 == 2, "粘包：第二帧 method_id 应为 2，得到 %u", m2);

    /* 2.2 半包：逐字节喂，应在最后一字节才完成 */
    printf("  -- 半包 --\n");
    mrpc_frame_parser_init(&p);
    r = mrpc_frame_feed(&p, frame_a, len_a - 1);
    CHECK(r == MRPC_PARSE_NEED_MORE, "半包：未收全时不应返回 OK");
    r = mrpc_frame_feed(&p, frame_a + len_a - 1, 1);
    CHECK(r == MRPC_PARSE_OK, "半包：收齐最后一字节应成功");

    /* 2.3 丢字节重同步：中间丢 1 字节，应能重新找到下一帧 */
    printf("  -- 丢字节重同步 --\n");
    uint8_t corrupted[512];
    /*
     * 丢掉第 4 个字节（type），粘上第二帧。
     * 丢在帧头覆盖区（magic..length）才能靠 hdr_crc 发现并重同步；
     * 若丢在 payload 字节上，帧头 CRC 管不到，只能靠上层做 payload 校验。
     */
    size_t n = 0;
    memcpy(corrupted, frame_a, 3);
    n = 3;
    memcpy(corrupted + n, frame_a + 4, len_a - 4);
    n += len_a - 4;
    memcpy(corrupted + n, frame_b, len_b);
    n += len_b;

    mrpc_frame_parser_init(&p);
    r = mrpc_frame_feed(&p, corrupted, n);
    /* 第一帧因缺字节会失败，重同步后应找到第二帧 */
    CHECK(r == MRPC_PARSE_OK, "丢字节：应重同步并找到下一帧");
    uint16_t m3 = 0;
    mrpc_frame_parse_header(p.buf, NULL, &m3, NULL, NULL);
    CHECK(m3 == 2, "丢字节：重同步后应得到第二帧 method_id=2，得到 %u", m3);

    /* 2.4 payload 含 magic 陷阱：帧头 CRC 必须阻止误判 */
    printf("  -- payload 含 magic 陷阱 --\n");
    uint8_t trap_payload[16];
    trap_payload[0] = MRPC_MAGIC0;
    trap_payload[1] = MRPC_MAGIC1;
    trap_payload[2] = 0xFF;
    trap_payload[3] = 0xFF;
    memset(trap_payload + 4, 0, 12);

    uint8_t trap_frame[256];
    size_t trap_len =
        mrpc_frame_build(trap_frame, sizeof(trap_frame), 7, 7, MRPC_MSG_REQUEST, trap_payload, 16);

    mrpc_frame_parser_init(&p);
    r = mrpc_frame_feed(&p, trap_frame, trap_len);
    CHECK(r == MRPC_PARSE_OK, "magic 陷阱：应正确解析出真帧");
    uint16_t m4 = 0;
    mrpc_frame_parse_header(p.buf, NULL, &m4, NULL, NULL);
    CHECK(m4 == 7, "magic 陷阱：method_id 应为 7，得到 %u", m4);
    CHECK(memcmp(mrpc_frame_payload(p.buf), trap_payload, 16) == 0,
          "magic 陷阱：payload 应完整保留");

    /* 2.5 纯 magic 无 CRC 会误判（反证：手工造一个 magic + 假长度） */
    printf("  -- 反证：仅靠 magic 会误判 --\n");
    uint8_t fake[8];
    fake[0] = MRPC_MAGIC0;
    fake[1] = MRPC_MAGIC1;
    fake[2] = MRPC_VERSION;
    fake[3] = 0;
    fake[4] = 0xFF; /* 假 method_id */
    fake[5] = 0xFF;
    fake[6] = 0x10; /* 假 length = 16 */
    fake[7] = 0x00;

    uint8_t mix[256];
    memcpy(mix, fake, sizeof(fake));
    memcpy(mix + sizeof(fake), frame_b, len_b);

    mrpc_frame_parser_init(&p);
    r = mrpc_frame_feed(&p, mix, sizeof(fake) + len_b);
    CHECK(r == MRPC_PARSE_OK, "反证：应跳过假帧头找到真帧");
    uint16_t m5 = 0;
    mrpc_frame_parse_header(p.buf, NULL, &m5, NULL, NULL);
    CHECK(m5 == 2, "反证：应跳过假帧头得到真帧 method_id=2，得到 %u", m5);

    /* 2.6 CRC 覆盖范围检查：改一个帧头字节，CRC 应失配 */
    printf("  -- 帧头单字节篡改检测 --\n");
    uint8_t tampered[256];
    memcpy(tampered, frame_a, len_a);
    tampered[MRPC_OFF_METHOD_ID] ^= 0x01u; /* 改 method_id */
    mrpc_msg_type tt;
    uint16_t tm = 0, tr = 0, tp = 0;
    CHECK(mrpc_frame_parse_header(tampered, &tt, &tm, &tr, &tp) == 0,
          "篡改 method_id 后帧头应校验失败");

    memcpy(tampered, frame_a, len_a);
    tampered[MRPC_OFF_REQ_ID] ^= 0x08u;
    CHECK(mrpc_frame_parse_header(tampered, &tt, &tm, &tr, &tp) == 0,
          "篡改 req_id 后帧头应校验失败");

    memcpy(tampered, frame_a, len_a);
    tampered[MRPC_OFF_LENGTH] ^= 0x04u;
    CHECK(mrpc_frame_parse_header(tampered, &tt, &tm, &tr, &tp) == 0,
          "篡改 length 后帧头应校验失败");

    /* 2.7 版本不匹配应被拒 */
    memcpy(tampered, frame_a, len_a);
    tampered[MRPC_OFF_VERSION] = 0x99u;
    CHECK(mrpc_frame_parse_header(tampered, &tt, &tm, &tr, &tp) == 0,
          "版本不匹配应校验失败");

    /* 2.8 CRC16 已知向量：空输入应为初值 */
    printf("  -- CRC16 基本性质 --\n");
    CHECK(mrpc_crc16(NULL, 0) == MRPC_CRC16_INIT, "空输入 CRC 应等于初值");
    const uint8_t abc[3] = {'A', 'B', 'C'};
    uint16_t crc_abc = mrpc_crc16(abc, 3);
    CHECK(crc_abc != 0, "CRC 不应恒为 0");
}

/* ---------- 测试 3：P0 缺陷回归 ---------- */

/*
 * S-1：已交付的帧不能被重复投递。
 *
 * 触发条件（复核报告纠正后的精确条件）：第二帧的半包长度 **≥ 12 字节**
 * （帧头已收全、能被 header_valid 识别）时才会走到半包分支。
 * 早期实现在半包分支把「已交付边界」清零，导致第一帧被重新扫到并再次投递。
 */
static void test_regress_no_duplicate_delivery(void)
{
    printf("\n=== 测试 3：S-1 已交付帧不重复投递 ===\n");

    uint8_t payload[64];
    for (size_t i = 0; i < sizeof(payload); i++) {
        payload[i] = (uint8_t)i;
    }

    uint8_t frame_a[256], frame_b[256];
    size_t len_a = mrpc_frame_build(frame_a, sizeof(frame_a), 1, 1, MRPC_MSG_REQUEST, payload, 8);
    size_t len_b = mrpc_frame_build(frame_b, sizeof(frame_b), 2, 2, MRPC_MSG_RESPONSE, payload, 4);

    mrpc_frame_parser p;
    mrpc_parse_result r;
    uint16_t m = 0;

    /* 半包前缀长度从 1 扫到 len_b-1：任何长度都不能把帧 A 再吐一次 */
    for (size_t prefix = 1; prefix < len_b; ++prefix) {
        mrpc_frame_parser_init(&p);

        /* 第一帧：完整喂入 */
        r = mrpc_frame_feed(&p, frame_a, len_a);
        CHECK(r == MRPC_PARSE_OK, "S-1 prefix=%zu: 第一帧应解析成功", prefix);
        m = 0;
        mrpc_frame_parse_header(p.buf, NULL, &m, NULL, NULL);
        CHECK(m == 1, "S-1 prefix=%zu: 第一帧 method_id 应为 1，得到 %u", prefix, m);

        /* 第二帧的半包 */
        r = mrpc_frame_feed(&p, frame_b, prefix);
        CHECK(r == MRPC_PARSE_NEED_MORE, "S-1 prefix=%zu: 半包不应返回 OK", prefix);

        /* 补齐第二帧 */
        r = mrpc_frame_feed(&p, frame_b + prefix, len_b - prefix);
        CHECK(r == MRPC_PARSE_OK, "S-1 prefix=%zu: 补齐后应解析出第二帧", prefix);
        m = 0;
        mrpc_frame_parse_header(p.buf, NULL, &m, NULL, NULL);
        CHECK(m == 2, "S-1 prefix=%zu: 第二帧 method_id 应为 2（不得重复投递第一帧），得到 %u",
              prefix, m);

        /* 再喂一次空数据：不应再有帧残留 */
        r = mrpc_frame_feed(&p, NULL, 0);
        CHECK(r == MRPC_PARSE_NEED_MORE, "S-1 prefix=%zu: 不应有多余帧", prefix);
    }
}

/*
 * S-2：单次喂入超过缓冲容量（256 字节）不得越界。
 * 早期实现的裁剪量 drop 可能大于 p->len，size_t 下溢后 memmove 越界写。
 */
static void test_regress_overflow_feed(void)
{
    printf("\n=== 测试 4：S-2 溢出喂入不越界 ===\n");

    mrpc_frame_parser p;
    mrpc_parse_result r;

    static uint8_t big[4096];
    for (size_t i = 0; i < sizeof(big); i++) {
        big[i] = (uint8_t)(i * 7u + 3u);
    }

    /* 单次喂入 600 字节（> 256） */
    mrpc_frame_parser_init(&p);
    r = mrpc_frame_feed(&p, big, 600);
    CHECK(r == MRPC_PARSE_OK || r == MRPC_PARSE_NEED_MORE || r == MRPC_PARSE_BAD,
          "S-2: 单次喂入 600 字节应返回合法状态码，得到 %d", (int)r);
    CHECK(p.len <= sizeof(p.buf), "S-2: 缓冲有效长度 %zu 不得超过容量 %zu", p.len,
          sizeof(p.buf));

    /* 喂入一个 312 字节的合法帧（payload 300 字节，帧长超上限） */
    uint8_t over[312];
    uint8_t pl[300];
    memset(pl, 0x5A, sizeof(pl));
    size_t n = mrpc_frame_build(over, sizeof(over), 9, 9, MRPC_MSG_REQUEST, pl, 300);
    CHECK(n == 312, "S-2: 应能组出 312 字节的帧");
    mrpc_frame_parser_init(&p);
    r = mrpc_frame_feed(&p, over, n);
    CHECK(r == MRPC_PARSE_NEED_MORE, "S-2: 超长帧头应被跳过，不应返回 OK");
    CHECK(p.len <= sizeof(p.buf), "S-2: 超长帧之后缓冲长度 %zu 不得超过容量 %zu", p.len,
          sizeof(p.buf));

    /* 反复喂满缓冲：确认状态机不会越界也不会死循环 */
    mrpc_frame_parser_init(&p);
    for (int i = 0; i < 64; i++) {
        r = mrpc_frame_feed(&p, big, 300);
        CHECK(p.len <= sizeof(p.buf), "S-2: 反复喂入后缓冲长度 %zu 超限", p.len);
        CHECK(p.delivered_len <= p.len, "S-2: 已交付长度 %zu 超过缓冲长度 %zu", p.delivered_len,
              p.len);
    }
}

/* S-7：payload == NULL 的各种组合 */
static void test_regress_null_payload(void)
{
    printf("\n=== 测试 5：S-7 payload == NULL 的组帧行为 ===\n");

    uint8_t out[64];
    size_t n;

    /* payload == NULL 且 payload_len > 0：必须拒绝（返回 0） */
    memset(out, 0xAB, sizeof(out));
    n = mrpc_frame_build_ex(out, sizeof(out), 1, 1, MRPC_MSG_REQUEST, 0u, NULL, 8);
    CHECK(n == 0, "S-7: payload==NULL 且 payload_len>0 必须返回 0，得到 %zu", n);

    /* 载荷区不得被写入任何内容 */
    int untouched = 1;
    for (size_t i = MRPC_FRAME_HEADER_SIZE; i < sizeof(out); i++) {
        if (out[i] != 0xAB) {
            untouched = 0;
        }
    }
    CHECK(untouched, "S-7: 拒绝组帧时不得写入载荷区");

    /* payload == NULL 且 payload_len == 0：正常组帧，且不得写载荷区 */
    memset(out, 0xAB, sizeof(out));
    n = mrpc_frame_build_ex(out, sizeof(out), 1, 1, MRPC_MSG_REQUEST, 0u, NULL, 0);
    CHECK(n == MRPC_FRAME_HEADER_SIZE, "S-7: payload==NULL 且 payload_len==0 应返回帧头长度，得到 %zu",
          n);
    untouched = 1;
    for (size_t i = MRPC_FRAME_HEADER_SIZE; i < sizeof(out); i++) {
        if (out[i] != 0xAB) {
            untouched = 0;
        }
    }
    CHECK(untouched, "S-7: 空载荷不得写入任何字节");

    mrpc_msg_type t;
    uint16_t mid = 0, rid = 0, plen = 0;
    CHECK(mrpc_frame_parse_header(out, &t, &mid, &rid, &plen) == 1, "S-7: 空载荷帧头应可解析");
    CHECK(plen == 0, "S-7: 空载荷帧的 length 字段应为 0，得到 %u", plen);
}

/*
 * issue #2：帧解析器的缓冲容量与单帧上限必须解耦。
 *
 * 旧实现里缓冲容量被钉死在单帧上限上，于是「一次读入量 + 缓冲内剩余
 * 字节 > 缓冲容量」时会丢弃最旧的字节 —— 而最旧的字节往往正好是一整帧的
 * **帧头**，这帧被整帧作废。精确边界：一次 feed 257 字节必丢，256 刚好安全。
 */
static void test_issue2_buffer_decoupled(void)
{
    printf("\n=== 测试 6：issue #2 缓冲容量与单帧上限解耦 ===\n");

    uint8_t payload[MRPC_MAX_FRAME_SIZE - MRPC_FRAME_HEADER_SIZE];
    memset(payload, 0xAB, sizeof(payload));

    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    size_t n = mrpc_frame_build(frame, sizeof(frame), 1, 1, MRPC_MSG_ONEWAY, payload,
                                 (uint16_t)sizeof(payload));
    CHECK(n == MRPC_MAX_FRAME_SIZE, "issue #2: 应能组出满帧，得到 %zu", n);

    /* 默认缓冲（= 2 倍单帧上限）必须扛住「满帧 + 1 字节」这个必丢边界 */
    {
        uint8_t buf[MRPC_MAX_FRAME_SIZE + 1];
        memcpy(buf, frame, n);
        buf[n] = 0x00;

        mrpc_frame_parser p;
        mrpc_frame_parser_init(&p);
        mrpc_parse_result r = mrpc_frame_feed(&p, buf, n + 1);
        CHECK(r == MRPC_PARSE_OK, "issue #2: 满帧+1 字节不应丢帧，得到 %d", (int)r);
        CHECK(p.delivered_len == n, "issue #2: 应交付整帧，得到 %zu", p.delivered_len);
    }

    /* 两个满帧一次喂入：旧实现会丢第 1 帧 */
    {
        uint8_t two[2 * MRPC_MAX_FRAME_SIZE];
        memcpy(two, frame, n);
        memcpy(two + n, frame, n);

        mrpc_frame_parser p;
        mrpc_frame_parser_init(&p);
        mrpc_parse_result r = mrpc_frame_feed(&p, two, 2 * n);
        CHECK(r == MRPC_PARSE_OK, "issue #2: 两个满帧一次喂入应返回 OK，得到 %d", (int)r);
        CHECK(p.delivered_len == n, "issue #2: 第 1 帧不应丢失，得到 %zu", p.delivered_len);
    }

    /* 默认缓冲容量必须大于单帧上限（否则「解耦」只是名义上的） */
    CHECK(MRPC_FRAME_BUF_SIZE > MRPC_MAX_FRAME_SIZE,
          "issue #2: 默认缓冲容量 %u 应大于单帧上限 %u", (unsigned)MRPC_FRAME_BUF_SIZE,
          (unsigned)MRPC_MAX_FRAME_SIZE);
}

/*
 * issue #2 配套：「帧超长」判定按单帧上限算，不是按缓冲容量。
 *
 * 缓冲容量大于单帧上限是常态（大缓冲为了容下粘包）。若「帧超长」按
 * 缓冲容量判，一个 payload_len 略大于单帧上限的帧会被误判为
 * 「合法但没收全」而永久卡在缓冲里 —— 帧永远吐不出来。
 */
static void test_issue2_frame_length_vs_buffer(void)
{
    printf("\n=== 测试 7：issue #2 帧长上限与缓冲容量是两回事 ===\n");

    /* 造一帧 payload 超过单帧上限、但帧头 CRC 合法的帧 */
    uint8_t over[MRPC_FRAME_HEADER_SIZE + 8];
    size_t n = mrpc_frame_build(over, sizeof(over), 3, 3, MRPC_MSG_REQUEST, NULL, 0);
    CHECK(n == MRPC_FRAME_HEADER_SIZE, "issue #2: 应能组出空载荷帧，得到 %zu", n);
    over[MRPC_OFF_LENGTH] = 0xFF;
    over[MRPC_OFF_LENGTH + 1] = 0xFF; /* payload_len = 65535 */
    uint16_t crc = mrpc_crc16(over, MRPC_OFF_HDR_CRC);
    over[MRPC_OFF_HDR_CRC] = (uint8_t)(crc & 0xFF);
    over[MRPC_OFF_HDR_CRC + 1] = (uint8_t)(crc >> 8);

    /* 后面跟一帧真帧：坏帧头必须被跳过，真帧仍要取出 */
    uint8_t good[64];
    uint8_t pl[4];
    memset(pl, 0x11, sizeof(pl));
    size_t gn = mrpc_frame_build(good, sizeof(good), 4, 4, MRPC_MSG_RESPONSE, pl, 4);

    uint8_t both[MRPC_FRAME_HEADER_SIZE + 8 + 64];
    memcpy(both, over, n);
    memcpy(both + n, good, gn);

    mrpc_frame_parser p;
    mrpc_frame_parser_init(&p);
    mrpc_parse_result r = mrpc_frame_feed(&p, both, n + gn);
    CHECK(r == MRPC_PARSE_OK, "issue #2: 跳过超长帧头后应返回 OK，得到 %d", (int)r);
    CHECK(p.delivered_len == gn, "issue #2: 应交付后面那帧，得到 %zu", p.delivered_len);
}

int main(int argc, char **argv)
{
    const char *vec_path = (argc > 1) ? argv[1] : "tests/vectors.json";

    printf("minirpc 帧格式层测试\n");
    printf("===================\n");

    test_vectors(vec_path);
    test_parser_behaviors();
    test_regress_no_duplicate_delivery();
    test_regress_overflow_feed();
    test_regress_null_payload();
    test_issue2_buffer_decoupled();
    test_issue2_frame_length_vs_buffer();

    printf("\n===================\n");
    printf("通过 %d，失败 %d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
