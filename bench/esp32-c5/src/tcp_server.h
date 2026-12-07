/*
 * minirpc - ESP32-C5 TCP server 对外接口
 */

#ifndef MRPC_C5_TCP_SERVER_H
#define MRPC_C5_TCP_SERVER_H

#include <stdint.h>

/*
 * 耗时方法的 sleep 时长（毫秒）。
 * 这是「远慢方法」的模拟：async 方法耗时必须显著大于 recv 超时，
 * 才能验证「响应在方法耗时 + 小余量内发出，而不是等满 recv 超时」。
 */
#ifndef MRPC_C5_SLOW_MS
#define MRPC_C5_SLOW_MS 300u
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* 打印（走串口，线程安全由 FreeRTOS 串口实现保证） */
void c5_log(const char *fmt, ...);

/* 启动 TCP server：连 WiFi → listen → 起 accept 任务。成功返回 true。 */
bool mrpc_c5_tcp_server_start(void);

/* 停止 TCP server */
void mrpc_c5_tcp_server_stop(void);

/* 实际监听端口（启动后查询） */
uint16_t mrpc_c5_tcp_server_port(void);

#ifdef __cplusplus
}
#endif

#endif /* MRPC_C5_TCP_SERVER_H */
