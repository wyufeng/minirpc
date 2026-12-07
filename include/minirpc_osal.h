/*
 * minirpc - OSAL 抽象层（框架侧接口）
 *
 * 框架只做三件事：投递后台任务、保护临界区、（可选）加解锁。
 * 具体是 POSIX 线程、FreeRTOS 任务、裸机中断、还是测试用的假 OSAL，
 * 由移植方实现并注入。
 *
 * 与 mrpc_link_ops 同构：函数指针 vtable，框架只存指针。
 * 框架本体不 include 任何 OS/RTOS 头文件（不 pthread.h / FreeRTOS.h）。
 *
 * 依据：docs/并行调用异步化设计.md §2。
 */

#ifndef MINIRPC_OSAL_H
#define MINIRPC_OSAL_H

#include "minirpc_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * OSAL vtable。
 *
 * post 必需；lock / unlock 可选（成对提供）。
 *
 * lock / unlock 传 NULL 的含义：用户的 post 实现保证
 * 「同一时刻最多只有一个后台任务在执行」（串行 worker 池或单任务）。
 * 此时框架退化为「poll 线程写、worker 线程写同一槽位的不同字段」的无锁交接，
 * 可见性由 post 实现自身的同步点保证。
 *
 * 若 post 是多 worker 并行的，**必须**实现 lock / unlock。
 */
typedef struct mrpc_osal_ops {
    /*
     * 把 fn(arg) 投递到后台执行。
     *
     * 语义：
     *   - 必须**立即返回**，不得等待 fn 执行完毕；
     *   - fn 将在**另一个执行上下文**（线程 / 任务 / 中断）中被调用一次；
     *   - fn 内部只允许调用框架提供的、不依赖线程安全外部状态的函数
     *     （当前契约下 fn 只做 impl 调用与状态置位）；
     *   - 返回 MRPC_OK 表示已接受；返回错误码表示投递失败
     *     （框架据此回 MRPC_ERR_NO_SPACE 背压）。
     */
    int (*post)(void *user, void (*fn)(void *), void *arg);

    /*
     * 临界区保护。可选。
     *
     * 存在的原因：job 池状态与 req_id 登记在 poll 线程与 worker 线程间共享。
     * 实现要求：
     *   - lock/unlock 必须成对，且必须提供**内存屏障**语义
     *     （保证 worker 写完 job->ret 后，poll 线程读到的 ret 是最新的）；
     *   - 允许嵌套（框架保证不会重入，但用户实现需容忍）。
     */
    void (*lock)(void *user);
    void (*unlock)(void *user);
} mrpc_osal_ops;

#ifdef __cplusplus
}
#endif

#endif /* MINIRPC_OSAL_H */
