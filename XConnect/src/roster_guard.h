/* XConnect — roster 名单帧守卫（纯状态机，无 XPLM/网络依赖）。
 *
 * 为什么单独成模块：
 *   桥是单客户端协议，正常每秒只有一个生产者推一帧完整名单。2026-12-02
 *   现场出现 `players updated (n=N)` 与 `(n=0)` 每秒交替 —— 根因在客户端
 *   （NetworkModel 退休时漏停推送线程，孤儿模型继续用共享桥客户端推空名单），
 *   但插件是"名单是权威的"这条规则的最终执行者，必须自己扛住畸形输入。
 *
 * 两条规则（都能被单元测试穷举）：
 *   ① 来源认主：按 session（每个 NetworkModel 一个 UUID）或旧客户端的 mycid
 *      认主，非主来源的帧直接丢弃。只有两种换主情形：
 *        a) 旧主静默超过 ROSTER_OWNER_SILENT_SEC（客户端重启/退出）；
 *        b) 挑战者带人（n>0）而旧主在推空名单 —— 空名单永远打不过有人的名单。
 *      旧主只要还在每秒发声就不换主：这正是把"孤儿模型反复推空名单"
 *      挡在门外的关键（同 CID 的孤儿无法靠 mycid 区分，只能靠"谁在说话"）。
 *   ② 空帧去抖：单帧 n=0 不落账缺席，连续 ROSTER_EMPTY_CONFIRM 帧才认。
 *
 * 与业务状态（玩家表、CSL 实例）完全解耦：accept 只回答"这帧算不算数"。
 */
#ifndef XCONNECT_ROSTER_GUARD_H
#define XCONNECT_ROSTER_GUARD_H

#define ROSTER_EMPTY_CONFIRM    2
#define ROSTER_OWNER_SILENT_SEC 2.5   /* 旧主静默超过此时长即视为已退场 */
#define ROSTER_GUARD_LOG_SEC    30.0

typedef struct {
    char   owner[40];      /* 认主标识：session 优先，其次 mycid */
    double owner_at;       /* 主来源最近一次发声时刻 */
    int    owner_empty;    /* 主来源最近一帧是否空名单 */
    int    empty_streak;   /* 连续空名单帧数 */
    int    had_players;    /* 历史上出现过非空名单 */
    double log_at;         /* 守卫日志节流 */
} RosterGuard;

void roster_guard_reset(RosterGuard* g);

/* 判定一帧名单是否采纳。
 *   src : 来源标识（可为 NULL —— 旧报文既无 session 也无 mycid）
 *   n   : 本帧玩家数
 *   now : 单调时钟（秒）
 * 返回 1 = 采纳；0 = 丢弃（抖动或非主来源）。 */
int roster_guard_accept(RosterGuard* g, const char* src, int n, double now);

#endif /* XCONNECT_ROSTER_GUARD_H */