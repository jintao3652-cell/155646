#include "json.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- 内部解析器 ----------------
 *
 * 内存策略（性能）：一次 json_parse 可能产生数万个节点（256 玩家名单
 * ≈ 2.5 万节点），旧实现每节点/每字符串各一次 malloc/free —— 分配器
 * 开销与堆碎片都不可忽略。现在用块分配器：节点与字符串从 64KB 大块里
 * 顺序分配，整棵树 O(块数) 次分配；json_free 一次释放全部块。
 * 根节点的 arena 字段指向块链表头；解析中途失败也只整批释放。
 */

typedef struct JsonBlock {
    struct JsonBlock* next;
    size_t used;   /* 已用字节数（恒为 8 的倍数） */
    size_t cap;    /* 数据区容量 */
    /* 数据区紧随结构体之后。对齐：Json 含 double 需要 8 字节对齐，
     * sizeof(JsonBlock)=24、malloc 返回 16 对齐 → 数据区起点 8 对齐；
     * used 恒为 8 的倍数 → 每次分配都 8 对齐。 */
} JsonBlock;

#define JSON_BLOCK_SIZE (64 * 1024)

static void* arena_alloc(JsonBlock** head, size_t n) {
    JsonBlock* b;
    void* p;

    n = (n + 7u) & ~(size_t)7u;
    if (!*head || (*head)->cap - (*head)->used < n) {
        size_t cap = JSON_BLOCK_SIZE;
        JsonBlock* nb;
        if (n + sizeof(JsonBlock) > cap) cap = n + sizeof(JsonBlock) + 64u;
        nb = (JsonBlock*)malloc(sizeof(JsonBlock) + cap);
        if (!nb) return NULL;
        nb->used = 0;
        nb->cap = cap;
        nb->next = *head;
        *head = nb;
    }
    b = *head;
    p = (char*)(b + 1) + b->used;
    b->used += n;
    return p;
}

static void arena_free_all(JsonBlock* head) {
    while (head) {
        JsonBlock* nx = head->next;
        free(head);
        head = nx;
    }
}

typedef struct {
    const char* p;
    int fail;
    JsonBlock* arena;
} ParseCtx;

static void skip_ws(ParseCtx* c) {
    while (*c->p && isspace((unsigned char)*c->p)) c->p++;
}

static Json* node(JsonType t, ParseCtx* c) {
    Json* j = (Json*)arena_alloc(&c->arena, sizeof(Json));
    if (j) {
        j->next = NULL;
        j->key = NULL;
        j->type = t;
        j->num = 0.0;
        j->bval = 0;
        j->sval = NULL;
        j->child = NULL;
        j->arena = NULL;
    }
    return j;
}

static Json* parse_value(ParseCtx* c);

/* "..." 字符串：从 arena 分配精确长度。
 * 转义序列原样保留（与旧实现一致：不解码 \n 等，只把 \" 视为普通字节
 * 而非字符串结束符），调用方可接受 UTF-8 直接字节。 */
static char* parse_string(ParseCtx* c) {
    const char* start;
    size_t len;
    char* out;

    c->p++; /* 跳过 " */
    start = c->p;
    while (*c->p && *c->p != '"') {
        if (*c->p == '\\') {
            c->p++;
            if (!*c->p) break;
        }
        c->p++;
    }
    if (*c->p != '"') { c->fail = 1; return NULL; }
    len = (size_t)(c->p - start);
    c->p++;   /* 跳过收尾 " */

    out = (char*)arena_alloc(&c->arena, len + 1);
    if (!out) { c->fail = 1; return NULL; }
    if (len) memcpy(out, start, len);
    out[len] = '\0';
    return out;
}

static Json* parse_array(ParseCtx* c) {
    Json* arr = node(JSON_ARR, c);
    Json** tail;
    if (!arr) { c->fail = 1; return NULL; }
    tail = &arr->child;
    c->p++; /* [ */
    skip_ws(c);
    if (*c->p == ']') { c->p++; return arr; }
    while (1) {
        Json* el = parse_value(c);
        if (!el || c->fail) { c->fail = 1; return NULL; }   /* 整批释放 */
        *tail = el;
        tail = &el->next;
        skip_ws(c);
        if (*c->p == ',') { c->p++; skip_ws(c); continue; }
        if (*c->p == ']') { c->p++; return arr; }
        c->fail = 1;
        return NULL;
    }
}

static Json* parse_object(ParseCtx* c) {
    Json* obj = node(JSON_OBJ, c);
    Json** tail;
    if (!obj) { c->fail = 1; return NULL; }
    tail = &obj->child;
    c->p++; /* { */
    skip_ws(c);
    if (*c->p == '}') { c->p++; return obj; }
    while (1) {
        char* key;
        Json* val;
        skip_ws(c);
        if (*c->p != '"') { c->fail = 1; return NULL; }
        key = parse_string(c);
        if (!key) { c->fail = 1; return NULL; }
        skip_ws(c);
        if (*c->p != ':') { c->fail = 1; return NULL; }
        c->p++;
        skip_ws(c);
        val = parse_value(c);
        if (!val || c->fail) { c->fail = 1; return NULL; }
        val->key = key;
        *tail = val;
        tail = &val->next;
        skip_ws(c);
        if (*c->p == ',') { c->p++; continue; }
        if (*c->p == '}') { c->p++; return obj; }
        c->fail = 1;
        return NULL;
    }
}

static Json* parse_value(ParseCtx* c) {
    skip_ws(c);
    if (!*c->p) { c->fail = 1; return NULL; }
    if (*c->p == '{') return parse_object(c);
    if (*c->p == '[') return parse_array(c);
    if (*c->p == '"') {
        Json* j = node(JSON_STR, c);
        if (!j) { c->fail = 1; return NULL; }
        j->sval = parse_string(c);
        if (!j->sval) { c->fail = 1; return NULL; }
        return j;
    }
    if (strncmp(c->p, "true", 4) == 0) {
        c->p += 4;
        Json* j = node(JSON_BOOL, c);
        if (!j) { c->fail = 1; return NULL; }
        j->bval = 1;
        return j;
    }
    if (strncmp(c->p, "false", 5) == 0) {
        c->p += 5;
        Json* j = node(JSON_BOOL, c);
        if (!j) { c->fail = 1; return NULL; }
        j->bval = 0;
        return j;
    }
    if (strncmp(c->p, "null", 4) == 0) {
        c->p += 4;
        return node(JSON_NULL, c);
    }
    /* 数字 */
    {
        char* end;
        double d = strtod(c->p, &end);
        Json* j;
        if (end == c->p) { c->fail = 1; return NULL; }
        c->p = end;
        j = node(JSON_NUM, c);
        if (!j) { c->fail = 1; return NULL; }
        j->num = d;
        return j;
    }
}

/* ---------------- 公开 API ---------------- */

Json* json_parse(const char* text) {
    ParseCtx c;
    Json* j;
    c.p = text;
    c.fail = 0;
    c.arena = NULL;
    j = parse_value(&c);
    if (!j || c.fail) {
        arena_free_all(c.arena);   /* 中途失败也整批释放，无泄漏 */
        return NULL;
    }
    j->arena = c.arena;   /* 根节点持有块链；json_free 据此整树释放 */
    return j;
}

void json_free(Json* j) {
    if (!j) return;
    if (j->arena) {
        /* arena 树：O(块数) 释放。根节点本身也在块内，无需单独 free。 */
        arena_free_all((JsonBlock*)j->arena);
        return;
    }
    /* 非 arena 节点（手工构造的树）：沿用旧的递归释放 */
    json_free(j->child);
    json_free(j->next);
    free(j->key);
    free(j->sval);
    free(j);
}

const Json* json_get(const Json* obj, const char* key) {
    const Json* it;
    if (!obj || obj->type != JSON_OBJ) return NULL;
    for (it = obj->child; it; it = it->next)
        if (it->key && strcmp(it->key, key) == 0) return it;
    return NULL;
}

const Json* json_at(const Json* arr, int i) {
    const Json* it;
    int n = 0;
    if (!arr || arr->type != JSON_ARR) return NULL;
    for (it = arr->child; it; it = it->next) {
        if (n == i) return it;
        n++;
    }
    return NULL;
}

int json_len(const Json* j) {
    int n = 0;
    const Json* it;
    if (!j || (j->type != JSON_ARR && j->type != JSON_OBJ)) return 0;
    for (it = j->child; it; it = it->next) n++;
    return n;
}
