/* MConnect 网络层单元测试：按块缓冲的行读取（net_read_line_buf）。
 *
 * 用 127.0.0.1 回环 socket 真收发，锁住四条语义（与旧逐字节
 * net_read_line 逐一对齐，替换实现时防回归）：
 *   1. 多行 / \r\n 去除 / 对端关闭时残留半行仍要交还
 *   2. 超长行丢弃（返回 -2）后数据流不错位，后续行照常读到
 *   3. 跨越 8KB 内部缓冲的超长内容能正确拼接（缓冲续填逻辑）
 *   4. net_reader_reset 复用结构体开新连接
 *
 * 不需要模拟器 / SimConnect。
 */
#include "net.h"

#include <stdio.h>
#include <string.h>
#include <windows.h>

static int g_fail = 0;
static int g_pass = 0;

static void check(int cond, const char* what, const char* detail) {
    if (cond) { g_pass++; printf("  PASS  %s\n", what); }
    else { g_fail++; printf("  FAIL  %s   [%s]\n", what, detail ? detail : ""); }
}

static void check_str(const char* got, const char* want, const char* what) {
    char d[256];
    snprintf(d, sizeof(d), "got=\"%s\" want=\"%s\"", got ? got : "(null)",
             want ? want : "(null)");
    check(got && want && strcmp(got, want) == 0, what, d);
}

/* 建一对已连接的回环 socket。返回 0 成功。 */
static int loopback_pair(net_sock_t* writer, net_sock_t* reader) {
    net_sock_t lsock;
    struct sockaddr_in addr;
    int len = (int)sizeof(addr);
    u_long nonzero = 1;

    lsock = socket(AF_INET, SOCK_STREAM, 0);
    if (lsock == NET_INVALID) return -1;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;   /* 系统分配临时端口 */
    if (bind(lsock, (struct sockaddr*)&addr, sizeof(addr)) != 0 ||
        listen(lsock, 1) != 0) { closesocket(lsock); return -1; }
    if (getsockname(lsock, (struct sockaddr*)&addr, &len) != 0) {
        closesocket(lsock);
        return -1;
    }
    *writer = socket(AF_INET, SOCK_STREAM, 0);
    if (*writer == NET_INVALID) { closesocket(lsock); return -1; }
    /* 写端非阻塞：send 在缓冲满时返回 -1 而不是挂死测试 */
    ioctlsocket(*writer, FIONBIO, &nonzero);
    if (connect(*writer, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        /* 非阻塞 connect 立即返回 WSAEWOULDBLOCK 属正常，等可写 */
        fd_set w;
        struct timeval tv = { 2, 0 };
        FD_ZERO(&w);
        FD_SET(*writer, &w);
        if (select(0, NULL, &w, NULL, &tv) <= 0) {
            closesocket(*writer);
            closesocket(lsock);
            return -1;
        }
    }
    *reader = accept(lsock, NULL, NULL);
    closesocket(lsock);
    return (*reader == NET_INVALID) ? -1 : 0;
}

static int send_all(net_sock_t s, const char* buf, int len) {
    int off = 0;
    while (off < len) {
        int n = send(s, buf + off, len - off, 0);
        if (n < 0) {
            int err = WSAGetLastError();
            if (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS) {
                Sleep(1);
                continue;
            }
            return -1;
        }
        off += n;
    }
    return 0;
}

int main(void) {
    WSADATA wsa;
    net_sock_t w = NET_INVALID, r = NET_INVALID;
    net_line_reader rx;
    char out[512];
    char big[9012];
    int n;

    printf("== MConnect net 缓冲行读取测试 ==\n\n");
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        printf("  !! WSAStartup failed\n");
        return 1;
    }

    /* --- 1. 多行 / \r\n / 关闭时残留半行 --- */
    printf("[1] 多行、\\r\\n 去除、EOF 半行\n");
    if (loopback_pair(&w, &r) != 0) {
        printf("  !! loopback setup failed\n");
        return 1;
    }
    send_all(w, "alpha\nbeta\r\ngamma", 17);
    shutdown(w, SD_SEND);   /* 关闭写端：EOF */
    net_reader_reset(&rx);
    n = net_read_line_buf(&rx, r, out, (int)sizeof(out));
    check(n == 5, "第 1 行长度 5", NULL);
    check_str(out, "alpha", "第 1 行内容");
    n = net_read_line_buf(&rx, r, out, (int)sizeof(out));
    check(n == 4, "第 2 行长度 4（\\r 已去除）", NULL);
    check_str(out, "beta", "第 2 行内容");
    n = net_read_line_buf(&rx, r, out, (int)sizeof(out));
    check(n == 5, "EOF 时残留半行交还（旧行为）", NULL);
    check_str(out, "gamma", "残留半行内容");
    n = net_read_line_buf(&rx, r, out, (int)sizeof(out));
    check(n == 0, "EOF 后返回 0", NULL);
    closesocket(w);
    closesocket(r);

    /* --- 2. 超长行丢弃后数据流不错位 --- */
    printf("\n[2] 超长行丢弃（-2）后不错位\n");
    if (loopback_pair(&w, &r) != 0) {
        printf("  !! loopback setup failed\n");
        return 1;
    }
    send_all(w, "toolongline\nshort\n", 18);
    shutdown(w, SD_SEND);
    net_reader_reset(&rx);
    n = net_read_line_buf(&rx, r, out, 8);   /* outcap=8：装不下 11 字节 */
    check(n == -2, "超长行返回 -2", NULL);
    n = net_read_line_buf(&rx, r, out, (int)sizeof(out));
    check(n == 5, "后续行照常读到", NULL);
    check_str(out, "short", "后续行内容");
    n = net_read_line_buf(&rx, r, out, (int)sizeof(out));
    check(n == 0, "EOF", NULL);
    closesocket(w);
    closesocket(r);

    /* --- 3. 跨越 8KB 内部缓冲的超长行 --- */
    printf("\n[3] 跨 8KB 内部缓冲的续填\n");
    if (loopback_pair(&w, &r) != 0) {
        printf("  !! loopback setup failed\n");
        return 1;
    }
    memset(big, 'x', sizeof(big));
    /* 第 1 行 = 9000 个 'x'（横跨内部 8KB 缓冲，丢弃途中须续填）+ \n；
     * 第 2 行 "tail" 验证丢弃后数据流不错位。 */
    send_all(w, big, 9000);
    send_all(w, "\n", 1);
    send_all(w, "tail\n", 5);
    shutdown(w, SD_SEND);
    net_reader_reset(&rx);
    n = net_read_line_buf(&rx, r, out, (int)sizeof(out));
    /* 9000 字节超出 512 的输出缓冲 → 应判超长并整体丢弃（丢弃途中须
     * 多次续填内部缓冲），不错位 */
    check(n == -2, "超过输出缓冲的行被丢弃", NULL);
    n = net_read_line_buf(&rx, r, out, (int)sizeof(out));
    check(n == 4, "内部缓冲续填后仍能读到下一行", NULL);
    check_str(out, "tail", "下一行内容");
    n = net_read_line_buf(&rx, r, out, (int)sizeof(out));
    check(n == 0, "EOF", NULL);
    closesocket(w);
    closesocket(r);

    /* --- 4. reset 复用 --- */
    /* --- 4. reset 复用（换连接场景，与 net_thread 用法一致） ---
     * 连接 1 发送 "old\nXX"：读走第 1 行后缓冲里残留无换行的 "XX"；
     * 换新连接前必须 reset，否则上一连接的残字会串进新连接的数据流。 */
    printf("\n[4] net_reader_reset 复用\n");
    if (loopback_pair(&w, &r) != 0) {
        printf("  !! loopback setup failed\n");
        return 1;
    }
    send_all(w, "old\nXX", 6);
    shutdown(w, SD_SEND);
    net_reader_reset(&rx);
    n = net_read_line_buf(&rx, r, out, (int)sizeof(out));
    check(n == 3, "连接 1 第 1 行", NULL);
    check_str(out, "old", "连接 1 第 1 行内容");
    closesocket(w);
    closesocket(r);
    if (loopback_pair(&w, &r) != 0) {
        printf("  !! loopback setup failed\n");
        return 1;
    }
    send_all(w, "fresh\n", 6);
    shutdown(w, SD_SEND);
    net_reader_reset(&rx);   /* 换连接：上一连接的残留（XX）必须清空 */
    check(rx.len == 0 && rx.pos == 0, "reset 清空缓冲游标", NULL);
    n = net_read_line_buf(&rx, r, out, (int)sizeof(out));
    check(n == 5, "新连接第 1 行", NULL);
    check_str(out, "fresh", "reset 后不串上一连接的残字");
    closesocket(w);
    closesocket(r);

    printf("\n== 结果: %d 通过, %d 失败 ==\n", g_pass, g_fail);
    WSACleanup();
    return g_fail == 0 ? 0 : 1;
}
