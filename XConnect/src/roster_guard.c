#include "roster_guard.h"

#include <string.h>

#include "xconnect.h"   /* xconnect_logf_v */

void roster_guard_reset(RosterGuard* g) {
    if (!g) return;
    memset(g, 0, sizeof(*g));
}

static void guard_log(RosterGuard* g, double now, const char* fmt, ...) {
    va_list ap;
    if (now - g->log_at < ROSTER_GUARD_LOG_SEC) return;
    g->log_at = now;
    va_start(ap, fmt);
    xconnect_logf_v(fmt, ap);
    va_end(ap);
}

static void guard_set_owner(RosterGuard* g, const char* src, double now) {
    snprintf(g->owner, sizeof(g->owner), "%s", src);
    g->owner_at = now;
}

int roster_guard_accept(RosterGuard* g, const char* src, int n, double now) {
    if (!g) return 1;

    /* ---- ① 来源认主 ---- */
    if (src && src[0]) {
        if (!g->owner[0]) {
            guard_set_owner(g, src, now);
        } else if (strcmp(src, g->owner) != 0) {
            int owner_silent = (now - g->owner_at > ROSTER_OWNER_SILENT_SEC);
            int owner_starved = (n > 0 && g->owner_empty);
            if (!owner_silent && !owner_starved) {
                guard_log(g, now,
                          "roster: 丢弃非主来源名单帧 src=%s（当前认主 %s，"
                          "n=%d）—— 客户端出现多生产者（多实例或孤儿模型推送）",
                          src, g->owner, n);
                return 0;
            }
            guard_log(g, now, "roster: 换主 %s -> %s（%s，旧来源已静默 %.1fs）",
                      g->owner, src,
                      owner_starved ? "挑战者带非空名单" : "旧来源已静默",
                      now - g->owner_at);
            guard_set_owner(g, src, now);
        } else {
            g->owner_at = now;
        }
        g->owner_empty = (n == 0);
    }

    /* ---- ② 空帧去抖 ---- */
    if (n == 0) {
        g->empty_streak++;
        if (g->had_players && g->empty_streak < ROSTER_EMPTY_CONFIRM) {
            guard_log(g, now, "roster: 空名单抖动（连续第 %d 帧），"
                              "暂不落缺席计数", g->empty_streak);
            return 0;
        }
    } else {
        g->empty_streak = 0;
        g->had_players = 1;
    }
    return 1;
}