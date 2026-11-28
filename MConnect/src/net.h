/* TCP 封装（WinSock2）。协议与 XConnect 完全一致（行分隔 JSON）。 */
#ifndef MCONNECT_NET_H
#define MCONNECT_NET_H

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>   /* winsock2 必须在前，否则 winsock.h 冲突 */
typedef SOCKET net_sock_t;
#define NET_INVALID INVALID_SOCKET
#endif

/* 一次性初始化网络库（可多次调用）。返回 0 成功。 */
int net_init(void);

/* 创建并绑定监听 socket（仅 127.0.0.1）。失败返回 NET_INVALID。 */
net_sock_t net_listen(int port);

/* 阻塞等待一个连接。 */
net_sock_t net_accept(net_sock_t lsock);

/* 读取一行（\n 结尾），去掉尾部 \r\n。返回行长；0=对端关闭；<0 错误；
 * -2 = 超长行已丢弃（调用方继续读下一条）。 */
int net_read_line(net_sock_t sock, char* buf, int size);

/* ---------------- 按块缓冲的行读取（性能） ----------------
 *
 * net_read_line 每个字节一次 recv：一份 256 玩家名单（~40KB JSON）就是
 * 4 万次系统调用，客户端 1s 推一次。net_read_line_buf 先把内核缓冲整块
 * 搬进用户态缓冲再逐行消费 —— 系统调用数从 O(字节数) 降到 O(字节数/8KB)。
 *
 * 返回值语义与 net_read_line 完全一致。每条新连接先 net_reader_reset
 * （结构体内存可复用）。 */
typedef struct {
    char buf[8192];
    int  len;   /* 缓冲内有效字节数 */
    int  pos;   /* 下一个待消费字节 */
} net_line_reader;

void net_reader_reset(net_line_reader* r);
int  net_read_line_buf(net_line_reader* r, net_sock_t sock, char* out, int outcap);

/* 发送全部字节。返回 0 成功。 */
int net_write_all(net_sock_t sock, const char* buf, int len);

/* 发送一行文本（自动补 \n）。 */
int net_send_line(net_sock_t sock, const char* line);

/* 首包嗅探：该连接是否 HTTP 请求（同端口双协议：桥接 JSON 行 / HTTP 快照）。 */
int net_peek_is_http(net_sock_t sock);

/* 消费掉 HTTP 请求头（GET/OPTIONS 无 body）。返回 0 成功。 */
int net_skip_http_head(net_sock_t sock);

/* 主动关闭并唤醒阻塞中的 accept/recv。 */
void net_close(net_sock_t sock);

/* 只 shutdown 不 close：唤醒其它线程中阻塞的 recv，由该线程自己关闭。 */
void net_shutdown(net_sock_t sock);

/* 让阻塞中的 accept 立刻返回（模拟器退出时用）。 */
void net_shutdown_listen(net_sock_t lsock);

#endif