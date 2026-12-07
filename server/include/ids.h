#ifndef AIQB_IDS_H
#define AIQB_IDS_H

#include <sqlite3.h>

/* 原子分配 namespace 的下一个正整数 ID，写入 *out_id。
 * 保证：全局唯一、单调递增；并发调用绝不返回相同值。
 * 返回 0 成功 / -1 失败。 */
int id_next(sqlite3 *db, const char *namespace, int *out_id);

#endif /* AIQB_IDS_H */
