/* roster_guard 单元测试（不需要 X-Plane）。
 *
 * 覆盖两条规则的全部边界：
 *   ① 来源仲裁：认主、丢弃非主来源、带人挑战立刻换主、冷却后换主、
 *      旧客户端（无 session/mycid）退回纯去抖；
 *   ② 空帧去抖：首帧空可采纳、"有人→单帧空"丢弃、"连续两帧空"采纳。
 *
 * 构建：cmake -DXCONNECT_BUILD_TESTS=ON … && ctest -R roster_guard
 */
#include <stdio.h>
#include <string.h>
#include <stdarg.h>

#include "roster_guard.h"

static int g_fail = 0;
static int g_case = 0;
static char g_last_log[512];

/* roster_guard.c 依赖的日志符号：测试里只记录不落盘。 */
void xconnect_logf_v(const char* fmt, va_list ap) {
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
}

static void check(int cond, const char* what) {
    if (!cond) {
        printf("FAIL [case %d] %s\n  last log: %s\n",
               g_case, what, g_last_log[0] ? g_last_log : "(none)");
        g_fail++;
    }
}

static void begin(const char* name) {
    g_case++;
    g_last_log[0] = '\0';
    printf("case %d: %s\n", g_case, name);
}

int main(void) {
    RosterGuard g;

    begin("首帧认主：新来源的名单帧必须采纳");
    roster_guard_reset(&g);
    check(roster_guard_accept(&g, "A", 2, 100.0) == 1, "首帧应采纳");
    check(strcmp(g.owner, "A") == 0, "应认 A 为主");

    begin("同源重复帧照常采纳");
    check(roster_guard_accept(&g, "A", 2, 101.0) == 1, "同源应采纳");

    begin("非主来源的空帧被丢弃（这就是 n=0 震荡的元凶帧）");
    check(roster_guard_accept(&g, "B", 0, 101.2) == 0, "B 的帧应丢弃");
    check(strcmp(g.owner, "A") == 0, "认主不应变化");

    begin("非主来源持续不足冷却期、且旧主仍在说话，继续丢弃");
    check(roster_guard_accept(&g, "A", 2, 103.0) == 1, "旧主 A 继续发声");
    check(roster_guard_accept(&g, "B", 0, 104.0) == 0, "旧主仍在，丢弃");
    check(roster_guard_accept(&g, "B", 1, 104.5) == 0,
          "B 带人但旧主非空（owner_empty=0），仍应丢弃");

    begin("旧主持续发声时，挑战者永远进不来（孤儿模型挡板）");
    {
        int t;
        int ok = 1;
        for (t = 110; t <= 120; t++) {
            if (roster_guard_accept(&g, "A", 2, (double)t) != 1) ok = 0;
            if (roster_guard_accept(&g, "B", 1, (double)t + 0.5) != 0) ok = 0;
        }
        check(ok, "每秒交替推 11 轮，B 一帧都不该被采纳");
        check(strcmp(g.owner, "A") == 0, "认主必须稳定在 A");
    }

    begin("旧主已静默（客户端重启）时，新来源立刻接过，不等冷却");
    roster_guard_reset(&g);
    check(roster_guard_accept(&g, "A", 2, 150.0) == 1, "A 首帧");
    /* A 之后不再发声；3s 后新客户端 B 上线（n>0，但旧主非空） */
    check(roster_guard_accept(&g, "B", 2, 153.0) == 1,
          "旧主静默 3s，B 应立刻接管");
    check(strcmp(g.owner, "B") == 0, "应换成 B");

    begin("空名单主被带人的挑战者立刻抢走");
    roster_guard_reset(&g);
    check(roster_guard_accept(&g, "A", 0, 200.0) == 1, "首帧空名单采纳");
    check(g.owner_empty == 1, "主来源应标记为空");
    check(roster_guard_accept(&g, "B", 1, 200.2) == 1,
          "带人的 B 应立刻接管，不能等 5s");
    check(strcmp(g.owner, "B") == 0, "应换成 B");
    check(g.owner_empty == 0, "B 非空");

    begin("空帧去抖：有人之后单帧空丢弃，连续两帧空才采纳");
    roster_guard_reset(&g);
    check(roster_guard_accept(&g, "A", 2, 300.0) == 1, "先有一帧带人");
    check(roster_guard_accept(&g, "A", 0, 301.0) == 0, "第 1 帧空应丢弃");
    check(g.empty_streak == 1, "空帧计数应为 1");
    check(roster_guard_accept(&g, "A", 0, 302.0) == 1, "第 2 帧空应采纳");
    check(g.empty_streak == 2, "空帧计数应为 2");
    check(roster_guard_accept(&g, "A", 0, 303.0) == 1, "后续空帧继续采纳");

    begin("空帧去抖：中间来了带人的帧，计数要清零");
    roster_guard_reset(&g);
    check(roster_guard_accept(&g, "A", 1, 400.0) == 1, "带人");
    check(roster_guard_accept(&g, "A", 0, 401.0) == 0, "第 1 帧空丢弃");
    check(roster_guard_accept(&g, "A", 1, 402.0) == 1, "带人帧采纳");
    check(g.empty_streak == 0, "空帧计数清零");
    check(roster_guard_accept(&g, "A", 0, 403.0) == 0,
          "再来的单帧空仍要丢弃（不能因为历史有人就放行）");

    begin("旧客户端（无来源标识）：不做仲裁，只做去抖");
    roster_guard_reset(&g);
    check(roster_guard_accept(&g, NULL, 2, 500.0) == 1, "无标识首帧采纳");
    check(roster_guard_accept(&g, NULL, 0, 501.0) == 0, "单帧空丢弃");
    check(roster_guard_accept(&g, NULL, 0, 502.0) == 1, "连续两帧空采纳");
    check(g.owner[0] == '\0', "不应凭空认主");

    begin("从未有过玩家时，空名单直接采纳（不清场上不存在的东西）");
    roster_guard_reset(&g);
    check(roster_guard_accept(&g, "A", 0, 600.0) == 1, "首帧空采纳");
    check(roster_guard_accept(&g, "A", 0, 601.0) == 1, "继续空也采纳");

    if (g_fail) {
        printf("\n%d 个断言失败\n", g_fail);
        return 1;
    }
    printf("\n全部通过（%d 组）\n", g_case);
    return 0;
}