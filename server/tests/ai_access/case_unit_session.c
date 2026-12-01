#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "auth.h"

static int fail_source = 1;
static unsigned char nonce = 0x11;
static int calls;
int __wrap_RAND_bytes(unsigned char *buffer, int count) {
    calls++;
    if (fail_source) return 0;
    memset(buffer,nonce,(size_t)count); return 1;
}
int main(void) {
    char first_buf[SESSION_TOKEN_LEN + 1];
    /* 随机源失败 → 拒绝创建 */
    assert(session_create(1, "student", "first", first_buf, sizeof(first_buf)) != 0);
    fail_source = 0;
    assert(session_create(1, "student", "first", first_buf, sizeof(first_buf)) == 0);
    assert(strlen(first_buf) == SESSION_TOKEN_LEN);
    char saved[SESSION_TOKEN_LEN + 1]; memcpy(saved, first_buf, sizeof(saved));
    int before = calls;
    /* nonce 不变 → 每次生成同一 token → 5 次碰撞耗尽后拒绝 */
    char collision_buf[SESSION_TOKEN_LEN + 1];
    assert(session_create(2, "student", "collision", collision_buf, sizeof(collision_buf)) != 0 && calls - before == 5);
    /* 值拷贝语义：lookup 把身份拷贝进调用方结构 */
    SessionInfo info;
    assert(session_lookup(saved, &info) == 0 && info.user_id == 1);
    nonce = 0x22;
    char second_buf[SESSION_TOKEN_LEN + 1];
    assert(session_create(2, "student", "second", second_buf, sizeof(second_buf)) == 0);
    assert(strcmp(saved, second_buf) != 0);
    SessionInfo info2;
    assert(session_lookup(second_buf, &info2) == 0 && info2.user_id == 2);
    session_destroy(saved);
    SessionInfo info3;
    assert(session_lookup(saved, &info3) != 0);
    puts("PASS: 随机源失败和碰撞耗尽时拒绝创建，会话格式/身份及登出保持兼容");
    return 0;
}
