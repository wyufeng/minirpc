/* 本文件由 tools/gen.py 自动生成，请勿手工修改 */
/* 数据源：bench/esp32-c5/idl/minirpc.proto + bench/esp32-c5/idl/minirpc.options */
#ifndef MRPC_SERVICE_H
#define MRPC_SERVICE_H

#include "minirpc.h"
#include "minirpc.pb.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 方法 ID：来自 .proto 的 (minirpc.mrpc_method_id) 选项。
   显式分配，插入新方法不会导致既有方法号重排。 */
#define MRPC_MID_Device_getInfo 1u
#define MRPC_MID_Device_setLed 2u
#define MRPC_MID_Device_scanStart 3u
#define MRPC_MID_Device_scanGet 4u
#define MRPC_MID_Motor_setSpeed 5u
#define MRPC_MID_Motor_getSpeed 6u
#define MRPC_MID_Motor_calibrate 7u

/* ------------------------------------------------------------ 实现原型
 *
 * 用户在业务代码中实现这些函数：
 *   - 请求消息无字段 → 不带 args 参数
 *   - 响应消息无字段 → 不带 result 参数
 * 返回 MRPC_OK 表示成功，其余值作为错误码回给调用方。
 */
int mrpc_impl_Device_getInfo(minirpc_DeviceInfo *result);
int mrpc_impl_Device_setLed(const minirpc_SetLedReq *args, minirpc_IntResult *result);
int mrpc_impl_Device_scanStart(minirpc_IntResult *result);
int mrpc_impl_Device_scanGet(const minirpc_IntResult *args, minirpc_ScanResult *result);
int mrpc_impl_Motor_setSpeed(const minirpc_FloatValue *args, minirpc_IntResult *result);
int mrpc_impl_Motor_getSpeed(minirpc_FloatValue *result);
int mrpc_impl_Motor_calibrate(minirpc_IntResult *result);

/* 覆盖全部消息布局的哈希（编译期常量）：
   两侧生成器对同一份 .proto/.options 算出同一值；不一致说明消息结构变了，
   启动握手会发现并降级为 WIRE。 */
#define MRPC_LAYOUT_HASH 0xC80CCC3Au

extern const mrpc_method_entry mrpc_methods[];
extern const uint16_t mrpc_method_count;

/* 按 method_id 查找方法；找不到返回 NULL */
const mrpc_method_entry *mrpc_method_find(uint16_t method_id);

#ifdef __cplusplus
}
#endif

#endif /* MRPC_SERVICE_H */
