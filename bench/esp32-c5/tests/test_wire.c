/*
 * minirpc - WIRE 线格式跨语言一致性测试（C 侧 nanopb）
 *
 * 目的：验证 **C 侧 nanopb 与 Python 侧 protobuf 产出完全相同的字节**。
 *
 * 做法：
 *   1. bench/esp32-c5/tests/gen_wire_vectors.py 用 Python 的 protobuf 运行时生成黄金向量
 *      （bench/esp32-c5/tests/wire_vectors.json）；
 *   2. 本测试读同一份 JSON，用 nanopb 解码后再重新编码，
 *      要求重编码结果与 Python 产出的字节逐字节相同。
 *
 * 只要两端的字段号、字段类型、或 protobuf3「默认值不编码」规则有任何差异，
 * 重编码结果就会不同，测试立即失败。
 *
 * 另外验证两条健壮性：
 *   - 截断的字节流必须解码失败（不能解出半截数据）
 *   - 超出 max_size 的字符串必须解码失败（不能写越界）
 *
 * 运行：
 *   ./test_wire bench/esp32-c5/tests/wire_vectors.json
 */

#include "minirpc.pb.h"

#include <pb_decode.h>
#include <pb_encode.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, fmt, ...)                              \
    do                                                     \
    {                                                      \
        if (cond)                                          \
        {                                                  \
            g_pass++;                                      \
        }                                                  \
        else                                               \
        {                                                  \
            g_fail++;                                      \
            printf("  [FAIL] " fmt "\n", ##__VA_ARGS__);  \
        }                                                  \
    } while (0)

/* 对齐用的暂存区：解码目标含 float/uint32 成员，必须 8 字节对齐 */
typedef union
{
    uint64_t align_;
    uint8_t bytes_[256];
} scratch_t;

/* ---------------- 消息表：按 proto 消息名索引 nanopb 描述符 ---------------- */

typedef struct
{
    const char *name;
    const pb_msgdesc_t *desc;
    size_t size;
} msg_info_t;

static const msg_info_t g_msgs[] = {
    {"Void", &minirpc_Void_msg, sizeof(minirpc_Void)},
    {"SetLedReq", &minirpc_SetLedReq_msg, sizeof(minirpc_SetLedReq)},
    {"IntResult", &minirpc_IntResult_msg, sizeof(minirpc_IntResult)},
    {"FloatValue", &minirpc_FloatValue_msg, sizeof(minirpc_FloatValue)},
    {"DeviceInfo", &minirpc_DeviceInfo_msg, sizeof(minirpc_DeviceInfo)},
    {"ScanResult", &minirpc_ScanResult_msg, sizeof(minirpc_ScanResult)},
    {"StatusFrame", &minirpc_StatusFrame_msg, sizeof(minirpc_StatusFrame)},
};

static const msg_info_t *find_msg(const char *name)
{
    for (size_t i = 0; i < sizeof(g_msgs) / sizeof(g_msgs[0]); ++i)
    {
        if (strcmp(g_msgs[i].name, name) == 0)
        {
            return &g_msgs[i];
        }
    }
    return NULL;
}

/* ---------------- 极简 JSON 提取（沿用 test_frame.c 的做法） ---------------- */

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

static int json_find_str(const char *text, const char *key, char *out, size_t out_cap)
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

static int hex_to_bytes(const char *hex, uint8_t *out, size_t cap, size_t *out_len)
{
    size_t n = strlen(hex);
    if (n % 2u != 0u || n / 2u > cap)
    {
        return 0;
    }
    for (size_t i = 0; i < n; i += 2)
    {
        int hi, lo;
        if (sscanf(hex + i, "%1x%1x", &hi, &lo) != 2)
        {
            return 0;
        }
        out[i / 2] = (uint8_t)((hi << 4) | lo);
    }
    *out_len = n / 2u;
    return 1;
}

/* ---------------- 测试 1：解码 → 重编码，与 Python 字节完全一致 ---------------- */

static void test_roundtrip(const char *path)
{
    printf("\n=== 测试 1：C(nanopb) / Python(protobuf) 字节一致性 ===\n");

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

        const char *next = strstr(name_p, "\"name\": \"");
        size_t seg_len = (next != NULL) ? (size_t)(next - name_p) : strlen(name_p);
        char *seg = (char *)malloc(seg_len + 1);
        memcpy(seg, name_p, seg_len);
        seg[seg_len] = '\0';

        char msg_name[128];
        char hex[1024];
        if (!json_find_str(seg, "msg", msg_name, sizeof(msg_name)) ||
            !json_find_hex(seg, "hex", hex, sizeof(hex)))
        {
            printf("  [FAIL] 向量 %s 解析失败\n", name);
            g_fail++;
            free(seg);
            break;
        }

        const msg_info_t *mi = find_msg(msg_name);
        if (mi == NULL)
        {
            printf("  [FAIL] 未知消息类型 %s\n", msg_name);
            g_fail++;
            free(seg);
            break;
        }

        uint8_t expect[256];
        size_t expect_len = 0;
        if (!hex_to_bytes(hex, expect, sizeof(expect), &expect_len))
        {
            printf("  [FAIL] 向量 %s 的 hex 解析失败\n", name);
            g_fail++;
            free(seg);
            break;
        }

        /* 解码 */
        scratch_t sc;
        memset(&sc, 0, sizeof(sc));
        pb_istream_t is = pb_istream_from_buffer(expect, expect_len);
        int ok = pb_decode(&is, mi->desc, sc.bytes_) ? 1 : 0;
        CHECK(ok, "%s: nanopb 解码失败", name);

        if (ok)
        {
            /* 重编码 */
            uint8_t again[256];
            pb_ostream_t os = pb_ostream_from_buffer(again, sizeof(again));
            int enc_ok = pb_encode(&os, mi->desc, sc.bytes_) ? 1 : 0;
            CHECK(enc_ok, "%s: nanopb 重编码失败", name);
            if (enc_ok)
            {
                CHECK(os.bytes_written == expect_len, "%s: 重编码长度不一致 C=%zu Python=%zu", name,
                      (size_t)os.bytes_written, expect_len);
                if (os.bytes_written == expect_len)
                {
                    CHECK(memcmp(again, expect, expect_len) == 0, "%s: 重编码字节与 Python 不一致",
                          name);
                }
            }
        }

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

/* ---------------- 测试 2：C 侧编码结果与 Python 产出的字节直接比对 ---------------- */

static void test_encode_matches_python(void)
{
    printf("\n=== 测试 2：C 侧编码结果与 Python 向量直接比对 ===\n");

    /* 与 bench/esp32-c5/tests/gen_wire_vectors.py 里的 DeviceInfo/normal 取值一致 */
    minirpc_DeviceInfo info;
    memset(&info, 0, sizeof(info));
    info.model = 0x12345678u;
    strncpy(info.name, "minirpc-dev", sizeof(info.name) - 1);
    info.temp = 36.5f;

    uint8_t buf[64];
    pb_ostream_t os = pb_ostream_from_buffer(buf, sizeof(buf));
    CHECK(pb_encode(&os, &minirpc_DeviceInfo_msg, &info) ? 1 : 0, "DeviceInfo 编码成功");

    /* Python 侧产出的字节：08 f8acd191 01 12 0b 6d696e697270632d646576 1d 00001242 */
    static const uint8_t expect[] = {0x08, 0xf8, 0xac, 0xd1, 0x91, 0x01, 0x12, 0x0b, 0x6d, 0x69,
                                     0x6e, 0x69, 0x72, 0x70, 0x63, 0x2d, 0x64, 0x65, 0x76, 0x1d,
                                     0x00, 0x00, 0x12, 0x42};
    CHECK(os.bytes_written == sizeof(expect), "DeviceInfo 长度与 Python 一致 C=%zu Python=%zu",
          (size_t)os.bytes_written, sizeof(expect));
    if (os.bytes_written == sizeof(expect))
    {
        CHECK(memcmp(buf, expect, sizeof(expect)) == 0, "DeviceInfo 字节与 Python 完全一致");
    }
}

/* ---------------- 测试 3：畸形输入必须解码失败 ---------------- */

static void test_malformed(void)
{
    printf("\n=== 测试 3：畸形输入拒绝 ===\n");

    scratch_t sc;

    /* 3.1 截断的 varint：标签说长度 10，但实际只有 2 字节 */
    {
        uint8_t bad[] = {0x12, 0x0a, 0x61};
        memset(&sc, 0, sizeof(sc));
        pb_istream_t is = pb_istream_from_buffer(bad, sizeof(bad));
        CHECK(pb_decode(&is, &minirpc_DeviceInfo_msg, sc.bytes_) ? 0 : 1, "截断的字符串被拒绝");
    }

    /* 3.2 字符串超出 max_size(32)：必须拒绝而不是写越界 */
    {
        uint8_t bad[80];
        size_t n = 0;
        bad[n++] = 0x12;              /* field 2 (name), wire type 2 */
        bad[n++] = 64;               /* 长度 64 > 32 */
        for (size_t i = 0; i < 64; ++i)
        {
            bad[n++] = (uint8_t)('a' + (i % 26));
        }
        memset(&sc, 0, sizeof(sc));
        pb_istream_t is = pb_istream_from_buffer(bad, n);
        CHECK(pb_decode(&is, &minirpc_DeviceInfo_msg, sc.bytes_) ? 0 : 1,
              "超长字符串被拒绝（未写越界）");
    }

    /* 3.3 未知字段号：protobuf 规定跳过，不应导致失败 */
    {
        uint8_t odd[] = {0xf8, 0x01, 0x2a}; /* field 31, varint 42 */
        memset(&sc, 0, sizeof(sc));
        pb_istream_t is = pb_istream_from_buffer(odd, sizeof(odd));
        CHECK(pb_decode(&is, &minirpc_DeviceInfo_msg, sc.bytes_) ? 1 : 0, "未知字段被跳过而非报错");
    }
}

int main(int argc, char **argv)
{
    printf("=== minirpc WIRE 线格式一致性测试 ===\n");

    const char *path = (argc > 1) ? argv[1] : "bench/esp32-c5/tests/wire_vectors.json";

    test_roundtrip(path);
    test_encode_matches_python();
    test_malformed();

    printf("\n通过 %d，失败 %d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
