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
ole32 = ctypes.windll.ole32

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
# 音频输出设备控制（MMDevice API + IPolicyConfig）
# ----------------------------------------------------------------------------
class _GUID(ctypes.Structure):
    _fields_ = [("Data1", ctypes.c_ulong), ("Data2", ctypes.c_ushort),
                ("Data3", ctypes.c_ushort), ("Data4", ctypes.c_ubyte * 8)]


class _PROPERTYKEY(ctypes.Structure):
    _fields_ = [("fmtid", _GUID), ("pid", wintypes.DWORD)]


class _PROPVARIANT(ctypes.Structure):
    _fields_ = [("vt", ctypes.c_ushort), ("w1", ctypes.c_ushort), ("w2", ctypes.c_ushort),
                ("w3", ctypes.c_ushort), ("p", ctypes.c_void_p), ("p2", ctypes.c_void_p)]


def _guid(s):
    g = _GUID()
    ole32.CLSIDFromString(ctypes.c_wchar_p(s), ctypes.byref(g))
    return g


def _vtbl(ptr, idx, restype, *argtypes):
    t = ctypes.cast(ptr, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p))).contents
    return ctypes.WINFUNCTYPE(restype, ctypes.c_void_p, *argtypes)(t[idx])


class AudioCtl:
    """列举 / 读取 / 切换 Windows 音频输出设备"""
    CLSID_MMDE = "{BCDE0395-E52F-467C-8E3D-C4579291692E}"
    IID_MMDE = "{A95664D2-9614-4F35-A746-DE8DB63617E6}"
    CLSID_PC = "{870AF99C-171D-4F9E-AF0D-E63DF40C2BC9}"
    IID_PC = "{F8679F50-850A-41CF-9C72-430F290290C8}"
    PKEY_NAME = "{A45C254E-DF1C-4EFD-8020-67D146A850E0}"

    def __init__(self):
        self.ole32 = ctypes.windll.ole32
        # 每个线程都需要初始化 COM
        self.ole32.CoInitializeEx(None, 0x2)

    def _enumerator(self):
        en = ctypes.c_void_p()
        hr = self.ole32.CoCreateInstance(ctypes.byref(_guid(self.CLSID_MMDE)), None, 1,
                                         ctypes.byref(_guid(self.IID_MMDE)), ctypes.byref(en))
        return en if hr == 0 else None

    def _devices(self):
        en = self._enumerator()
        if not en:
            return [], None
        coll = ctypes.c_void_p()
        _vtbl(en, 3, ctypes.c_long, ctypes.c_int, wintypes.DWORD,
              ctypes.POINTER(ctypes.c_void_p))(en, 0, 1, ctypes.byref(coll))
        n = wintypes.UINT(0)
        _vtbl(coll, 3, ctypes.c_long, ctypes.POINTER(wintypes.UINT))(coll, ctypes.byref(n))

        def dev_id(dev):
            sp = ctypes.c_wchar_p()
            _vtbl(dev, 5, ctypes.c_long, ctypes.POINTER(ctypes.c_wchar_p))(dev, ctypes.byref(sp))
            return sp.value

        def dev_name(dev):
            store = ctypes.c_void_p()
            hr = _vtbl(dev, 4, ctypes.c_long, wintypes.DWORD,
                       ctypes.POINTER(ctypes.c_void_p))(dev, 0, ctypes.byref(store))
            if hr:
                return None
            pv = _PROPVARIANT()
            pk = _PROPERTYKEY(_guid(self.PKEY_NAME), 14)
            _vtbl(store, 5, ctypes.c_long, ctypes.POINTER(_PROPERTYKEY),
                  ctypes.POINTER(_PROPVARIANT))(store, ctypes.byref(pk), ctypes.byref(pv))
            _vtbl(store, 2, ctypes.c_long)(store)
            if pv.vt == 31 and pv.p:
                return ctypes.cast(pv.p, ctypes.c_wchar_p).value
            return None

        default = ctypes.c_void_p()
        _vtbl(en, 4, ctypes.c_long, ctypes.c_int, ctypes.c_int,
              ctypes.POINTER(ctypes.c_void_p))(en, 0, 0, ctypes.byref(default))
        did = dev_id(default) if default.value else None

        out = []
        for i in range(n.value):
            d = ctypes.c_void_p()
            _vtbl(coll, 4, ctypes.c_long, wintypes.UINT,
                  ctypes.POINTER(ctypes.c_void_p))(coll, i, ctypes.byref(d))
            out.append({"id": dev_id(d), "name": dev_name(d)})
        return out, did

    def list(self):
        devs, did = self._devices()
        res = []
        for i, d in enumerate(devs):
            res.append({"index": i, "id": d["id"], "name": d["name"],
                        "default": d["id"] == did})
        return res

    def set_default(self, index):
        devs, _ = self._devices()
        if index < 0 or index >= len(devs):
            return False, None
        dev_id = devs[index]["id"]
        pc = ctypes.c_void_p()
        hr = self.ole32.CoCreateInstance(ctypes.byref(_guid(self.CLSID_PC)), None, 1,
                                         ctypes.byref(_guid(self.IID_PC)), ctypes.byref(pc))
        if hr != 0:
            return False, None
        ok = True
        for role in (0, 1, 2):          # Console / Multimedia / Communications
            if _vtbl(pc, 13, ctypes.c_long, ctypes.c_wchar_p, ctypes.c_int)(pc, dev_id, role) != 0:
                ok = False
        return ok, devs[index]["name"]


def short_name(name, limit=26):
    """面板字体只有 ASCII：去掉非 ASCII 字符，保留可读部分"""
    if not name:
        return "Unknown"
    keep = "".join(ch for ch in name if 32 <= ord(ch) < 127)
    keep = " ".join(keep.split())
    if not keep:
        keep = "Device"
    if len(keep) > limit:
        cut = keep[:limit]
        sp = cut.rfind(" ")
        keep = (cut[:sp] if sp > limit // 2 else cut).rstrip(" (")
    return keep


# ----------------------------------------------------------------------------
# 状态缓存 + 后台工作线程
# ----------------------------------------------------------------------------
_cache = {
    "audio": None,
    "audio_list": [],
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


_audio = None


def _audio_ctl():
    global _audio
    if _audio is None:
        try:
            _audio = AudioCtl()
        except Exception as e:                                      # noqa: BLE001
            _log("audio init failed: %s" % e)
            return None
    return _audio


def _refresh_audio():
    ctl = _audio_ctl()
    if ctl is None:
        return
    try:
        devs = ctl.list()
    except Exception as e:                                          # noqa: BLE001
        _log("audio list failed: %s" % e)
        return
    cur = None
    for d in devs:
        if d["default"]:
            cur = short_name(d["name"])
    with _cache_lock:
        _cache["audio_list"] = devs
        if cur:
            _cache["audio"] = cur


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
    _refresh_audio()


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
                        "audio": _cache["audio"],
                        "screen": _cache["screen"],
                        "stale": stale,
                        "host": socket.gethostname(),
                    })
                return

            if u.path == "/audio":
                with _cache_lock:
                    devs = list(_cache["audio_list"])
                    cur = _cache["audio"]
                lines = []
                for d in devs:
                    lines.append("AU|%d|%d|%s" % (d["index"], 1 if d["default"] else 0,
                                                  short_name(d["name"])))
                lines.append("AU|END")
                body = ("\n".join(lines) + "\n").encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "text/plain; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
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
            elif c == "audio":
                if v is None:
                    self._send({"ok": False, "error": "missing v"}, 400)
                    return
                try:
                    ctl = AudioCtl()          # 必须在本线程初始化 COM
                    ok, name = ctl.set_default(int(v))
                except Exception as e:                          # noqa: BLE001
                    _log("audio switch failed: %s" % e)
                    ok, name = False, None
                _refresh_audio()
                self._send({"ok": bool(ok), "index": int(v),
                            "name": short_name(name) if name else None})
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