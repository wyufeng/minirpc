/*
 * minirpc - OSAL 抽象层（框架侧接口）
 *
 * 框架只做三件事：起后台 worker、保护临界区、唤醒 worker。
 * 具体是 POSIX 线程、FreeRTOS 任务、裸机中断、还是测试用的假 OSAL，
 * 由移植方实现并注入。
 *
 * 与 mrpc_link_ops 同构：函数指针 vtable，框架只存指针。
 * 框架本体不 include 任何 OS/RTOS 头文件（不 pthread.h / FreeRTOS.h）。
 *
 * 依据：docs/异步job池设计契约v1.md §6-4（OSAL 契约形态）。
 *
 * ---------------------------------------------------------------------------
 * v2 变更（2026-12-07，MQ+Lock 路线）
 * ---------------------------------------------------------------------------
 * v1 的 vtable 是 { post(fn,arg), lock, unlock }：框架把「一次调用」交给适配层，
 * 适配层自己决定怎么跑（task-per-job / 线程池 / 立即执行）。
 *
 * 全局 MQ 架构下这个形状不够用：
 *   1. 队列必须**由框架持有**（全局一份、D=8），否则「队列深度 > worker 数」
 *      这个核心收益无法实现 —— 队列跟着适配层走就变成每端点一个池了；
 *   2. worker 必须是**常驻**的（固定 M 个），因为队列元素是框架的调度单位，
 *      适配层只需要提供「有活干时叫醒我」；
 *   3. 适配层不再需要知道 job 长什么样，也不需要理解超时/判权语义。
 *
 * 所以 v2 把「跑什么」从适配层收回框架，只留下「怎么跑」：
 *   - 框架持有全局环形队列，适配层只提供队列事件的阻塞/唤醒原语；
 *   - 适配层提供 spawn_workers()，框架把 worker 入口函数交给它；
 *   - post() 消失：投递变成「框架往自己的队列里塞一个元素」。
 */

#ifndef MINIRPC_OSAL_H
#define MINIRPC_OSAL_H

#include <stdint.h>

#include "minirpc_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * OSAL vtable（v2）。
 *
 * 三组能力，分工明确：
 *
 *   [1] 临界区：lock / unlock
 *       保护**全局**的异步子系统状态（全局 MQ 头尾、各端点在途表、
 *       端点发送队列）。框架保证不会在持锁期间做阻塞式 socket 写，
 *       因此临界区都很短。
 *       允许为 NULL —— 此时框架退化为「单线程执行」模式，
 *       仅适用于测试与「同步跑完所有 job」的场景。
 *
 *   [2] 常驻 worker：spawn_workers
 *       框架把 worker 入口交给适配层，要求适配层起 count 个**常驻**执行上下文，
 *       各自反复调用 fn(arg)，直到 fn 返回非 0（请求退出）。
 *       为 NULL 时框架进入**手动模式**：元素只入队，由应用调用
 *       mrpc_async_step() 逐个取出执行（测试用，确定性、无线程）。
 *
 *   [3] 队列事件：notify_post / notify_wait
 *       框架每入队一个元素就 notify_post() 一次；worker 取件前 notify_wait()。
 *       实现建议用**计数信号量**（每入队一次 give 一次，每取件一次 take 一次），
 *       这样「队列里有几个元素」与「信号量计数」天然对齐，不会丢唤醒。
 *       notify_wait 的超时值由框架给出（当前 1000 ms），
 *       返回非 MRPC_OK 表示超时，框架会继续等 —— 实现不应因此退出循环。
 */
typedef struct mrpc_osal_ops {
    /* ------------------------------------------------------------ [1] 临界区 */

    /*
     * 加锁 / 解锁，必须成对。
     *
     * 实现要求：必须提供**内存屏障**语义 —— 保证 worker 写完 ret 之后，
     * poll 线程读到的 ret 是最新的；也保证 in-flight 表的 state 迁移可见。
     */
    void (*lock)(void *user);
    void (*unlock)(void *user);

    /* ------------------------------------------------------------ [2] worker */

    /*
     * 启动 count 个常驻 worker，每个反复执行 fn(arg)。
     *
     * 语义：
     *   - 必须**立即返回**，不得等 fn 执行完；
     *   - fn 在**另一个执行上下文**（线程 / 任务）里被反复调用；
     *   - fn 返回 0 表示「继续等下一个元素」，返回非 0 表示「退出」；
     *   - 返回 MRPC_OK 表示启动成功。
     *
     * 为 NULL → 手动模式（见上）。
     */
    int (*spawn_workers)(void *user, void (*fn)(void *), void *arg, uint32_t count);

    /* ------------------------------------------------------------ [3] 队列事件 */

    /* 队列里多了一个元素：唤醒一个等待中的 worker。 */
    int (*notify_post)(void *user);

    /*
     * 等队列事件。超时返回非 MRPC_OK（框架会继续等）。
     * 建议用计数信号量实现：每入队一个元素 give 一次。
     */
    int (*notify_wait)(void *user, uint32_t timeout_ms);
} mrpc_osal_ops;

#ifdef __cplusplus
}
#endif

#endif /* MINIRPC_OSAL_H */
