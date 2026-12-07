/*
 * minirpc - 真实消息结构体的「装得下」编译期断言（S-3 配套）
 *
 * 背景
 * ----------------------------------------------------------------------
 * S-3 的根因是：解码暂存区（mrpc_scratch）按「帧长」分配，而生成代码的
 * decode 回调按 **消息结构体的大小** 清零（memset(args, 0, sizeof(T))）。
 * 两者毫无关系，于是只要有一个方法的结构体超过暂存区容量，
 * 解码就会把栈写穿。
 *
 * 修复分两层：
 *   1. 编译期：MRPC_STATIC_ASSERT(MRPC_SCRATCH_CAPACITY >= MRPC_MAX_STRUCT_SIZE)
 *      （见 src/minirpc.c）——保证「旋钮」层面自洽。
 *   2. 运行期：解码前用方法表声明的结构体大小做硬校验，超限直接拒绝
 *      （见 src/minirpc.c 的 method_fits_scratch）。
 *
 * 但第 1 层只保证「暂存区 ≥ 声明的上限」，并没有保证
 * **真实生成出来的消息结构体**确实放得下。本测试补上这一环：
 *   - 编译期：对真实生成的结构体（build/gen/minirpc.pb.h）逐个断言
 *     sizeof(T) <= MRPC_SCRATCH_BYTES。任何一个结构体超限 → 编译直接失败，
 *     不需要等到运行时才发现。
 *   - 运行期：遍历**真实的方法表**（bench/esp32-c5/gen/mrpc_service.c），
 *     校验每一项声明的 args_size / ret_size / layout_*_size
 *     与真实结构体大小一致、且不超过暂存区；
 *     再用真实的 decode 回调往一个恰好 MRPC_SCRATCH_BYTES 大小的缓冲里写，
 *     验证不会越界（配合 ASAN 即可抓到任何写穿）。
 *
 * 编译：
 *   gcc -std=c99 -Wall -Wextra -Iinclude -Ibuild/gen -Ithird_party/nanopb \
 *       -Ibench/esp32-c5/gen tests/test_struct_fit.c \
 *       src/minirpc.c src/minirpc_frame.c src/minirpc_link.c \
 *       bench/esp32-c5/gen/mrpc_service.c build/gen/minirpc.pb.c \
 *       third_party/nanopb/pb_*.c -o test_struct_fit
 */

#include "minirpc.h"
#include "minirpc_assert.h"
#include "mrpc_service.h"
#include "minirpc.pb.h"

#include <stdio.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, fmt, ...)                             \
    do                                                    \
    {                                                     \
        if (cond)                                         \
        {                                                 \
            g_pass++;                                     \
        }                                                 \
        else                                              \
        {                                                 \
            g_fail++;                                     \
            printf("  [FAIL] " fmt "\n", ##__VA_ARGS__); \
        }                                                 \
    } while (0)

/* ------------------------------------------------------------ 编译期断言
 *
 * 这一组断言才是本测试的核心：真实生成的结构体必须放得下解码暂存区。
 * 有人把某个消息改成大结构体（比如 char blob[512]）时，
 * 编译在这里就失败，而不是等到设备上把栈写穿。
 */
MRPC_STATIC_ASSERT(sizeof(minirpc_Void) <= MRPC_SCRATCH_BYTES,
                   "minirpc_Void 放不进解码暂存区");
MRPC_STATIC_ASSERT(sizeof(minirpc_SetLedReq) <= MRPC_SCRATCH_BYTES,
                   "minirpc_SetLedReq 放不进解码暂存区");
MRPC_STATIC_ASSERT(sizeof(minirpc_IntResult) <= MRPC_SCRATCH_BYTES,
                   "minirpc_IntResult 放不进解码暂存区");
MRPC_STATIC_ASSERT(sizeof(minirpc_FloatValue) <= MRPC_SCRATCH_BYTES,
                   "minirpc_FloatValue 放不进解码暂存区");
MRPC_STATIC_ASSERT(sizeof(minirpc_DeviceInfo) <= MRPC_SCRATCH_BYTES,
                   "minirpc_DeviceInfo 放不进解码暂存区");
MRPC_STATIC_ASSERT(sizeof(minirpc_ScanResult) <= MRPC_SCRATCH_BYTES,
                   "minirpc_ScanResult 放不进解码暂存区");
MRPC_STATIC_ASSERT(sizeof(minirpc_StatusFrame) <= MRPC_SCRATCH_BYTES,
                   "minirpc_StatusFrame 放不进解码暂存区");

/* 结构体也不能超过方法表允许的上限（两个旋钮要一致） */
MRPC_STATIC_ASSERT(sizeof(minirpc_DeviceInfo) <= MRPC_MAX_STRUCT_SIZE,
                   "minirpc_DeviceInfo 超过 MRPC_MAX_STRUCT_SIZE");
MRPC_STATIC_ASSERT(sizeof(minirpc_StatusFrame) <= MRPC_MAX_STRUCT_SIZE,
                   "minirpc_StatusFrame 超过 MRPC_MAX_STRUCT_SIZE");

/* ------------------------------------------------------------ 方法实现桩
 *
 * mrpc_service.c（生成物）会调用这些业务实现；本测试只关心结构体尺寸，
 * 所以给出空实现即可。
 */
int mrpc_impl_Device_getInfo(minirpc_DeviceInfo *result)
{
    if (result != NULL) {
        memset(result, 0, sizeof(*result));
    }
    return MRPC_OK;
}

int mrpc_impl_Device_setLed(const minirpc_SetLedReq *args, minirpc_IntResult *result)
{
    (void)args;
    if (result != NULL) {
        memset(result, 0, sizeof(*result));
    }
    return MRPC_OK;
}

int mrpc_impl_Device_scanStart(minirpc_IntResult *result)
{
    if (result != NULL) {
        memset(result, 0, sizeof(*result));
    }
    return MRPC_OK;
}

int mrpc_impl_Device_scanGet(const minirpc_IntResult *args, minirpc_ScanResult *result)
{
    (void)args;
    if (result != NULL) {
        memset(result, 0, sizeof(*result));
    }
    return MRPC_OK;
}

int mrpc_impl_Motor_setSpeed(const minirpc_FloatValue *args, minirpc_IntResult *result)
{
    (void)args;
    if (result != NULL) {
        memset(result, 0, sizeof(*result));
    }
    return MRPC_OK;
}

int mrpc_impl_Motor_getSpeed(minirpc_FloatValue *result)
{
    if (result != NULL) {
        memset(result, 0, sizeof(*result));
    }
    return MRPC_OK;
}

int mrpc_impl_Motor_calibrate(minirpc_IntResult *result)
{
    if (result != NULL) {
        memset(result, 0, sizeof(*result));
    }
    return MRPC_OK;
}

/* ------------------------------------------------------------ 用例 */

/* 方法表声明的结构体尺寸 vs 真实结构体大小 */
static void test_method_table_matches_real_structs(void)
{
    printf("\n=== 用例 1：方法表声明的尺寸与真实结构体一致 ===\n");

    struct {
        uint16_t mid;
        const char *name;
        size_t args_size;
        size_t ret_size;
    } expect[] = {
        {MRPC_MID_Device_getInfo, "Device.getInfo", 0u, sizeof(minirpc_DeviceInfo)},
        {MRPC_MID_Device_setLed, "Device.setLed", sizeof(minirpc_SetLedReq),
         sizeof(minirpc_IntResult)},
        {MRPC_MID_Device_scanStart, "Device.scanStart", 0u, sizeof(minirpc_IntResult)},
        {MRPC_MID_Device_scanGet, "Device.scanGet", sizeof(minirpc_IntResult),
         sizeof(minirpc_ScanResult)},
        {MRPC_MID_Motor_setSpeed, "Motor.setSpeed", sizeof(minirpc_FloatValue),
         sizeof(minirpc_IntResult)},
        {MRPC_MID_Motor_getSpeed, "Motor.getSpeed", 0u, sizeof(minirpc_FloatValue)},
        {MRPC_MID_Motor_calibrate, "Motor.calibrate", 0u, sizeof(minirpc_IntResult)},
    };

    CHECK(mrpc_method_count == (uint16_t)(sizeof(expect) / sizeof(expect[0])),
          "方法数量应与预期一致：得到 %u，期望 %zu", (unsigned)mrpc_method_count,
          sizeof(expect) / sizeof(expect[0]));

    for (size_t i = 0; i < sizeof(expect) / sizeof(expect[0]); ++i) {
        const mrpc_method_entry *m = mrpc_method_find(expect[i].mid);
        CHECK(m != NULL, "%s: 应能查到方法", expect[i].name);
        if (m == NULL) {
            continue;
        }
        CHECK((size_t)m->args_size == expect[i].args_size, "%s: args_size 应为 %zu，得到 %u",
              expect[i].name, expect[i].args_size, (unsigned)m->args_size);
        CHECK((size_t)m->ret_size == expect[i].ret_size, "%s: ret_size 应为 %zu，得到 %u",
              expect[i].name, expect[i].ret_size, (unsigned)m->ret_size);
        CHECK((size_t)m->layout_args_size == expect[i].args_size, "%s: layout_args_size 应为 %zu",
              expect[i].name, expect[i].args_size);
        CHECK((size_t)m->layout_ret_size == expect[i].ret_size, "%s: layout_ret_size 应为 %zu",
              expect[i].name, expect[i].ret_size);
    }
}

/* 所有方法声明的结构体尺寸都必须放得进暂存区 */
static void test_method_table_fits_scratch(void)
{
    printf("\n=== 用例 2：所有方法声明的尺寸都放得进暂存区 ===\n");

    int rc = mrpc_method_table_check();
    CHECK(rc == MRPC_OK, "方法表自检应通过，得到 %d", rc);

    for (uint16_t i = 0; i < mrpc_method_count; ++i) {
        const mrpc_method_entry *m = &mrpc_methods[i];
        CHECK((size_t)m->args_size <= MRPC_SCRATCH_BYTES, "%s: args_size %u 超过暂存区 %u",
              m->name, (unsigned)m->args_size, (unsigned)MRPC_SCRATCH_BYTES);
        CHECK((size_t)m->ret_size <= MRPC_SCRATCH_BYTES, "%s: ret_size %u 超过暂存区 %u", m->name,
              (unsigned)m->ret_size, (unsigned)MRPC_SCRATCH_BYTES);
        CHECK((size_t)m->layout_args_size <= MRPC_SCRATCH_BYTES, "%s: layout_args_size %u 超限",
              m->name, (unsigned)m->layout_args_size);
        CHECK((size_t)m->layout_ret_size <= MRPC_SCRATCH_BYTES, "%s: layout_ret_size %u 超限", m->name,
              (unsigned)m->layout_ret_size);
    }
}

/* 用真实的 decode 回调往「刚好够大」的缓冲里写，验证不越界 */
static void test_real_decode_does_not_overflow(void)
{
    printf("\n=== 用例 3：真实 decode 回调不写穿暂存区 ===\n");

    /*
     * 缓冲大小恰好等于暂存区容量，后面接一段哨兵区：
     * decode 若越界写入，哨兵区会被改写（ASAN 也会直接报错）。
     */
    enum { GUARD_SIZE = 64 };
    static uint8_t scratch[MRPC_SCRATCH_BYTES + GUARD_SIZE];

    for (uint16_t i = 0; i < mrpc_method_count; ++i) {
        const mrpc_method_entry *m = &mrpc_methods[i];
        if (m->decode == NULL) {
            continue; /* 无请求消息的方法没有 decode */
        }

        /* 清成 0xA5：哨兵区若被改写，说明写越界了 */
        memset(scratch, 0xA5, sizeof(scratch));

        uint8_t payload[16];
        memset(payload, 0x00, sizeof(payload));

        /* 解码失败与否不重要：重要的是它不能写出 scratch 之外 */
        (void)m->decode(payload, (uint16_t)sizeof(payload), scratch);

        int guard_intact = 1;
        for (size_t k = 0; k < GUARD_SIZE; ++k) {
            if (scratch[MRPC_SCRATCH_BYTES + k] != 0xA5u) {
                guard_intact = 0;
            }
        }
        CHECK(guard_intact, "%s: decode 不得写出暂存区（哨兵区被改写）", m->name);
    }
}

int main(void)
{
    printf("minirpc 真实消息结构体适配测试（S-3 配套编译期断言）\n");
    printf("=====================================================\n");
    printf("MRPC_SCRATCH_BYTES   = %u\n", (unsigned)MRPC_SCRATCH_BYTES);
    printf("MRPC_MAX_STRUCT_SIZE = %u\n", (unsigned)MRPC_MAX_STRUCT_SIZE);
    printf("sizeof(minirpc_DeviceInfo)  = %zu\n", sizeof(minirpc_DeviceInfo));
    printf("sizeof(minirpc_StatusFrame) = %zu\n", sizeof(minirpc_StatusFrame));

    test_method_table_matches_real_structs();
    test_method_table_fits_scratch();
    test_real_decode_does_not_overflow();

    printf("\n=====================================================\n");
    printf("通过 %d，失败 %d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
