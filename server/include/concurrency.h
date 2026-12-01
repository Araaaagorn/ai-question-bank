#ifndef AIQB_CONCURRENCY_H
#define AIQB_CONCURRENCY_H

/* —— 唯一底层参数：目标并发 worker 数。调整并发规模时只改这一处 —— */
#define AIQB_CONCURRENCY 8

/* —— 派生宏（由 AIQB_CONCURRENCY 计算而来，勿手改）—— */
#define AIQB_MHD_THREADS            (AIQB_CONCURRENCY)
#define AIQB_DB_POOL_SIZE           (AIQB_MHD_THREADS)
#define AIQB_MHD_CONNECTION_LIMIT   (AIQB_MHD_THREADS * 32)
#define AIQB_MAX_SESSIONS           (AIQB_MHD_THREADS * 512)

#endif /* AIQB_CONCURRENCY_H */
