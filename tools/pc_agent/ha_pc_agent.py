#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ha_pc_agent.py —— 给 T5AI 家庭面板用的 Windows 控制小服务

设计要点（重要）：
  DDC/CI 是 I2C over 显示线，显示器进入 DPMS 关闭或响应慢时，一次读取可能阻塞
  数秒甚至挂死。所以 HTTP 请求线程**绝不直接调用 DDC**：
    - /status      → 只返回后台线程维护的缓存（微秒级响应）
    - /cmd?c=...   → 写入命令队列，由后台线程执行（关机/锁屏等纯 OS 操作直接执行）
  这样面板每 5 秒轮询永远不会超时，状态不会乱跳。

接口：
  GET /status                      -> {"ok":true,"brightness":..,"input":..,"screen":[w,h],"stale":bool}
  GET /cmd?c=monoff                -> 关闭显示器（DPMS）
  GET /cmd?c=monon                 -> 打开显示器
  GET /cmd?c=shutdown&v=5          -> 关机（v=延迟秒数）
  GET /cmd?c=abort                 -> 取消关机
  GET /cmd?c=sleep                 -> 电脑睡眠（S3）
  GET /cmd?c=lock                  -> 锁定 Windows
  GET /cmd?c=bright&v=0-100        -> 显示器亮度（DDC VCP 0x10）
  GET /cmd?c=input&v=17            -> 切换输入源（DDC VCP 0x60）

用法：
  python ha_pc_agent.py            # 监听 0.0.0.0:8124
  python ha_pc_agent.py 9000
"""

import ctypes
import json
import os
import queue
import socket
import subprocess
import sys
import threading
import time
from ctypes import wintypes
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

ACCESS_LOG = os.path.join(os.path.dirname(os.path.abspath(__file__)), "access.log")

# ----------------------------------------------------------------------------
# Win32 / dxva2
# ----------------------------------------------------------------------------
user32 = ctypes.windll.user32
dxva2 = ctypes.windll.dxva2

HWND_BROADCAST = 0xFFFF
WM_SYSCOMMAND = 0x0112
SC_MONITORPOWER = 0xF170

VCP_BRIGHTNESS = 0x10
VCP_INPUT = 0x60


class RECT(ctypes.Structure):
    _fields_ = [("left", ctypes.c_long), ("top", ctypes.c_long),
                ("right", ctypes.c_long), ("bottom", ctypes.c_long)]


class MONITORINFOEXW(ctypes.Structure):
    _fields_ = [("cbSize", wintypes.DWORD),
                ("rcMonitor", RECT),
                ("rcWork", RECT),
                ("dwFlags", wintypes.DWORD),
                ("szDevice", wintypes.WCHAR * 32)]


class PHYSICAL_MONITOR(ctypes.Structure):
    _fields_ = [("hPhysicalMonitor", wintypes.HANDLE),
                ("szPhysicalMonitorDescription", wintypes.WCHAR * 128)]


MONITORENUMPROC = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HMONITOR,
                                     wintypes.HDC, ctypes.POINTER(RECT),
                                     wintypes.LPARAM)

user32.EnumDisplayMonitors.argtypes = [wintypes.HDC, ctypes.POINTER(RECT),
                                       MONITORENUMPROC, wintypes.LPARAM]
dxva2.GetNumberOfPhysicalMonitorsFromHMONITOR.argtypes = [wintypes.HMONITOR,
                                                          ctypes.POINTER(wintypes.DWORD)]
dxva2.GetPhysicalMonitorsFromHMONITOR.argtypes = [wintypes.HMONITOR, wintypes.DWORD,
                                                  ctypes.POINTER(PHYSICAL_MONITOR)]
dxva2.GetVCPFeatureAndVCPFeatureReply.argtypes = [wintypes.HANDLE, ctypes.c_ubyte,
                                                  ctypes.POINTER(wintypes.DWORD),
                                                  ctypes.POINTER(wintypes.DWORD),
                                                  ctypes.POINTER(wintypes.DWORD)]
dxva2.SetVCPFeature.argtypes = [wintypes.HANDLE, ctypes.c_ubyte, wintypes.DWORD]
dxva2.DestroyPhysicalMonitor.argtypes = [wintypes.HANDLE]

_ddc_lock = threading.Lock()


def _first_monitor():
    found = []

    def _cb(hmon, hdc, lprc, data):
        n = wintypes.DWORD(0)
        if dxva2.GetNumberOfPhysicalMonitorsFromHMONITOR(hmon, ctypes.byref(n)) and n.value > 0:
            arr = (PHYSICAL_MONITOR * n.value)()
            if dxva2.GetPhysicalMonitorsFromHMONITOR(hmon, n.value, arr):
                for i in range(n.value):
                    found.append(arr[i])
                return False
        return True

    user32.EnumDisplayMonitors(None, None, MONITORENUMPROC(_cb), 0)
    return found[0] if found else None


def ddc_read(code):
    """读一个 VCP 值；失败返回 None。调用者需持有 _ddc_lock。"""
    mon = _first_monitor()
    if mon is None:
        return None
    try:
        t = wintypes.DWORD(0)
        cur = wintypes.DWORD(0)
        mx = wintypes.DWORD(0)
        ok = dxva2.GetVCPFeatureAndVCPFeatureReply(
            mon.hPhysicalMonitor, code, ctypes.byref(t), ctypes.byref(cur), ctypes.byref(mx))
        return cur.value if ok else None
    finally:
        dxva2.DestroyPhysicalMonitor(mon.hPhysicalMonitor)


def ddc_write(code, value):
    mon = _first_monitor()
    if mon is None:
        return False
    try:
        return bool(dxva2.SetVCPFeature(mon.hPhysicalMonitor, code, int(value)))
    finally:
        dxva2.DestroyPhysicalMonitor(mon.hPhysicalMonitor)


def monitor_power(state):
    """state: 2=关, -1=开"""
    user32.SendMessageW(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER, state)


def screen_size():
    return user32.GetSystemMetrics(0), user32.GetSystemMetrics(1)


# ----------------------------------------------------------------------------
# 状态缓存 + 后台工作线程
# ----------------------------------------------------------------------------
_cache = {
    "brightness": None,
    "input": None,
    "screen": list(screen_size()),
    "updated": 0.0,
    "ok": False,
}
_cache_lock = threading.Lock()
_cmd_q = queue.Queue()


def _ddc_guard(fn, *a):
    """DDC 调用加锁，避免多线程同时操作同一显示器"""
    if not _ddc_lock.acquire(timeout=3):
        return None
    try:
        return fn(*a)
    except Exception as e:                                          # noqa: BLE001
        _log("DDC error: %s" % e)
        return None
    finally:
        _ddc_lock.release()


def _refresh_cache():
    br = _ddc_guard(ddc_read, VCP_BRIGHTNESS)
    inp = _ddc_guard(ddc_read, VCP_INPUT)
    with _cache_lock:
        if br is not None:
            _cache["brightness"] = br
        if inp is not None:
            _cache["input"] = inp
        _cache["screen"] = list(screen_size())
        _cache["updated"] = time.time()
        _cache["ok"] = True


def _do_cmd(c):
    v = c.get("v")
    if c["c"] == "bright" and v is not None:
        ok = _ddc_guard(ddc_write, VCP_BRIGHTNESS, int(v))
        if ok:
            with _cache_lock:
                _cache["brightness"] = int(v)
        return {"ok": bool(ok), "brightness": int(v)}
    if c["c"] == "input" and v is not None:
        ok = _ddc_guard(ddc_write, VCP_INPUT, int(v))
        if ok:
            with _cache_lock:
                _cache["input"] = int(v)
        return {"ok": bool(ok), "input": int(v)}
    return None


def _worker():
    """后台线程：执行 DDC 命令 + 每 8 秒刷新一次缓存"""
    last_refresh = 0.0
    while True:
        try:
            c = _cmd_q.get(timeout=1.0)
            res = _do_cmd(c)
            if res is not None:
                _log("cmd %s -> %s" % (c, res))
        except queue.Empty:
            pass
        except Exception as e:                                      # noqa: BLE001
            _log("worker cmd error: %s" % e)

        if time.time() - last_refresh > 8:
            last_refresh = time.time()
            _refresh_cache()


ANNOUNCE_PORT = 8125


def _local_ip():
    """拿到本机在局域网里的 IP（不会真的发包）"""
    try:
        sk = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sk.connect(("8.8.8.8", 80))
        ip = sk.getsockname()[0]
        sk.close()
        return ip
    except Exception:                                          # noqa: BLE001
        return None


def _lan_ip():
    """找到本机在 192.168/10./172.16-31 网段的地址（跳过 VPN/虚拟网卡）"""
    candidates = []
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            candidates.append(info[4][0])
    except Exception:                                          # noqa: BLE001
        pass
    # 兜底：用默认路由探测
    try:
        sk = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sk.connect(("8.8.8.8", 80))
        candidates.append(sk.getsockname()[0])
        sk.close()
    except Exception:                                          # noqa: BLE001
        pass

    def score(ip):
        if ip.startswith("192.168."):
            return 0
        if ip.startswith("10."):
            return 1
        if ip.startswith("172."):
            return 2
        return 9

    candidates = [c for c in candidates if not c.startswith("127.") and not c.startswith("169.254.")]
    if not candidates:
        return None
    candidates.sort(key=score)
    return candidates[0]


def _announcer(port):
    """每 3 秒在局域网网卡上广播：HAPC|<ip>|<port>

    注意：必须绑定到局域网网卡再发，否则 Windows 会从 VPN 网卡（如 Radmin 26.x）
    把广播发出去，面板永远收不到。
    """
    last_ip = None
    while True:
        ip = _lan_ip()
        if ip:
            if ip != last_ip:
                _log("announce ip=%s port=%d" % (ip, port))
                last_ip = ip
            msg = ("HAPC|%s|%d" % (ip, port)).encode("ascii")
            prefix = ip.rsplit(".", 1)[0]
            dsts = [prefix + ".255", "255.255.255.255"]
            try:
                sk = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                sk.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
                sk.bind((ip, 0))            # 关键：从局域网网卡发
                for dst in dsts:
                    try:
                        sk.sendto(msg, (dst, ANNOUNCE_PORT))
                    except Exception:                      # noqa: BLE001
                        pass
                sk.close()
            except Exception as e:                         # noqa: BLE001
                _log("announce send error: %s" % e)
        time.sleep(3)


def _log(msg):
    line = "[%s] %s\n" % (time.strftime("%H:%M:%S"), msg)
    try:
        if sys.stderr is not None:
            sys.stderr.write(line)
    except Exception:                                               # noqa: BLE001
        pass
    try:
        with open(ACCESS_LOG, "a", encoding="utf-8") as f:
            f.write(line)
    except Exception:                                               # noqa: BLE001
        pass


# ----------------------------------------------------------------------------
# 立即执行的 OS 命令
# ----------------------------------------------------------------------------
def cmd_shutdown(delay=5):
    subprocess.run(["shutdown", "/s", "/t", str(delay), "/c", "HA Panel: shutdown"],
                   capture_output=True, creationflags=0x08000000)
    return {"ok": True, "action": "shutdown", "delay": delay}


def cmd_abort():
    subprocess.run(["shutdown", "/a"], capture_output=True, creationflags=0x08000000)
    return {"ok": True, "action": "abort"}


def cmd_sleep():
    subprocess.run(["rundll32.exe", "powrprof.dll,SetSuspendState", "0,1,0"],
                   capture_output=True, creationflags=0x08000000)
    return {"ok": True, "action": "sleep"}


def cmd_lock():
    user32.LockWorkStation()
    return {"ok": True, "action": "lock"}


# ----------------------------------------------------------------------------
# HTTP
# ----------------------------------------------------------------------------
class Handler(BaseHTTPRequestHandler):
    server_version = "HAPanelAgent/2.0"

    def _send(self, obj, code=200):
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        u = urlparse(self.path)
        q = parse_qs(u.query)
        c = (q.get("c", [""])[0] or "").lower()
        v = q.get("v", [None])[0]

        try:
            if u.path == "/status":
                with _cache_lock:
                    stale = (time.time() - _cache["updated"]) > 30
                    self._send({
                        "ok": True,
                        "brightness": _cache["brightness"],
                        "input": _cache["input"],
                        "screen": _cache["screen"],
                        "stale": stale,
                        "host": socket.gethostname(),
                    })
                return

            if c == "monoff":
                monitor_power(2)
                self._send({"ok": True, "action": "monitor_off"})
            elif c == "monon":
                monitor_power(-1)
                self._send({"ok": True, "action": "monitor_on"})
            elif c == "shutdown":
                self._send(cmd_shutdown(int(v) if v else 5))
            elif c == "abort":
                self._send(cmd_abort())
            elif c == "sleep":
                self._send(cmd_sleep())
            elif c == "lock":
                self._send(cmd_lock())
            elif c in ("bright", "input"):
                if v is None:
                    self._send({"ok": False, "error": "missing v"}, 400)
                    return
                if not _cmd_q.empty():
                    pass
                _cmd_q.put({"c": c, "v": int(v)})
                self._send({"ok": True, "queued": c, "v": int(v)})
            else:
                self._send({"ok": False, "error": "unknown command '%s'" % c}, 400)
        except Exception as e:                                      # noqa: BLE001
            self._send({"ok": False, "error": "%s: %s" % (type(e).__name__, e)}, 500)

    do_POST = do_GET

    def log_message(self, fmt, *args):
        # 只记命令类请求，/status 每 5 秒一次太吵
        if "/status" not in self.path:
            _log("%s %s" % (self.client_address[0] if self.client_address else "-", fmt % args))


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8124

    t = threading.Thread(target=_worker, daemon=True)
    t.start()

    ta = threading.Thread(target=_announcer, args=(port,), daemon=True)
    ta.start()
    time.sleep(0.3)

    srv = ThreadingHTTPServer(("0.0.0.0", port), Handler)
    srv.daemon_threads = True
    _log("HA Panel PC agent v2 listening on 0.0.0.0:%d" % port)

    with _cache_lock:
        _log("initial cache: bright=%s input=%s" % (_cache["brightness"], _cache["input"]))
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        _log("bye")


if __name__ == "__main__":
    main()