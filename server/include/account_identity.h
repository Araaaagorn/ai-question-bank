#ifndef AIQB_ACCOUNT_IDENTITY_H
#define AIQB_ACCOUNT_IDENTITY_H

/* 供会话与教师归属校验共用的参数化子查询。仅传入 SQL 占位符或固定列名。
 * 旧账号缺 status 时视为 active。ID 重复、角色过期或账号禁用时均无匹配。 */
#define ACTIVE_IDENTITY_SQL(id_expr, role_expr) \
    "SELECT u.key_name FROM users u WHERE u.value_name='id' AND u.value=CAST(" id_expr " AS TEXT) " \
    "AND EXISTS(SELECT 1 FROM users r WHERE r.key_name=u.key_name AND r.value_name='role' " \
    "AND r.value=" role_expr ") " \
    "AND COALESCE((SELECT value FROM users st WHERE st.key_name=u.key_name " \
    "AND st.value_name='status'),'active')='active' " \
    "AND (SELECT count(*) FROM users i WHERE i.value_name='id' AND i.value=u.value)=1"

#endif
