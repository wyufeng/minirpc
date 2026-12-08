/*
 * minirpc - 异步执行运行时（全局 MQ + 固定 worker 池）
 *
 * 依据：docs/异步job池设计契约v1.md。
 *
 * 四条硬约束（改动时不要碰）：
 *   1. 队列元素内嵌 args、**不含 ret**；ret 只存在于 worker 栈上。
 *   2. 超时从**入队时刻**起算（deadline = 入队时刻 + timeout_ms）。
 *   3. 判权（responded）在端点锁内做 check-and-set，
 *      保证同一个 req_id 最多回一帧（正常响应与 ERROR 互斥）。
 *   4. 端点锁内**不得**做阻塞式 socket 写；帧先入端点发送队列，
 *      实际写出发生在锁外，且同一端点同时只有一个写者。
 */

#include "minirpc_async.h"

#if MRPC_ENABLE_ASYNC

#include <string.h>

/* ------------------------------------------------------------ 全局池 */

typedef struct {
    const mrpc_osal_ops *osal;
    void *osal_user;
    int ready;  /* 1 = 已初始化，可接受提交 */
    int manual; /* 1 = 手动模式（没有常驻 worker，由 mrpc_async_step 驱动） */

    /* 全局环形队列 */
    mrpc_mq_item q[MRPC_ASYNC_MQ_DEPTH];
    uint16_t head;
    uint16_t tail;
    uint16_t count;

    uint32_t next_token;
} mrpc_async_pool_t;

static mrpc_async_pool_t g_pool;

/* worker 等待队列事件时的超时（毫秒） */
#define MRPC_ASYNC_WAIT_MS 1000u

/* ------------------------------------------------------------ 临界区 */

static void pool_lock(void)
{
    if (g_pool.osal != NULL && g_pool.osal->lock != NULL) {
        g_pool.osal->lock(g_pool.osal_user);
    }
}

static void pool_unlock(void)
{
    if (g_pool.osal != NULL && g_pool.osal->unlock != NULL) {
        g_pool.osal->unlock(g_pool.osal_user);
    }
}

/*
 * 临界区的对外（框架内部）入口。
 *
 * 与 pool_lock 是同一把锁：客户端在途表与异步在途表共用一把全局锁，
 * 这样「tick 摘除条目」与「数据路径配对响应」不会互相撕裂。
 *
 * 锁的语义约束（调用方必须遵守）：
 *   - 不得跨越用户回调持锁（回调里可能重入 RPC）；
 *   - 不得持锁做阻塞式 socket 写。
 */
void mrpc_async_lock(void)
{
    pool_lock();
}

void mrpc_async_unlock(void)
{
    pool_unlock();
}

/* ------------------------------------------------------------ 环形队列 */

/* 调用方必须持锁 */
static int mq_push(const mrpc_mq_item *item)
{
    if (g_pool.count >= (uint16_t)MRPC_ASYNC_MQ_DEPTH) {
        return MRPC_ERR_NO_SPACE;
    }
    g_pool.q[g_pool.tail] = *item;
    g_pool.tail = (uint16_t)((g_pool.tail + 1u) % (uint16_t)MRPC_ASYNC_MQ_DEPTH);
    g_pool.count++;
    return MRPC_OK;
}

/* 调用方必须持锁 */
static int mq_pop(mrpc_mq_item *out)
{
    if (g_pool.count == 0u) {
        return 0;
    }
    *out = g_pool.q[g_pool.head];
    g_pool.head = (uint16_t)((g_pool.head + 1u) % (uint16_t)MRPC_ASYNC_MQ_DEPTH);
    g_pool.count--;
    return 1;
}

/* ------------------------------------------------------------ 在途表 */

/* 调用方必须持锁 */
static mrpc_flight_ent *flight_find(mrpc_endpoint *ep, uint32_t token)
{
    for (uint16_t i = 0; i < (uint16_t)MRPC_ASYNC_MAX_INFLIGHT; ++i) {
        if (ep->async.flights[i].state != MRPC_FLIGHT_FREE && ep->async.flights[i].token == token) {
            return &ep->async.flights[i];
        }
    }
    return NULL;
}

/*
 * 分配一个在途槽位。
 *
 * 优先用完全空闲的（state == FREE）槽位；没有的话，
 * 回收一个**已终结**的槽位（DONE —— 响应已写出；TIMEOUT —— 已回过错误帧）。
 *
 * 为什么必须回收终态槽位：
 *   槽位总数是固定的（q = MRPC_ASYNC_MAX_INFLIGHT）。终态槽位如果不回收，
 *   端点在跑完 q 个请求后配额就**永久耗尽** —— 后续请求全部被背压拒绝。
 *   终态槽位是安全的回收对象：响应帧已写出，判权已完成（responded=1），
 *   迟到的 worker 只会发现「判权失败」而不回包（INV-1 仍然成立）。
 *
 * 调用方必须持锁
 */
static mrpc_flight_ent *flight_alloc(mrpc_endpoint *ep)
{
    mrpc_flight_ent *recyclable = NULL;

    for (uint16_t i = 0; i < (uint16_t)MRPC_ASYNC_MAX_INFLIGHT; ++i) {
        uint8_t st = ep->async.flights[i].state;
        if (st == MRPC_FLIGHT_FREE) {
            return &ep->async.flights[i];
        }
        if ((st == MRPC_FLIGHT_DONE || st == MRPC_FLIGHT_TIMEOUT) && recyclable == NULL) {
            recyclable = &ep->async.flights[i];
        }
    }
    if (recyclable != NULL) {
        /* 回收：整条记录重置，避免上一轮的 req_id / deadline 残留 */
        memset(recyclable, 0, sizeof(*recyclable));
        recyclable->state = MRPC_FLIGHT_FREE;
        return recyclable;
    }
    return NULL;
}

/*
 * 统计**仍在途**（未回包）的槽位数。
 *
 * 只数 QUEUED / RUNNING / SENDING：
 *   - DONE  = 响应已写出，不再占配额；
 *   - TIMEOUT = 已回过错误帧，不再占配额。
 *
 * 这个数字有两个用途：
 *   1. 提交时的端点配额判定（q）；
 *   2. mrpc_async_endpoint_pending() —— 端点销毁前的收敛判定。
 *      DONE / TIMEOUT 都已回过包，队列里也不再持有指向本端点的元素，
 *      因此不算「未收敛」。
 *
 * 调用方必须持锁
 */
static uint16_t flight_count(const mrpc_endpoint *ep)
{
    uint16_t n = 0;
    for (uint16_t i = 0; i < (uint16_t)MRPC_ASYNC_MAX_INFLIGHT; ++i) {
        uint8_t st = ep->async.flights[i].state;
        if (st == MRPC_FLIGHT_QUEUED || st == MRPC_FLIGHT_RUNNING || st == MRPC_FLIGHT_SENDING) {
            n++;
        }
    }
    return n;
}

/* 调用方必须持锁 */
static void ep_ref_dec(mrpc_endpoint *ep)
{
    if (ep->async.refs > 0u) {
        ep->async.refs--;
    }
}

/* ------------------------------------------------------------ 发送队列 */

/*
 * 排空本端点的发送队列。
 *
 * 「发送权」（tx_busy）保证同一端点同时只有一个写者：
 * 两个 worker 同时往同一个 socket 写会把字节交织，帧就废了。
 *
 * 实际 socket 写发生在**锁外**（INV-3）：临界区里只做「拷贝待发帧 + 拿发送权」。
 */
void mrpc_async_tx_flush(mrpc_endpoint *ep)
{
    uint8_t frame[MRPC_MAX_FRAME_SIZE];
    uint16_t len;
    int rc;

    if (ep == NULL || ep->ops == NULL) {
        return;
    }
    if (ep->ops->send_frame == NULL) {
        return;
    }

    if (!g_pool.ready) {
        /*
         * 异步没启用 → 没有并发写者，直接把链路内部的待发字节推出去
         * （字节流链路一次 send 写不完时会把余量留在链路缓冲里）。
         */
        if (ep->ops->flush_tx != NULL) {
            (void)ep->ops->flush_tx(ep->link);
        }
        return;
    }

    for (;;) {
        pool_lock();
        if (ep->async.tx_busy) {
            pool_unlock();
            return; /* 别人正在写：等它那一轮把队列排空 */
        }
        ep->async.tx_busy = 1u;
        if (ep->async.txq_count > 0u) {
            len = ep->async.txq_len[ep->async.txq_head];
            if (len > (uint16_t)sizeof(frame)) {
                len = (uint16_t)sizeof(frame);
            }
            memcpy(frame, ep->async.txq[ep->async.txq_head], len);
        } else {
            len = 0u;
        }
        pool_unlock();

        if (len > 0u) {
            rc = ep->ops->send_frame(ep->link, frame, len);
        } else {
            /* 没有待发帧 → 把链路内部没写完的字节推出去 */
            rc = (ep->ops->flush_tx != NULL) ? ep->ops->flush_tx(ep->link) : MRPC_OK;
        }

        pool_lock();
        ep->async.tx_busy = 0u;
        if (len > 0u && rc == MRPC_OK) {
            ep->async.txq_head = (uint8_t)((ep->async.txq_head + 1u) % (uint8_t)MRPC_ASYNC_TX_DEPTH);
            ep->async.txq_count--;
        }
        pool_unlock();

        if (len == 0u) {
            return; /* 队列已空，链路内部也推过了 */
        }
        if (rc != MRPC_OK) {
            /* 写不出去：保留这一帧，等下一轮 poll 再试（不阻塞 worker） */
            return;
        }
    }
}

int mrpc_async_tx_send(mrpc_endpoint *ep, const uint8_t *frame, uint16_t len)
{
    uint8_t slot;

    if (ep == NULL || frame == NULL || len == 0u) {
        return MRPC_ERR_DISPATCH;
    }
    if (ep->ops == NULL || ep->ops->send_frame == NULL) {
        return MRPC_ERR_DISPATCH;
    }

    if (!g_pool.ready) {
        /* 异步没启用：直发（与旧框架行为完全一致） */
        return ep->ops->send_frame(ep->link, frame, len);
    }

    if (len > (uint16_t)MRPC_MAX_FRAME_SIZE) {
        return MRPC_ERR_NO_SPACE;
    }

    pool_lock();
    if (ep->async.txq_count >= (uint8_t)MRPC_ASYNC_TX_DEPTH) {
        pool_unlock();
        /* 发送队列满 = 对端根本不在读。丢弃这一帧（对端最终会超时），
         * 绝不能阻塞 worker —— 阻塞会把整个全局池拖死。 */
        return MRPC_ERR_NO_SPACE;
    }
    slot = (uint8_t)((ep->async.txq_head + ep->async.txq_count) % (uint8_t)MRPC_ASYNC_TX_DEPTH);
    memcpy(ep->async.txq[slot], frame, len);
    ep->async.txq_len[slot] = len;
    ep->async.txq_count++;
    pool_unlock();

    /* 立刻尝试写出：worker 就是这一轮的写者（B 路线的核心收益） */
    mrpc_async_tx_flush(ep);
    return MRPC_OK;
}

/* ------------------------------------------------------------ worker */

static void mrpc_async_process(mrpc_mq_item *item);

/*
 * 常驻 worker 入口。
 *
 * 适配层 spawn_workers() 把这个函数交给它，它在自己的执行上下文里反复调用。
 * 退出条件：全局池被关闭（mrpc_async_pool_shutdown）。
 */
static void mrpc_async_worker_main(void *arg)
{
    mrpc_mq_item item;

    (void)arg;

    for (;;) {
        if (g_pool.osal == NULL || g_pool.osal->notify_wait == NULL) {
            return; /* 没有等待原语 → 无法常驻，直接退出 */
        }
        if (g_pool.osal->notify_wait(g_pool.osal_user, MRPC_ASYNC_WAIT_MS) != MRPC_OK) {
            /*
             * 超时：继续等（池关闭时由 shutdown 主动唤醒）。
             *
             * 但**必须在这里检查一次 ready**：
             * shutdown 投递的唤醒令牌是有限个（= worker 数），
             * 某个 worker 可能「拿到令牌却发现队列已空」而空转一轮，
             * 于是令牌被消耗光、它再也等不到唤醒 —— 若这里不看 ready，
             * 这个 worker 就会永远空转，池永远关不掉。
             */
            pool_lock();
            {
                int ready = g_pool.ready;
                pool_unlock();
                if (!ready) {
                    return;
                }
            }
            continue;
        }
        /*
         * 取件必须在**锁内**完成。
         *
         * mq_pop() 会读写 g_pool.head / g_pool.count，这两个字段是多个 worker
         * 共享的。若在锁外调用，多个 worker 会并发推进 head / 递减 count：
         *   - 同一个队列元素被两个 worker 同时取走 → 一个 req_id 回两帧（INV-1 破）；
         *   - count 被重复递减 → 队列状态错乱、元素丢失。
         *
         * 这不是理论风险：TSAN 会直接报出 g_pool.head / g_pool.count 上的
         * write-write data race。
         */
        pool_lock();
        if (!g_pool.ready) {
            pool_unlock();
            return;
        }
        if (!mq_pop(&item)) {
            pool_unlock();
            continue; /* spurious wakeup */
        }
        pool_unlock();

        mrpc_async_process(&item);
    }
}

/*
 * 处理一个队列元素（worker 上下文）。
 *
 * 步骤：
 *   1. 取锁：确认端点还活着、在途条目还在 → 置 RUNNING；
 *   2. 放锁：执行 impl（慢，不持锁）；
 *   3. 取锁：判权（responded check-and-set）→ 成功者负责回包；
 *   4. 放锁：回包（发送在锁外）；
 *   5. 回收：在途条目置 DONE。
 */
static void mrpc_async_process(mrpc_mq_item *item)
{
    mrpc_endpoint *ep;
    const mrpc_method_entry *m;
    uint8_t ret[MRPC_MAX_STRUCT_SIZE];
    uint32_t token;
    int rc = MRPC_ERR_DISPATCH;
    int claimed = 0;

    ep = item->ep;
    token = item->token;
    if (ep == NULL) {
        return;
    }

    /* 1) 接手 */
    pool_lock();
    if (!ep->async.alive) {
        /*
         * 端点已关闭：直接丢弃，不回包。
         *
         * 必须**同时释放对应的在途槽位**，否则这个槽位永远停在 QUEUED，
         * flight_count 一直非零 → mrpc_async_endpoint_pending() 永远归不了零
         * → 调用方永远不敢销毁端点（设计契约 §6-3 的收敛判定会死锁）。
         */
        mrpc_flight_ent *f = flight_find(ep, token);
        if (f != NULL) {
            f->state = MRPC_FLIGHT_DONE; /* 终态：可被后续提交回收 */
        }
        pool_unlock();
        ep_ref_dec(ep);
        return; /* 端点已关闭：直接丢弃，不回包 */
    }
    {
        mrpc_flight_ent *f = flight_find(ep, token);
        if (f == NULL) {
            pool_unlock();
            ep_ref_dec(ep);
            return; /* 已被超时回收：poll 线程已经回过 ERROR */
        }
        f->state = MRPC_FLIGHT_RUNNING;
    }
    pool_unlock();

    /* 2) 执行 impl（不持锁） */
    m = mrpc_method_find(item->method_id);
    if (m != NULL && m->impl != NULL) {
        memset(ret, 0, sizeof(ret));
        rc = m->impl((m->args_size > 0u) ? (const void *)item->args.bytes_ : NULL,
                     (m->ret_size > 0u) ? (void *)ret : NULL);
    }

    /* 3) 判权 */
    pool_lock();
    {
        mrpc_flight_ent *f = flight_find(ep, token);
        if (f != NULL && f->responded == 0u) {
            f->responded = 1u;
            f->state = MRPC_FLIGHT_SENDING;
            claimed = 1;
        }
    }
    pool_unlock();

    /* 4) 回包（锁外；发送队列保证整帧有序） */
    if (claimed) {
        if (rc == MRPC_OK) {
            mrpc_send_response(ep, item->method_id, item->req_id,
                               (m != NULL && m->ret_size > 0u) ? (const void *)ret : NULL, m);
        } else {
            /* impl 的错误码原样透传给对端 */
            mrpc_send_error(ep, item->method_id, item->req_id, rc);
        }
        pool_lock();
        {
            mrpc_flight_ent *f = flight_find(ep, token);
            if (f != NULL) {
                f->state = MRPC_FLIGHT_DONE;
            }
        }
        pool_unlock();
    }

    /* 5) 释放对端点的引用 */
    pool_lock();
    ep_ref_dec(ep);
    pool_unlock();
}

/* ------------------------------------------------------------ 投递 */

int mrpc_async_submit(mrpc_endpoint *ep, const mrpc_method_entry *m, uint16_t method_id,
                      uint16_t req_id, const void *args, uint16_t args_len)
{
    mrpc_mq_item item;
    mrpc_flight_ent *slot;
    uint32_t timeout_ms;
    uint32_t deadline;

    if (ep == NULL || m == NULL || !g_pool.ready) {
        return MRPC_ERR_DISPATCH;
    }

    /*
     * args 超长**直接拒绝**，不再静默截断（旧实现会截断，
     * 对端拿到的是被截断的参数却收到成功响应 —— 静默的数据损坏）。
     */
    if (args_len > (uint16_t)sizeof(item.args.bytes_)) {
        return MRPC_ERR_NO_SPACE;
    }

    timeout_ms = (ep->async_timeout_ms > 0u) ? ep->async_timeout_ms
                                             : (uint32_t)MRPC_DEFAULT_ASYNC_TIMEOUT_MS;

    pool_lock();

    /* 超时从入队时刻起算（2026-12-07 拍板）；与 set_time 同一把锁，避免时钟撕裂 */
    deadline = ep->now_ms + timeout_ms;

    if (!ep->async.alive) {
        pool_unlock();
        return MRPC_ERR_DISPATCH;
    }
    /* 每端点配额（公平性）：超配额直接背压，不排队等待 */
    if (flight_count(ep) >= (uint16_t)MRPC_ASYNC_MAX_INFLIGHT) {
        pool_unlock();
        return MRPC_ERR_NO_SPACE;
    }
    /* 全局队列满 → 背压 */
    if (g_pool.count >= (uint16_t)MRPC_ASYNC_MQ_DEPTH) {
        pool_unlock();
        return MRPC_ERR_NO_SPACE;
    }

    slot = flight_alloc(ep);
    if (slot == NULL) {
        pool_unlock();
        return MRPC_ERR_NO_SPACE;
    }

    memset(&item, 0, sizeof(item));
    if (args != NULL && args_len > 0u) {
        memcpy(item.args.bytes_, args, args_len);
    }
    item.args_len = args_len;
    item.ep = ep;
    item.deadline_ms = deadline;
    item.token = g_pool.next_token++;
    if (item.token == 0u) {
        item.token = g_pool.next_token++;
    }
    item.method_id = method_id;
    item.req_id = req_id;

    slot->token = item.token;
    slot->deadline_ms = deadline;
    slot->req_id = req_id;
    slot->method_id = method_id;
    slot->state = MRPC_FLIGHT_QUEUED;
    slot->responded = 0u;

    if (mq_push(&item) != MRPC_OK) {
        slot->state = MRPC_FLIGHT_FREE;
        pool_unlock();
        return MRPC_ERR_NO_SPACE;
    }
    ep->async.refs++;
    pool_unlock();

    if (g_pool.osal != NULL && g_pool.osal->notify_post != NULL) {
        g_pool.osal->notify_post(g_pool.osal_user);
    }
    return MRPC_OK;
}

/* ------------------------------------------------------------ 扫描（判超时） */

void mrpc_async_scan(mrpc_endpoint *ep)
{
    if (ep == NULL || !g_pool.ready) {
        return;
    }

    for (;;) {
        int claimed = 0;
        uint32_t token = 0;
        uint16_t method_id = 0;
        uint16_t req_id = 0;
        uint32_t now;

        /*
         * 时钟读取必须在锁内：mrpc_endpoint_set_time() 由 tick 线程写
         * 同一个 ep->now_ms。锁外读会与提交路径的 deadline 计算撕裂。
         */
        pool_lock();
        now = ep->now_ms;
        for (uint16_t i = 0; i < (uint16_t)MRPC_ASYNC_MAX_INFLIGHT; ++i) {
            mrpc_flight_ent *f = &ep->async.flights[i];
            if (f->state == MRPC_FLIGHT_QUEUED || f->state == MRPC_FLIGHT_RUNNING) {
                if (f->responded == 0u && (int32_t)(now - f->deadline_ms) >= 0) {
                    f->responded = 1u;
                    f->state = MRPC_FLIGHT_TIMEOUT;
                    token = f->token;
                    method_id = f->method_id;
                    req_id = f->req_id;
                    claimed = 1;
                    break;
                }
            }
        }
        pool_unlock();

        if (!claimed) {
            break;
        }

        /*
         * 超时：必须回错误帧，不能静默不回（否则客户端只能等自己的超时）。
         * 判权已经拿到（responded=1），worker 完成后会发现判权失败 →
         * 它不会再发第二帧（INV-1）。
         */
        mrpc_send_error(ep, method_id, req_id, MRPC_ERR_TIMEOUT);

        /* 回收槽位（按 token 定位，token 单调递增不会复用） */
        pool_lock();
        {
            mrpc_flight_ent *f = flight_find(ep, token);
            if (f != NULL) {
                f->state = MRPC_FLIGHT_FREE;
            }
        }
        pool_unlock();
    }
}

/* ------------------------------------------------------------ 全局池 API */

int mrpc_async_pool_init(const mrpc_osal_ops *osal, void *osal_user)
{
    if (osal == NULL) {
        return MRPC_ERR_DISPATCH;
    }

    memset(&g_pool, 0, sizeof(g_pool));
    g_pool.osal = osal;
    g_pool.osal_user = osal_user;
    g_pool.next_token = 1u;
    g_pool.ready = 1;

    if (osal->spawn_workers != NULL) {
        if (osal->spawn_workers(osal_user, mrpc_async_worker_main, &g_pool,
                                 (uint32_t)MRPC_ASYNC_WORKERS) != MRPC_OK) {
            g_pool.ready = 0;
            g_pool.osal = NULL;
            return MRPC_ERR_DISPATCH;
        }
    } else {
        /* 手动模式：没有常驻 worker，由 mrpc_async_step() 驱动 */
        g_pool.manual = 1;
    }
    return MRPC_OK;
}

void mrpc_async_pool_shutdown(void)
{
    pool_lock();
    g_pool.ready = 0;
    g_pool.count = 0;
    g_pool.head = 0;
    g_pool.tail = 0;
    pool_unlock();

    /* 叫醒所有 worker，让它们看到 ready == 0 后退出 */
    if (g_pool.osal != NULL && g_pool.osal->notify_post != NULL) {
        for (uint32_t i = 0; i < (uint32_t)MRPC_ASYNC_WORKERS; ++i) {
            g_pool.osal->notify_post(g_pool.osal_user);
        }
    }
}

int mrpc_async_pool_ready(void)
{
    return g_pool.ready;
}

int mrpc_async_step(void)
{
    mrpc_mq_item item;
    int got;

    pool_lock();
    got = mq_pop(&item);
    pool_unlock();

    if (!got) {
        return 0;
    }
    mrpc_async_process(&item);
    return 1;
}

uint32_t mrpc_async_queue_depth(void)
{
    uint32_t n;
    pool_lock();
    n = (uint32_t)g_pool.count;
    pool_unlock();
    return n;
}

uint32_t mrpc_async_queue_capacity(void)
{
    return (uint32_t)MRPC_ASYNC_MQ_DEPTH;
}

uint32_t mrpc_async_endpoint_pending(const mrpc_endpoint *ep)
{
    uint32_t n;

    if (ep == NULL) {
        return 0;
    }
    /*
     * async_refs 是**唯一事实源**：
     *   提交时 +1，worker 处理完（无论成功 / 失败 / 超时 / 端点已关闭）-1。
     * 它精确等于「还有多少个未完成的异步请求指向本端点」。
     *
     * 为什么不再加上在途表的条目数：
     *   两者是**同一批请求的两种计数**（一个按队列元素数，一个按在途表条目数），
     *   相加会把每个在途请求数两遍 —— 数字会虚高一倍。
     *   在途表条目数只用于**配额判定**（q），不用于收敛判定。
     */
    pool_lock();
    n = ep->async.refs;
    pool_unlock();
    return n;
}

/*
 * 该 req_id 是否已被本端点的在途表占用。
 *
 * 用途：mrpc_endpoint_alloc_req_id() 分配 req_id 时要避开它 ——
 * 异步请求的 req_id 来自**对端**的编号空间，若本端点同时作为客户端
 * 分配了同一个 req_id，响应回来时就会错配。
 */
int mrpc_async_req_id_in_use(const mrpc_endpoint *ep, uint16_t req_id)
{
    int used = 0;

    if (ep == NULL) {
        return 0;
    }
    pool_lock();
    for (uint16_t i = 0; i < (uint16_t)MRPC_ASYNC_MAX_INFLIGHT; ++i) {
        const mrpc_flight_ent *f = &ep->async.flights[i];
        /*
         * 只看**仍在途**的条目：
         *   - DONE    = 响应已写出，req_id 已还给对端，可以复用；
         *   - TIMEOUT = 已回过错误帧，同上；
         *   - FREE    = 本来就空着。
         * 若把 DONE/TIMEOUT 也算作「占用」，req_id 空间会被这些终态条目
         * 慢慢吃光（MRPC_MAX_PENDING 只有 16），导致分配器再也分配不出号。
         */
        if (f->state != MRPC_FLIGHT_FREE && f->state != MRPC_FLIGHT_DONE &&
            f->state != MRPC_FLIGHT_TIMEOUT && f->req_id == req_id) {
            used = 1;
            break;
        }
    }
    pool_unlock();
    return used;
}

void mrpc_async_endpoint_close(mrpc_endpoint *ep)
{
    if (ep == NULL) {
        return;
    }
    pool_lock();
    ep->async.alive = 0;
    pool_unlock();
}

#else /* !MRPC_ENABLE_ASYNC */

/*
 * 宏关闭时本文件不含任何异步实现。
 * 但框架的发送入口仍然要走这里（minirpc.c 统一调用 mrpc_async_tx_send），
 * 因此这里提供一个「直发」的等价实现 —— 行为与同步框架完全一致。
 */
#include "minirpc_async.h"

int mrpc_async_tx_send(mrpc_endpoint *ep, const uint8_t *frame, uint16_t len)
{
    if (ep == NULL || frame == NULL || ep->ops == NULL || ep->ops->send_frame == NULL) {
        return MRPC_ERR_DISPATCH;
    }
    return ep->ops->send_frame(ep->link, frame, len);
}

void mrpc_async_tx_flush(mrpc_endpoint *ep)
{
    if (ep == NULL || ep->ops == NULL) {
        return;
    }
    if (ep->ops->flush_tx != NULL) {
        (void)ep->ops->flush_tx(ep->link);
    }
}

/*
 * 该 req_id 是否被异步在途表占用（宏关闭时永远为 0）。
 */
int mrpc_async_req_id_in_use(const mrpc_endpoint *ep, uint16_t req_id)
{
    (void)ep;
    (void)req_id;
    return 0;
}

/*
 * 临界区（宏关闭时是**空操作**）。
 *
 * 宏关闭时框架整体是单线程用法（见 minirpc.h 的内存模型约定）：
 * 没有异步池，也就**没有任何锁原语**（OSAL 只在异步池初始化时被注入）。
 * 因此这里只能是空操作 —— 这不是偷懒，是「无锁可用」的事实。
 */
void mrpc_async_lock(void)
{
}

void mrpc_async_unlock(void)
{
}

/*
 * ------------------------------------------------------------ 全局池 API（桩）
 *
 * 宏关闭时这些 API **仍然存在**（只存指针 / 返回固定值，不生效），
 * 这样上层移植代码不需要条件编译 —— 它可以在同一份代码里
 * 「有异步就初始化池，没有异步就什么都不做」。
 */
int mrpc_async_pool_init(const mrpc_osal_ops *osal, void *osal_user)
{
    (void)osal;
    (void)osal_user;
    return MRPC_OK;
}

void mrpc_async_pool_shutdown(void)
{
}

int mrpc_async_pool_ready(void)
{
    return 0;
}

int mrpc_async_step(void)
{
    return 0;
}

uint32_t mrpc_async_queue_depth(void)
{
    return 0u;
}

uint32_t mrpc_async_queue_capacity(void)
{
    return 0u;
}

uint32_t mrpc_async_endpoint_pending(const mrpc_endpoint *ep)
{
    (void)ep;
    return 0u;
}

void mrpc_async_endpoint_close(mrpc_endpoint *ep)
{
    (void)ep;
}

/*
 * ISO C 不允许空翻译单元，这里放一个文件作用域 typedef 兜底（不产生任何符号）。
 */
typedef int mrpc_async_translation_unit_not_empty_t;

#endif /* MRPC_ENABLE_ASYNC */
