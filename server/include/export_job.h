#ifndef AIQB_EXPORT_JOB_H
#define AIQB_EXPORT_JOB_H

#include <stddef.h>

#include <sqlite3.h>

#include "cJSON.h"
#include "export.h"

/**
 * @file export_job.h
 * @brief E2 批量异步导出（docs/export.md §9，契约 v1.1）。
 *
 * 作业元数据存 kv_store 命名空间 "xport"（key = job_id，value_name = "job"），
 * 渲染文件落盘 base_dir/exports/{job_id}/exam-{exam_id}.{ext}。
 *
 * 本模块不接触 HTTP、不打印用户内容；日志只允许固定分类与 job_id/exam_id。
 * 作业级归属鉴权（created_by == 当前用户或 admin）在本模块内完成，
 * 归属不符与「不存在/已过期」统一返回 EXPORT_JOB_NOT_FOUND（不泄露存在性）。
 */

/* 每个作业最多 20 卷（契约 §9.2）。 */
#define EXPORT_JOB_MAX_ITEMS 20
/* 作业默认存活 24 小时（契约 §9.2）。 */
#define EXPORT_JOB_TTL_SECONDS (24LL * 3600LL)
/* running 孤儿项回收阈值（契约 §9.3，默认 120 秒）。 */
#define EXPORT_JOB_CLAIM_TIMEOUT_SECONDS 120LL
/* 单次轮询最多认领的卷数（契约 §9.3）。 */
#define EXPORT_JOB_CLAIM_BATCH 4
/* job_id 为 32 位小写十六进制。 */
#define EXPORT_JOB_ID_LEN 32

typedef enum {
    EXPORT_JOB_OK = 0,
    EXPORT_JOB_NOT_FOUND,       /* 作业不存在 / 归属不符 / 已过期 → 404 EXPORT_JOB_NOT_FOUND */
    EXPORT_JOB_EXAM_NOT_FOUND,  /* 下载时卷级不可见 → 404 EXPORT_NOT_FOUND（沿用 §3.5） */
    EXPORT_JOB_FORBIDDEN,       /* 认领或下载时策略复核失败 → 403 EXPORT_FORBIDDEN */
    EXPORT_JOB_ITEM_NOT_READY,  /* 下载的卷尚未成功 → 409 EXPORT_ITEM_NOT_READY */
    EXPORT_JOB_INVALID_REQUEST, /* 请求参数非法 → 400 EXPORT_INVALID_REQUEST */
    EXPORT_JOB_STORE_FAILED     /* 元数据/文件读写失败 → 500 EXPORT_STORE_FAILED */
} ExportJobError;

/** @brief 错误枚举 → JSON 响应里的 code 字符串。 */
const char *export_job_error_code(ExportJobError error);

/** @brief job_id 合法性（32 位十六进制）；防路径注入，路由层与模块层共用。 */
int export_job_id_valid(const char *job_id);

/** @brief 从 db_path 派生导出文件基目录（dirname(db_path)），如 "data"。 */
void export_job_base_dir(const char *db_path, char *out, size_t out_sz);

/**
 * @brief 创建批量导出作业（契约 §9.2）。
 *        exam_ids 由调用方去重排序后传入（1..EXPORT_JOB_MAX_ITEMS 个正整数）；
 *        创建时逐卷判定：不可见 → not_found；非归属方被策略禁止 → failed(EXPORT_FORBIDDEN)。
 * @param out_job 输出响应视图（export_job 对象，不含 created_by，含计算出的 status），
 *                调用方 cJSON_Delete(*out_job)。
 */
int export_job_create(sqlite3 *db, int user_id, const char *role,
                      const int *exam_ids, int count, const char *format,
                      const ExportOptions *options, const char *base_dir,
                      cJSON **out_job);

/**
 * @brief 查询作业（契约 §9.3，轮询即推进）。
 *        短事务（BEGIN IMMEDIATE）内原子认领至多 EXPORT_JOB_CLAIM_BATCH 个可渲染项
 *        （pending，或超时回收的 running）置 running；认领前按当前用户/可见性/策略复核；
 *        事务提交后逐卷渲染落盘（成功 → succeeded，失败 → failed + code）。
 *        已过期作业惰性清理（元数据 + 文件目录，清理失败 fail-open）后返回 NOT_FOUND。
 */
int export_job_get(sqlite3 *db, int user_id, const char *role,
                   const char *job_id, const char *base_dir, cJSON **out_job);

/**
 * @brief 失败卷重试（契约 §9.4）。
 *        select_ids 为 NULL/0 时重置全部 failed 项；否则仅重置交集中的 failed 项
 *        （不在交集中的 id 忽略）。已成功项不受影响、不重建文件。
 */
int export_job_retry(sqlite3 *db, int user_id, const char *role,
                     const char *job_id, const int *select_ids, int select_count,
                     const char *base_dir, cJSON **out_job);

/**
 * @brief 下载某卷文件（契约 §9.5）。
 *        归属校验通过后做卷级复核：不可见 → EXAM_NOT_FOUND；非归属方且策略禁止 →
 *        FORBIDDEN（撤权后不能再下载旧文件）；item 非 succeeded → ITEM_NOT_READY；
 *        作业/文件缺失或已过期 → NOT_FOUND。
 * @param out_file  输出文件内容（调用方 export_buffer_free）。
 * @param out_format 输出该作业的格式名（如 "pdf"，用于 Content-Type/扩展名）。
 */
int export_job_download(sqlite3 *db, int user_id, const char *role,
                        const char *job_id, int exam_id, const char *base_dir,
                        ExportBuffer *out_file, char *out_format, size_t format_sz);

#endif /* AIQB_EXPORT_JOB_H */
