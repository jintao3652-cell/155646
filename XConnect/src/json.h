/* 轻量 JSON 助手：递归下降解析器 + 查询 API。
 * 仅实现 XConnect 所需子集（对象/数组/字符串/数字/布尔/null）。
 * 解析失败返回 NULL；所有字符串 UTF-8。
 *
 * 内存策略：json_parse 用块分配器（arena）——节点与字符串从 64KB 大块
 * 里顺序分配，一份 256 玩家名单从 ~2.5 万次 malloc/free 降到 O(块数)。
 * 根节点的 arena 字段指向块链表；json_free 据此整树一次释放。
 * 非 arena 节点（手工构造的树）仍按旧的递归方式逐节点释放。
 */
#ifndef XCONNECT_JSON_H
#define XCONNECT_JSON_H

typedef enum {
    JSON_NULL = 0,
    JSON_BOOL,
    JSON_NUM,
    JSON_STR,
    JSON_ARR,
    JSON_OBJ
} JsonType;

typedef struct Json {
    struct Json* next;   /* 对象成员 / 数组元素 链 */
    char* key;           /* 对象成员名；数组元素为 NULL */
    JsonType type;
    double num;
    int bval;
    char* sval;
    struct Json* child;  /* 对象：首个成员；数组：首个元素 */
    void* arena;         /* 仅根节点使用：指向块链表（json_free 识别用） */
} Json;

/* 解析一段 JSON 文本（text 可含尾随空白）。失败返回 NULL。 */
Json* json_parse(const char* text);

/* 释放整棵树 */
void json_free(Json* j);

/* 对象成员查找（线性），无则返回 NULL */
const Json* json_get(const Json* obj, const char* key);

/* 数组第 i 个元素，越界返回 NULL */
const Json* json_at(const Json* arr, int i);

/* 元素个数（数组），对象返回 0 */
int json_len(const Json* j);

#endif
