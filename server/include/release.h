#ifndef AIQB_RELEASE_H
#define AIQB_RELEASE_H

#include "config.h"

/* 安装器从私有管道传入两行 UTF-8，再由服务端校验并初始化。 */
int release_init_admin(const char *path);
int release_credentials_valid(const char *username, const char *password);
int release_validate(const AppConfig *cfg);

#endif
