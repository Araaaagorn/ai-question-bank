#ifndef AIQB_PASSWORD_H
#define AIQB_PASSWORD_H

#define PASSWORD_HASH_CAP 128

/* Argon2id 的 PHC 编码包含参数和独立随机盐。不得在持有数据库写锁时调用。 */
int password_encode(const char *password, char out[PASSWORD_HASH_CAP]);
/* 返回 1 验证通过，0 不匹配，-1 计算出错。旧格式只读，命中时 *legacy=1。 */
int password_verify(const char *password, const char *encoded, int *legacy);

#endif
