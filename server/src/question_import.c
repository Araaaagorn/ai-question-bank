#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "question_import.h"

/* 单批上限：防止异常长文本拖垮请求线程。 */
#define MAX_IMPORT_QUESTIONS 500

/* ── 追加写缓冲（题干/答案等变长文本拼接） ── */

typedef struct { char *data; size_t len, cap; } Buf;

static int buf_putn(Buf *b, const char *s, size_t n) {
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 128;
        while (cap < b->len + n + 1) {
            if (cap > (SIZE_MAX - 1) / 2) return 0;
            cap *= 2;
        }
        char *next = realloc(b->data, cap);
        if (!next) return 0;
        b->data = next;
        b->cap = cap;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
    return 1;
}

/* 追加一段；已有内容时先补分隔符。 */
static int buf_join(Buf *b, const char *sep, const char *s, size_t n) {
    return (!b->len || buf_putn(b, sep, strlen(sep))) && buf_putn(b, s, n);
}

/* ── 行视图：指向原文的切片，不拷贝 ── */

typedef struct { const char *p; size_t n; } Line;

/* 取下一行（不含 \n/\r），推进游标；返回空切片表示文本结束。 */
static Line next_line(const char **cursor) {
    const char *p = *cursor;
    const char *nl = strchr(p, '\n');
    size_t n = nl ? (size_t)(nl - p) : strlen(p);
    *cursor = nl ? nl + 1 : p + n;
    if (n && p[n - 1] == '\r') n--;
    return (Line){p, n};
}

static Line trim_line(Line l) {
    size_t a = 0, b = l.n;
    while (a < b && isspace((unsigned char)l.p[a])) a++;
    while (b > a && isspace((unsigned char)l.p[b - 1])) b--;
    return (Line){l.p + a, b - a};
}

/* 去掉行两端的 ** 加粗包裹（标记行常被加粗）。 */
static Line unbold(Line l) {
    while (l.n >= 2 && l.p[0] == '*' && l.p[1] == '*') { l.p += 2; l.n -= 2; }
    while (l.n >= 2 && l.p[l.n - 1] == '*' && l.p[l.n - 2] == '*') l.n -= 2;
    return trim_line(l);
}

/* 标题行：1~6 个 # 后接空白；返回标题层级（0 = 非标题）。 */
static int heading_level(Line l) {
    size_t i = 0;
    while (i < l.n && l.p[i] == '#' && i < 6) i++;
    return i && i < l.n && (l.p[i] == ' ' || l.p[i] == '\t') ? (int)i : 0;
}

/* 标记行：「关键词 + 可选冒号（:/：）」开头；命中时 *value 为剩余值。
 * 裸词（答案/解析/知识点/难度）要求其后是冒号、空白或行尾，
 * 避免「解析几何」「答题卡」这类题干开头被误吞；【】包裹形式无此限制。 */
static int marker_value(Line l, const char *word, int bracketed, Line *value) {
    size_t w = strlen(word);
    if (l.n < w || memcmp(l.p, word, w)) return 0;
    Line v = {l.p + w, l.n - w};
    if (!bracketed && v.n && v.p[0] != ':' && v.p[0] != ' ' && v.p[0] != '\t' &&
        !(v.n >= 3 && !memcmp(v.p, "：", 3)))
        return 0;
    v = trim_line(v);
    if (v.n && v.p[0] == ':') v = (Line){v.p + 1, v.n - 1};
    else if (v.n >= 3 && !memcmp(v.p, "：", 3)) v = (Line){v.p + 3, v.n - 3};
    *value = trim_line(v);
    return 1;
}

/* 选项行：「A. 文本」/「A、文本」/「A．文本」/「A: 文本」（label 为 A-Z）。 */
static int option_line(Line l, char *label, Line *text) {
    if (l.n < 2 || l.p[0] < 'A' || l.p[0] > 'Z') return 0;
    size_t sep = 0;
    if (l.p[1] == '.' || l.p[1] == ':') sep = 1;
    else if (l.n >= 4 && (!memcmp(l.p + 1, "、", 3) || !memcmp(l.p + 1, "．", 3) ||
                          !memcmp(l.p + 1, "：", 3))) sep = 3;
    if (!sep) return 0;
    Line v = trim_line((Line){l.p + 1 + sep, l.n - 1 - sep});
    if (!v.n) return 0;
    *label = l.p[0];
    *text = v;
    return 1;
}

/* ── 题目块：一题的中间形态 ── */

typedef struct {
    Buf content, answer, analysis, points, tags;
    int difficulty;
    cJSON *options;     /* 延迟创建；存在选项即单选题 */
} Block;

static void block_reset(Block *b) {
    free(b->content.data);
    free(b->answer.data);
    free(b->analysis.data);
    free(b->points.data);
    free(b->tags.data);
    cJSON_Delete(b->options);
    memset(b, 0, sizeof *b);
}

/* 完全无内容的块（标题前导、连续空行）不产生题目。 */
static int block_empty(const Block *b) {
    return !b->content.len && !b->answer.len && !b->analysis.len && !b->points.len &&
           !b->tags.len && !b->difficulty && (!b->options || !cJSON_GetArraySize(b->options));
}

static int add_field(cJSON *q, const char *name, cJSON *value) {
    if (value && cJSON_AddItemToObject(q, name, value)) return 1;
    cJSON_Delete(value);
    return 0;
}

/* 三字节中文分隔符判定；p[1]/p[2] 可能越过 NUL 的字节不读（防御非法 UTF-8 尾）。 */
static int wide_sep(const char *p) {
    return p[0] && p[1] && p[2] &&
           (!memcmp(p, "，", 3) || !memcmp(p, "、", 3) || !memcmp(p, "；", 3));
}

/* 知识点串 → 字符串数组（就地填入已挂接的 arr）；分隔符：， 、 , ； ; 空白。 */
static int split_points(const char *s, cJSON *arr) {
    const char *p = s;
    while (*p) {
        while (*p && (isspace((unsigned char)*p) || *p == ',' || *p == ';' || wide_sep(p)))
            p += (*p & 0x80) ? 3 : 1;
        const char *start = p;
        while (*p && !isspace((unsigned char)*p) && *p != ',' && *p != ';' && !wide_sep(p))
            p++;
        if (p == start) continue;
        char *token = strndup(start, (size_t)(p - start));
        if (!token) return 0;
        cJSON *item = cJSON_CreateString(token);
        free(token);
        if (!item || !cJSON_AddItemToArray(arr, item)) {
            cJSON_Delete(item);
            return 0;
        }
    }
    return 1;
}

/* 单选题答案规整为首个 A-Z 字母；找不到时归整为空串，
 * 交给校验按 answer 字段报单题失败（不能让单题数据问题变成整批 500）。 */
static char *choice_answer(const Buf *answer) {
    for (size_t i = 0; i < answer->len; ++i) {
        if (answer->data[i] >= 'A' && answer->data[i] <= 'Z') {
            char *one = malloc(2);
            if (one) { one[0] = answer->data[i]; one[1] = '\0'; }
            return one;
        }
    }
    return strndup("", 0);
}

/* 块 → 题目字段对象（六字段齐全，交由 question_prepare 校验）。
 * 本函数接管块内 options 的所有权；失败返回 NULL。 */
static cJSON *block_to_json(Block *b) {
    int choice = b->options && cJSON_GetArraySize(b->options) > 0;
    char *answer = choice ? choice_answer(&b->answer)
                          : (b->answer.len ? strndup(b->answer.data, b->answer.len) : NULL);
    if (b->answer.len && !answer) {     /* strndup/malloc 失败 */
        return NULL;
    }
    cJSON *q = cJSON_CreateObject();
    if (!q ||
        !add_field(q, "content", cJSON_CreateString(b->content.data ? b->content.data : "")) ||
        !add_field(q, "type", cJSON_CreateString(choice ? "single_choice" : "short_answer")) ||
        !add_field(q, "answer", cJSON_CreateString(answer ? answer : "")) ||
        !add_field(q, "analysis",
                   cJSON_CreateString(b->analysis.data ? b->analysis.data : ""))) {
        free(answer);
        cJSON_Delete(q);
        return NULL;
    }
    free(answer);
    cJSON *options = b->options;
    b->options = NULL;
    if (!options) options = cJSON_CreateArray();
    if (!options || !cJSON_AddItemToObject(q, "options", options)) {
        cJSON_Delete(options);          /* 仅未挂接时删除；挂接成功归 q 所有 */
        cJSON_Delete(q);
        return NULL;
    }
    cJSON *points = cJSON_CreateArray();
    if (!points || !cJSON_AddItemToObject(q, "knowledge_points", points)) {
        cJSON_Delete(points);
        cJSON_Delete(q);
        return NULL;
    }
    if (b->points.len &&
        !split_points(b->points.data, cJSON_GetObjectItemCaseSensitive(q, "knowledge_points"))) {
        cJSON_Delete(q);
        return NULL;
    }
    if ((b->difficulty && !cJSON_AddNumberToObject(q, "difficulty", b->difficulty)) ||
        (b->tags.len && (!cJSON_AddArrayToObject(q, "tags") ||
         !split_points(b->tags.data, cJSON_GetObjectItemCaseSensitive(q, "tags"))))) {
        cJSON_Delete(q);
        return NULL;
    }
    return q;
}

/* 收束当前块：非空则转换为题目挂到数组；随后重置以备下一题。 */
static int block_flush(Block *b, cJSON *out) {
    if (!block_empty(b)) {
        cJSON *q = block_to_json(b);
        if (!q || !cJSON_AddItemToArray(out, q)) {
            cJSON_Delete(q);
            return 0;
        }
    }
    block_reset(b);
    return 1;
}

/* 题干追加一行（换行连接）。 */
static int content_line(Block *b, Line l) {
    return buf_join(&b->content, "\n", l.p, l.n);
}

/* 选项行入块。optext 为指向原文的非 NUL 结尾切片，须先拷贝再造 cJSON 字符串。 */
static int option_add(Block *b, char label, Line optext) {
    if (!b->options) b->options = cJSON_CreateArray();
    char *copy = strndup(optext.p, optext.n);
    char name[2] = {label, '\0'};
    cJSON *opt = cJSON_CreateObject();
    int ok = b->options && copy && opt &&
             add_field(opt, "label", cJSON_CreateString(name)) &&
             add_field(opt, "text", cJSON_CreateString(copy)) &&
             cJSON_AddItemToArray(b->options, opt);
    free(copy);
    if (!ok) cJSON_Delete(opt);         /* 仅未挂接时删除；挂接成功归数组所有 */
    return ok;
}

cJSON *question_import_parse(const char *format, const char *text, const char **error) {
    int latex = format && !strcmp(format, "latex");
    if (!format || (!latex && strcmp(format, "markdown") && strcmp(format, "text"))) {
        *error = "format 仅支持 markdown、text 或 latex";
        return NULL;
    }
    if (!text || !*text) {
        *error = "text 为必填非空字段";
        return NULL;
    }
    int markdown = !strcmp(format, "markdown");

    /* 预扫描：markdown 全文存在标题行则按标题分题，否则按空行分题。 */
    int by_heading = 0;
    if (markdown) {
        const char *scan = text;
        while (*scan && !by_heading) {
            if (heading_level(trim_line(next_line(&scan)))) by_heading = 1;
        }
    }

    cJSON *out = cJSON_CreateArray();
    if (!out) {
        *error = "内存不足";
        return NULL;
    }
    Block cur;
    memset(&cur, 0, sizeof cur);

    int inside = !latex && !by_heading;
    const char *cursor = text;
    while (*cursor) {
        Line line = trim_line(next_line(&cursor));
        if (latex) {
            static const char begin[] = "\\begin{question}", end[] = "\\end{question}";
            if (line.n == sizeof(begin) - 1 && !memcmp(line.p, begin, line.n)) {
                if (inside) goto malformed;
                inside = 1;
                continue;
            }
            if (line.n == sizeof(end) - 1 && !memcmp(line.p, end, line.n)) {
                if (!inside || block_empty(&cur)) goto malformed;
                if (!block_flush(&cur, out)) goto oom;
                inside = 0;
                continue;
            }
        }
        if (!line.n) {                      /* 空行：空行分题模式下为题间分隔 */
            if (!latex && !by_heading && !block_flush(&cur, out)) goto oom;
            continue;
        }
        if (by_heading && heading_level(line)) {   /* 标题分题：新标题开始新题 */
            inside = 1;
            if (!block_flush(&cur, out)) goto oom;
            size_t skip = (size_t)heading_level(line);
            Line title = trim_line((Line){line.p + skip, line.n - skip});
            if (title.n && !content_line(&cur, title)) goto oom;
            continue;
        }
        if (!inside) continue;
        Line plain = unbold(line), value;
        if (marker_value(plain, "【答案】", 1, &value) || marker_value(plain, "答案", 0, &value)) {
            cur.answer.len = 0;             /* 重复标记：后者覆盖 */
            if (!buf_putn(&cur.answer, value.p, value.n)) goto oom;
        } else if (marker_value(plain, "【解析】", 1, &value) ||
                   marker_value(plain, "解析", 0, &value)) {
            if (!buf_join(&cur.analysis, "\n", value.p, value.n)) goto oom;
        } else if (marker_value(plain, "【知识点】", 1, &value) ||
                   marker_value(plain, "知识点", 0, &value)) {
            if (!buf_join(&cur.points, "，", value.p, value.n)) goto oom;
        } else if (marker_value(plain, "【难度】", 1, &value) ||
                   marker_value(plain, "难度", 0, &value)) {
            /* 旧资料可能写“简单”等描述，保留忽略此类标记的兼容行为。 */
            if (value.n && isdigit((unsigned char)value.p[0]))
                cur.difficulty = value.n == 1 && value.p[0] != '0' ? value.p[0] - '0' : -1;
        } else if (marker_value(plain, "【标签】", 1, &value) ||
                   marker_value(plain, "标签", 0, &value)) {
            if (!buf_join(&cur.tags, "，", value.p, value.n)) goto oom;
        } else {
            char label;
            Line optext;
            if (option_line(plain, &label, &optext)) {
                if (!option_add(&cur, label, optext)) goto oom;
            } else if (!content_line(&cur, plain)) goto oom;
        }
    }
    if (latex && inside) goto malformed;
    if (!block_flush(&cur, out)) goto oom;
    block_reset(&cur);

    int total = cJSON_GetArraySize(out);
    if (!total) {
        cJSON_Delete(out);
        *error = "未解析到任何题目";
        return NULL;
    }
    if (total > MAX_IMPORT_QUESTIONS) {
        cJSON_Delete(out);
        *error = "单次最多导入 500 题";
        return NULL;
    }
    return out;

malformed:
    block_reset(&cur);
    cJSON_Delete(out);
    *error = "请让每道非空题目由独占一行的 \\begin{question} 与 \\end{question} 包围";
    return NULL;

oom:
    block_reset(&cur);
    cJSON_Delete(out);
    *error = "内存不足";
    return NULL;
}
