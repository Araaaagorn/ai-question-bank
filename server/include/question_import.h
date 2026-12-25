#ifndef AIQB_QUESTION_IMPORT_H
#define AIQB_QUESTION_IMPORT_H
#include "cJSON.h"

/* 题目批量导入解析器（TEA-10，docs/questions.md「POST /api/v1/questions/import」）。
 *
 * 将多题文本拆分为题目字段对象数组，数组元素含
 * content/type/answer/analysis/options/knowledge_points 六个字段，
 * 交由 question_prepare 逐题校验（本模块不做业务校验）。
 *
 * format 支持 "markdown" / "text" / "latex"；其余格式、空文本、解析不到题目、
 * 超过单次上限时返回 NULL，*error 为静态原因串（可直接用于 400 响应）。
 * 成功返回 cJSON 数组，由调用者 cJSON_Delete。 */
cJSON *question_import_parse(const char *format, const char *text, const char **error);

#endif
