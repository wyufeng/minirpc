/* 本文件由 tools/gen.py 自动生成，请勿手工修改 */
#include "mrpc_service.h"

#include <pb_decode.h>
#include <pb_encode.h>

#include <string.h>

/* ------------------------------------------------------------ nanopb 编解码
 *
 * 每个方法两个薄包装：请求侧 decode，响应侧 encode。
 * pb_decode 会把未出现的字段置为默认值，
 * 但 char 数组的尾部残留不会清零，所以先 memset 整个目标结构体，
 * 保证解码结果与发送端逐字节可比。
 */

static int mrpc_encode_Device_getInfo(const void *result, uint8_t *buf,
                                         uint16_t cap, uint16_t *out_len)
{
    pb_ostream_t s = pb_ostream_from_buffer(buf, (size_t)cap);
    if (!pb_encode(&s, &minirpc_DeviceInfo_msg, (const minirpc_DeviceInfo *)result)) {
        return -1;
    }
    *out_len = (uint16_t)s.bytes_written;
    return 0;
}

static int mrpc_decode_Device_setLed(const uint8_t *buf, uint16_t len,
                                         void *args)
{
    memset(args, 0, sizeof(minirpc_SetLedReq));
    pb_istream_t s = pb_istream_from_buffer(buf, (size_t)len);
    if (!pb_decode(&s, &minirpc_SetLedReq_msg, (minirpc_SetLedReq *)args)) {
        return -1;
    }
    return 0;
}

static int mrpc_encode_Device_setLed(const void *result, uint8_t *buf,
                                         uint16_t cap, uint16_t *out_len)
{
    pb_ostream_t s = pb_ostream_from_buffer(buf, (size_t)cap);
    if (!pb_encode(&s, &minirpc_IntResult_msg, (const minirpc_IntResult *)result)) {
        return -1;
    }
    *out_len = (uint16_t)s.bytes_written;
    return 0;
}

static int mrpc_encode_Device_scanStart(const void *result, uint8_t *buf,
                                         uint16_t cap, uint16_t *out_len)
{
    pb_ostream_t s = pb_ostream_from_buffer(buf, (size_t)cap);
    if (!pb_encode(&s, &minirpc_IntResult_msg, (const minirpc_IntResult *)result)) {
        return -1;
    }
    *out_len = (uint16_t)s.bytes_written;
    return 0;
}

static int mrpc_decode_Device_scanGet(const uint8_t *buf, uint16_t len,
                                         void *args)
{
    memset(args, 0, sizeof(minirpc_IntResult));
    pb_istream_t s = pb_istream_from_buffer(buf, (size_t)len);
    if (!pb_decode(&s, &minirpc_IntResult_msg, (minirpc_IntResult *)args)) {
        return -1;
    }
    return 0;
}

static int mrpc_encode_Device_scanGet(const void *result, uint8_t *buf,
                                         uint16_t cap, uint16_t *out_len)
{
    pb_ostream_t s = pb_ostream_from_buffer(buf, (size_t)cap);
    if (!pb_encode(&s, &minirpc_ScanResult_msg, (const minirpc_ScanResult *)result)) {
        return -1;
    }
    *out_len = (uint16_t)s.bytes_written;
    return 0;
}

static int mrpc_decode_Motor_setSpeed(const uint8_t *buf, uint16_t len,
                                         void *args)
{
    memset(args, 0, sizeof(minirpc_FloatValue));
    pb_istream_t s = pb_istream_from_buffer(buf, (size_t)len);
    if (!pb_decode(&s, &minirpc_FloatValue_msg, (minirpc_FloatValue *)args)) {
        return -1;
    }
    return 0;
}

static int mrpc_encode_Motor_setSpeed(const void *result, uint8_t *buf,
                                         uint16_t cap, uint16_t *out_len)
{
    pb_ostream_t s = pb_ostream_from_buffer(buf, (size_t)cap);
    if (!pb_encode(&s, &minirpc_IntResult_msg, (const minirpc_IntResult *)result)) {
        return -1;
    }
    *out_len = (uint16_t)s.bytes_written;
    return 0;
}

static int mrpc_encode_Motor_getSpeed(const void *result, uint8_t *buf,
                                         uint16_t cap, uint16_t *out_len)
{
    pb_ostream_t s = pb_ostream_from_buffer(buf, (size_t)cap);
    if (!pb_encode(&s, &minirpc_FloatValue_msg, (const minirpc_FloatValue *)result)) {
        return -1;
    }
    *out_len = (uint16_t)s.bytes_written;
    return 0;
}

static int mrpc_encode_Motor_calibrate(const void *result, uint8_t *buf,
                                         uint16_t cap, uint16_t *out_len)
{
    pb_ostream_t s = pb_ostream_from_buffer(buf, (size_t)cap);
    if (!pb_encode(&s, &minirpc_IntResult_msg, (const minirpc_IntResult *)result)) {
        return -1;
    }
    *out_len = (uint16_t)s.bytes_written;
    return 0;
}

/* ------------------------------------------------------------ 调用适配
 *
 * 框架的方法表用无类型的函数指针（const void* / void*），
 * 这里为每个方法生成一个薄适配层，负责把void*转回具体消息类型。
 */

static int mrpc_call_Device_getInfo(const void *args, void *result)
{
    (void)args;
    return mrpc_impl_Device_getInfo((minirpc_DeviceInfo *)result);
}

static int mrpc_call_Device_setLed(const void *args, void *result)
{
    return mrpc_impl_Device_setLed((const minirpc_SetLedReq *)args, (minirpc_IntResult *)result);
}

static int mrpc_call_Device_scanStart(const void *args, void *result)
{
    (void)args;
    return mrpc_impl_Device_scanStart((minirpc_IntResult *)result);
}

static int mrpc_call_Device_scanGet(const void *args, void *result)
{
    return mrpc_impl_Device_scanGet((const minirpc_IntResult *)args, (minirpc_ScanResult *)result);
}

static int mrpc_call_Motor_setSpeed(const void *args, void *result)
{
    return mrpc_impl_Motor_setSpeed((const minirpc_FloatValue *)args, (minirpc_IntResult *)result);
}

static int mrpc_call_Motor_getSpeed(const void *args, void *result)
{
    (void)args;
    return mrpc_impl_Motor_getSpeed((minirpc_FloatValue *)result);
}

static int mrpc_call_Motor_calibrate(const void *args, void *result)
{
    (void)args;
    return mrpc_impl_Motor_calibrate((minirpc_IntResult *)result);
}

/* ------------------------------------------------------------ 方法表 */
const mrpc_method_entry mrpc_methods[] = {
    {
        MRPC_MID_Device_getInfo, "Device", "getInfo",
        0u, (uint16_t)sizeof(minirpc_DeviceInfo), 0u, 1u,
        NULL, mrpc_encode_Device_getInfo,
        0u, (uint16_t)sizeof(minirpc_DeviceInfo),
        mrpc_call_Device_getInfo,
        0u
    },
    {
        MRPC_MID_Device_setLed, "Device", "setLed",
        (uint16_t)sizeof(minirpc_SetLedReq), (uint16_t)sizeof(minirpc_IntResult), 1u, 1u,
        mrpc_decode_Device_setLed, mrpc_encode_Device_setLed,
        (uint16_t)sizeof(minirpc_SetLedReq), (uint16_t)sizeof(minirpc_IntResult),
        mrpc_call_Device_setLed,
        0u
    },
    {
        MRPC_MID_Device_scanStart, "Device", "scanStart",
        0u, (uint16_t)sizeof(minirpc_IntResult), 0u, 1u,
        NULL, mrpc_encode_Device_scanStart,
        0u, (uint16_t)sizeof(minirpc_IntResult),
        mrpc_call_Device_scanStart,
        1u
    },
    {
        MRPC_MID_Device_scanGet, "Device", "scanGet",
        (uint16_t)sizeof(minirpc_IntResult), (uint16_t)sizeof(minirpc_ScanResult), 0u, 1u,
        mrpc_decode_Device_scanGet, mrpc_encode_Device_scanGet,
        (uint16_t)sizeof(minirpc_IntResult), (uint16_t)sizeof(minirpc_ScanResult),
        mrpc_call_Device_scanGet,
        0u
    },
    {
        MRPC_MID_Motor_setSpeed, "Motor", "setSpeed",
        (uint16_t)sizeof(minirpc_FloatValue), (uint16_t)sizeof(minirpc_IntResult), 0u, 1u,
        mrpc_decode_Motor_setSpeed, mrpc_encode_Motor_setSpeed,
        (uint16_t)sizeof(minirpc_FloatValue), (uint16_t)sizeof(minirpc_IntResult),
        mrpc_call_Motor_setSpeed,
        0u
    },
    {
        MRPC_MID_Motor_getSpeed, "Motor", "getSpeed",
        0u, (uint16_t)sizeof(minirpc_FloatValue), 0u, 1u,
        NULL, mrpc_encode_Motor_getSpeed,
        0u, (uint16_t)sizeof(minirpc_FloatValue),
        mrpc_call_Motor_getSpeed,
        0u
    },
    {
        MRPC_MID_Motor_calibrate, "Motor", "calibrate",
        0u, (uint16_t)sizeof(minirpc_IntResult), 0u, 1u,
        NULL, mrpc_encode_Motor_calibrate,
        0u, (uint16_t)sizeof(minirpc_IntResult),
        mrpc_call_Motor_calibrate,
        1u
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
