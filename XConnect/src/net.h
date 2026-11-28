/* TCP 跨平台封装（WinSock2 / POSIX）。 */
#ifndef XCONNECT_NET_H
#define XCONNECT_NET_H

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>   /* Sleep 等（winsock2 在前避免冲突） */
typedef SOCKET net_sock_t;
#define NET_INVALID INVALID_SOCKET
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
typedef int net_sock_t;
#define NET_INVALID (-1)
#endif

/* 一次性初始化网络库（线程安全可多次调用）。返回 0 成功。 */
int net_init(void);

/* 创建并绑定监听 socket。返回 NET_INVALID 失败。 */
net_sock_t net_listen(int port);

/* 阻塞等待一个连接（取消：返回 NET_INVALID 且 errno 为 EINTR）。 */
net_sock_t net_accept(net_sock_t lsock);

/* 读取一行（以 \n 结尾），去掉尾部 \r\n。返回行长度；0=对方关闭；<0 错误。 */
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

/* 发送全部字节。返回 0 成功，<0 失败。 */
int net_write_all(net_sock_t sock, const char* buf, int len);

/* 发送一行文本（自动追加 \n，若缺失）。 */
int net_send_line(net_sock_t sock, const char* line);

void net_close(net_sock_t sock);

/* 只 shutdown 不 close：用于唤醒其它线程中阻塞的 recv/accept，
 * 由该线程自己 close（避免 double-close）。 */
void net_shutdown(net_sock_t sock);

void net_sleep_ms(int ms);

#endif
