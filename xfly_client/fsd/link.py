"""FSD 底层 TCP 链路：GB18030 编码、CRLF 行分帧、发送锁、断线回调。
"""

from __future__ import annotations

import codecs
import socket
import threading
import time
from typing import Callable, Optional

DEFAULT_PORT = 6809
SERVER_CALLSIGN = "SERVER"

# swift readDataFromSocketMaxLines：单次最多解析 MaxLines=75-1=74 行，
# 超过就延时 DelayMs=10ms 再继续，并按 1.2× 放宽上限（突发防洪）。
MAX_LINES_PER_BATCH = 74
READ_AGAIN_DELAY = 0.010

# 单行上限。FSD 报文里最长的是 `$CQ…:ACC:{json}`（roster/部件），实测 < 2 KB；
# PI/位置包只有几十字节。留 8 KB 余量。
#
# 为什么必须有：`_receive_loop` 用 `self._rx += text` 累积文本，若对端（服务器
# 或中间人）持续发送不含 `\n` 的数据，`_rx` 会无上限增长 —— 每分钟几百 MB
# 内存 + 反复字符串拼接（O(n²)）。这不是理论问题：任何能连上我们 FSD 端口的
# 进程都能做到。超限时丢弃到下一个换行为止，并记一次日志。
MAX_LINE_BYTES = 8192


def split_lines(buf: str, text: str, limit: int = MAX_LINE_BYTES):
    """把新到的文本拼进缓冲并切行；超长行（无换行）整段丢弃。

    返回 `(lines, rest, dropped)`：
      - `lines`  —— 完整行（已去掉 `\\r`）
      - `rest`   —— 尚未成行的剩余部分（长度 ≤ limit）
      - `dropped`—— 是否丢弃了超长数据（调用方据此告警一次）
    """
    dropped = False
    buf += text
    lines: list[str] = []
    while True:
        idx = buf.find("\n")
        if idx < 0:
            break
        line = buf[:idx].rstrip("\r")
        buf = buf[idx + 1:]
        if line:
            lines.append(line)
    if len(buf) > limit:
        # 半行超限：丢掉，等下一个换行重新同步（不能只截断，否则残余会和
        # 后续数据拼成一条假报文）
        buf = ""
        dropped = True
    return lines, buf, dropped


class FsdLink:
    def __init__(self, host: str, port: int = DEFAULT_PORT) -> None:
        self.host = host
        self.port = port
        self._sock: Optional[socket.socket] = None
        self._rx = ""
        self._send_lock = threading.Lock()
        self._stop = threading.Event()
        self._rx_thread: Optional[threading.Thread] = None

        self.on_line: Optional[Callable[[str], None]] = None
        self.on_disconnected: Optional[Callable[[], None]] = None
        self.on_error: Optional[Callable[[Exception], None]] = None

    @property
    def connected(self) -> bool:
        return self._sock is not None

    def connect(self, timeout: float = 5.0) -> None:
        sock = socket.create_connection((self.host, self.port), timeout=timeout)
        sock.settimeout(1.0)
        self._sock = sock
        self._rx = ""
        self._stop.clear()
        self._rx_thread = threading.Thread(
            target=self._receive_loop, name="fsd-rx", daemon=True)
        self._rx_thread.start()

    def send(self, line: str) -> None:
        sock = self._sock
        if sock is None:
            raise RuntimeError("not connected")
        # ---- 出站帧注入防线（协议级，不是 SQLi/XSS）----
        # FSD 是 CRLF 分行的文本协议。任何进入报文的用户可控字符串
        # （私聊正文、ATIS、机组呼号、尾号、机型名）如果带 CR/LF，就会在
        # 接收端被切成**两条报文** —— 攻击者可借一条私聊注入 `#DP`/`$CQ`
        # 等任意命令。实测：text_message("A","B","hi\r\n#DP1:2") 会在对端
        # 变成 `#TMA:B:hi` + `#DP1:2` 两条。
        # 这里是所有出站报文的唯一闸口，比在每个 packet 构造函数里各加一遍
        # 更可靠（新增报文类型也不会漏）。替换成空格而不是删除：不改变字段
        # 数量与分隔符位置，服务端只会看到一条"字段里有空格"的非法报文。
        if "\r" in line or "\n" in line:
            line = line.replace("\r", " ").replace("\n", " ")
        # 出站也限长：对端/服务器同样可能被超长行打爆，且我们自己的
        # 接收端上限就是 MAX_LINE_BYTES，自己先发一条超限的纯属自杀。
        if len(line) > MAX_LINE_BYTES:
            line = line[:MAX_LINE_BYTES]
            if self.on_error:
                try:
                    self.on_error(RuntimeError(
                        f"出站报文超过 {MAX_LINE_BYTES} 字符，已截断"))
                except Exception:
                    pass
        if not line.endswith("\n"):
            line += "\r\n"
        payload = line.encode("gb18030", errors="replace")
        with self._send_lock:
            sock.sendall(payload)

    def close(self) -> None:
        self._stop.set()
        sock, self._sock = self._sock, None
        if sock is not None:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                sock.close()
            except OSError:
                pass

    # ---------- internals ----------

    def _receive_loop(self) -> None:
        sock = self._sock
        # errors="replace"：服务器偶发非法字节不应导致整条连接被断开
        decoder = codecs.getincrementaldecoder("gb18030")(errors="replace")
        dropped_once = False
        try:
            while not self._stop.is_set() and sock is not None:
                try:
                    data = sock.recv(8192)
                except socket.timeout:
                    continue
                except OSError as exc:
                    if not self._stop.is_set():
                        self._emit_error(exc)
                    break
                if not data:
                    break
                text = decoder.decode(data)
                lines, self._rx, dropped = split_lines(self._rx, text)
                if dropped and not dropped_once:
                    dropped_once = True
                    self._emit_error(RuntimeError(
                        f"对端发送超长报文（>{MAX_LINE_BYTES} 字节无换行），"
                        "已丢弃，等待重新同步"))
                self._dispatch_lines(lines)
        except Exception as exc:
            if not self._stop.is_set():
                self._emit_error(exc)
        finally:
            self.close()
            if self.on_disconnected:
                try:
                    self.on_disconnected()
                except Exception:
                    pass

    def _dispatch_lines(self, lines: list[str]) -> list[str]:
        """按 swift 节奏回调行：单批最多 74 行，超限延时 10ms 继续读。

        返回未消费的行（正常情况下为空）。回调异常不得杀死接收线程。
        """
        pending = list(lines)
        cap = MAX_LINES_PER_BATCH
        while pending:
            batch, pending = pending[:cap], pending[cap:]
            for line in batch:
                try:
                    if self.on_line:
                        self.on_line(line)
                except Exception as exc:
                    self._emit_error(exc)
            if pending:
                time.sleep(READ_AGAIN_DELAY)
                cap = max(cap, round(1.2 * len(batch)))
        return pending

    def _emit_error(self, exc: Exception) -> None:
        if self.on_error:
            try:
                self.on_error(exc)
            except Exception:
                pass
