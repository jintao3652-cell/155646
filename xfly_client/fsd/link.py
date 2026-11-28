"""FSD 底层 TCP 链路：GB18030 编码、CRLF 行分帧、发送锁、断线回调。
"""

from __future__ import annotations

import codecs
import socket
import threading
from typing import Callable, Optional

DEFAULT_PORT = 6809
SERVER_CALLSIGN = "SERVER"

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
                for line in lines:
                    try:
                        if self.on_line:
                            self.on_line(line)
                    except Exception as exc:  # 回调异常不得杀死接收线程
                        self._emit_error(exc)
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

    def _emit_error(self, exc: Exception) -> None:
        if self.on_error:
            try:
                self.on_error(exc)
            except Exception:
                pass
