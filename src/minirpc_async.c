/*
 * minirpc - 异步执行运行时（job 池 / 状态机 / worker）
 *
 * 依据：docs/并行调用异步化设计.md §4 / §5。
 *
 * 三条硬约束（来自设计契约，改动时不要碰）：
 *   1. worker 绝不调用 send_frame —— 回包一律由 poll 线程统一编码发送。
 *   2. worker_done 必须在 job->ret 写完之后置位（跨线程可见性的唯一硬要求）。
 *   3. 超时后不立即释放槽位，必须等 worker_done == 1 才释放。
 */

#include "minirpc_async.h"

#if MRPC_ENABLE_ASYNC

#include <string.h>

/* ------------------------------------------------------------ 临界区 */

/*
 * 临界区保护。
 *
 * lock / unlock 是可选的（设计契约 §2.3）：
 *   - 都提供 → 用它们做状态与可见性的屏障；
 *   - 缺一个或都没有 → 用户的 post 实现必须保证「同一时刻最多只有一个后台
 *     任务在执行」，此时退化为无锁交接，可见性由 post 自身的同步点保证。
 */
static void job_lock(const mrpc_endpoint *ep)
{
    if (ep != NULL && ep->osal != NULL && ep->osal->lock != NULL && ep->osal->unlock != NULL) {
        ep->osal->lock(ep->osal_user);
    }
}

static void job_unlock(const mrpc_endpoint *ep)
{
    if (ep != NULL && ep->osal != NULL && ep->osal->lock != NULL && ep->osal->unlock != NULL) {
        ep->osal->unlock(ep->osal_user);
    }
}

/* ------------------------------------------------------------ worker */

/*
 * worker 入口。
 *
 * 职责**只有一件**：执行 impl → 写 job->ret → 置完成标志。
 * 绝不调用 send_frame（设计契约 决策二）。
 */
static void mrpc_async_worker(void *arg)
{
    mrpc_async_job *job = (mrpc_async_job *)arg;
    mrpc_endpoint *ep;

    if (job == NULL) {
        return;
    }
    ep = job->ep;

    /*
     * 置 RUNNING：只在还是 QUEUED 时置。
     * 若 poll 线程已经判过超时（state 已被改成 TIMEOUT），这里绝不能覆盖回去 ——
     * 否则超时信息丢失，槽位永远等不到 worker_done == 1 而释放不了。
     */
    job_lock(ep);
    if (job->state == MRPC_ASYNC_QUEUED) {
        job->state = MRPC_ASYNC_RUNNING;
    }
    job_unlock(ep);

    {
        const mrpc_method_entry *m = mrpc_method_find(job->method_id);
        int rc = MRPC_ERR_DISPATCH;

        if (m != NULL && m->impl != NULL) {
            /*
             * impl 的线程安全由用户保证（设计契约 §7.2）：
             * 同一方法的多个实例可能并发进入。
             */
            rc = m->impl((m->args_size > 0) ? (const void *)job->args : NULL,
                         (m->ret_size > 0) ? (void *)job->ret : NULL);
        }
        job->rc = rc;
    }

    /*
     * worker_done 必须在 job->ret 写完之后置位。
     *
     * 这一步与后续 poll 线程的读取之间需要屏障：置位动作放在临界区里，
     * OSAL 的 lock/unlock 必须带内存屏障语义（设计契约 §2.1）。
     */
    job_lock(ep);
    job->worker_done = 1;
    if (job->state != MRPC_ASYNC_TIMEOUT) {
        job->state = MRPC_ASYNC_READY;
    }
    job_unlock(ep);
}

/* ------------------------------------------------------------ 投递 */

/*
 * 分配槽位 → 登记 req_id → 填 job → 投递。
 *
 * 任一步失败都必须**正确回收**已占用的资源（槽位 + req_id），
 * 并且由调用方回 MRPC_ERR_NO_SPACE（不静默丢弃）。
 */
int mrpc_async_submit(mrpc_endpoint *ep, const mrpc_method_entry *m, uint16_t method_id,
                      uint16_t req_id, const void *args, uint16_t args_len)
{
    mrpc_async_job *job = NULL;
    uint32_t timeout_ms;

    if (ep == NULL || m == NULL || ep->osal == NULL || ep->osal->post == NULL) {
        return MRPC_ERR_DISPATCH;
    }

    /*
     * 1) 分配槽位：池满 → 背压
     *
     * **读 state 必须在临界区内**：worker 线程会在临界区内改 job->state
     * （QUEUED → RUNNING → READY），poll 线程在这里无锁读它就是真实的数据竞争
     * （TSAN 实测报告：mrpc_async_submit 读 vs mrpc_async_worker 写）。
     *
     * 槽位的分配权只在 poll 线程手里（submit 只会由 poll 线程调用），
     * 所以在临界区内选定后释放锁不会被别人抢走。
     */
    for (uint16_t i = 0; i < (uint16_t)MRPC_MAX_ASYNC_JOBS; ++i) {
        int is_free = 0;
        job_lock(ep);
        if (ep->jobs[i].state == MRPC_ASYNC_FREE) {
            is_free = 1;
        }
        job_unlock(ep);
        if (is_free) {
            job = &ep->jobs[i];
            break;
        }
    }
    if (job == NULL) {
        return MRPC_ERR_NO_SPACE;
    }

    /*
     * 2) 登记 req_id 到**已有的服务端 pending 表**（不新建第三张表）。
     *
     * 这样 mrpc_endpoint_alloc_req_id() 现有的「避开 pending_used」逻辑
     * 自动生效：异步 job 在途期间，同端点新分配的 req_id 不会与它撞号。
     */
    if (mrpc_endpoint_track(ep, req_id, job) != MRPC_OK) {
        return MRPC_ERR_NO_SPACE; /* pending 表满 */
    }

    /* 3) 填 job */
    job->ep = ep;
    job->method_id = method_id;
    job->req_id = req_id;
    job->rc = MRPC_OK;
    job->worker_done = 0;
    job->state = MRPC_ASYNC_QUEUED;

    memset(job->args, 0, sizeof(job->args));
    if (args != NULL && args_len > 0u) {
        if (args_len > (uint16_t)sizeof(job->args)) {
            args_len = (uint16_t)sizeof(job->args);
        }
        memcpy(job->args, args, args_len);
    }

    memset(job->ret, 0, sizeof(job->ret));
    if (m->ret_size > 0u) {
        if ((size_t)m->ret_size > sizeof(job->ret)) {
            mrpc_endpoint_untrack(ep, req_id);
            return MRPC_ERR_NO_SPACE;
        }
        memset(job->ret, 0, m->ret_size);
    }

    timeout_ms = (ep->async_timeout_ms > 0u) ? ep->async_timeout_ms
                                             : (uint32_t)MRPC_DEFAULT_ASYNC_TIMEOUT_MS;
    job->deadline_ms = ep->now_ms + timeout_ms;

    /* 4) 投递到 OSAL */
    if (ep->osal->post(ep->osal_user, mrpc_async_worker, job) != MRPC_OK) {
        /* post 失败：回收槽位与 req_id，由调用方回 NO_SPACE */
        job->state = MRPC_ASYNC_FREE;
        job->worker_done = 0;
        mrpc_endpoint_untrack(ep, req_id);
        return MRPC_ERR_NO_SPACE;
    }

    return MRPC_OK;
}

/* ------------------------------------------------------------ 扫描 */

/*
 * 扫一遍 job 池（poll 线程独占）。
 *
 * 状态机（严格按设计契约 §4.3 的表格）：
 *
 *   QUEUED / RUNNING + now >= deadline → 发 ERROR(TIMEOUT)，state = TIMEOUT，
 *                                         untrack req_id，**槽位不释放**
 *   QUEUED / RUNNING + 未超时          → 无动作
 *   READY                             → 发 RESPONSE / ERROR，untrack，state = FREE
 *   TIMEOUT  + worker_done == 1       → 释放槽位（state = FREE），**不回包**
 *   TIMEOUT  + worker_done == 0       → 无动作，等 worker 收尾
 */
void mrpc_async_scan(mrpc_endpoint *ep)
{
    uint32_t now;

    if (ep == NULL) {
        return;
    }
    now = ep->now_ms;

    for (uint16_t i = 0; i < (uint16_t)MRPC_MAX_ASYNC_JOBS; ++i) {
        mrpc_async_job *job = &ep->jobs[i];
        int action = 0; /* 0=无 1=超时 2=完成 3=释放 */

        job_lock(ep);
        if (job->state == MRPC_ASYNC_QUEUED || job->state == MRPC_ASYNC_RUNNING) {
            if ((int32_t)(now - job->deadline_ms) >= 0) {
                job->state = MRPC_ASYNC_TIMEOUT;
                action = 1;
            }
        } else if (job->state == MRPC_ASYNC_READY) {
            action = 2;
        } else if (job->state == MRPC_ASYNC_TIMEOUT) {
            if (job->worker_done) {
                /* worker 已收尾：这时才允许释放槽位 */
                job->state = MRPC_ASYNC_FREE;
                action = 3;
            }
        }
        job_unlock(ep);

        if (action == 1) {
            /*
             * 超时：必须回错误帧，不能静默不回（否则客户端只能等自己的超时）。
             * 槽位**不释放**：worker 可能还在用 job->args / job->ret。
             */
            mrpc_send_error(ep, job->method_id, job->req_id, MRPC_ERR_TIMEOUT);
            mrpc_endpoint_untrack(ep, job->req_id);
        } else if (action == 2) {
            const mrpc_method_entry *m = mrpc_method_find(job->method_id);

            if (m == NULL) {
                mrpc_send_error(ep, job->method_id, job->req_id, MRPC_ERR_UNKNOWN_METHOD);
            } else if (job->rc == MRPC_OK) {
                mrpc_send_response(ep, job->method_id, job->req_id,
                                   (m->ret_size > 0) ? (const void *)job->ret : NULL, m);
            } else {
                /* impl 的错误码原样透传给对端 */
                mrpc_send_error(ep, job->method_id, job->req_id, job->rc);
            }
            mrpc_endpoint_untrack(ep, job->req_id);

            job_lock(ep);
            job->state = MRPC_ASYNC_FREE;
            job_unlock(ep);
        }
    }
}

/* ------------------------------------------------------------ ctx 判定 */

int mrpc_async_ctx_is_job(const mrpc_endpoint *ep, const void *ctx)
{
    if (ep == NULL || ctx == NULL) {
        return 0;
    }
    for (uint16_t i = 0; i < (uint16_t)MRPC_MAX_ASYNC_JOBS; ++i) {
        if ((const void *)&ep->jobs[i] == ctx) {
            return 1;
        }
    }
    return 0;
}

#else /* !MRPC_ENABLE_ASYNC */

/*
 * 宏关闭时本文件不含任何代码。
 * ISO C 不允许空翻译单元，这里放一个文件作用域 typedef 兜底（不产生任何符号）。
 */
typedef int mrpc_async_translation_unit_not_empty_t;

#endif /* MRPC_ENABLE_ASYNC */
