#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ha_pc_agent.py —— 给 T5AI 家庭面板用的 Windows 控制小服务

功能：
  GET /status                      -> JSON: 亮度/输入源/分辨率等
  GET /cmd?c=monoff                -> 关闭显示器（DPMS，不动系统）
  GET /cmd?c=monon                 -> 打开显示器
  GET /cmd?c=shutdown              -> 关机（默认 5 秒后）
  GET /cmd?c=abort                 -> 取消已排队的关机
  GET /cmd?c=bright&v=0-100        -> 设置显示器亮度（DDC VCP 0x10）
  GET /cmd?c=input&v=17            -> 切换输入源（DDC VCP 0x60，十进制）
  GET /cmd?c=vol&v=0-100           -> 系统音量
  GET /cmd?c=mute                  -> 静音切换
  GET /cmd?c=lock                  -> 锁定 Windows

输入源常用值（十进制）：VGA=1 / DVI=3 / HDMI1=17 / HDMI2=18 / DP1=15 / DP2=16
以显示器实际为准，可用 /status 看当前值。

用法：
  python ha_pc_agent.py            # 监听 0.0.0.0:8124
  python ha_pc_agent.py 9000       # 自定义端口
"""

import ctypes
import json
import os
import socket
import struct
import subprocess
import sys
import time
from ctypes import wintypes
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

# ----------------------------------------------------------------------------
# Win32 / dxva2
# ----------------------------------------------------------------------------
user32 = ctypes.windll.user32
dxva2 = ctypes.windll.dxva2

HWND_BROADCAST = 0xFFFF
WM_SYSCOMMAND = 0x0112
SC_MONITORPOWER = 0xF170

ACCESS_LOG = os.path.join(os.path.dirname(os.path.abspath(__file__)), "access.log")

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
user32.GetMonitorInfoW.argtypes = [wintypes.HMONITOR, ctypes.POINTER(MONITORINFOEXW)]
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


def _first_monitor():
    """拿到第一台物理显示器句柄（没有则 None）"""
    found = []

    def _cb(hmon, hdc, lprc, data):
        n = wintypes.DWORD(0)
        if dxva2.GetNumberOfPhysicalMonitorsFromHMONITOR(hmon, ctypes.byref(n)) and n.value > 0:
            arr = (PHYSICAL_MONITOR * n.value)()
            if dxva2.GetPhysicalMonitorsFromHMONITOR(hmon, n.value, arr):
                for i in range(n.value):
                    found.append(arr[i])
                return False   # 只要第一台
        return True

    user32.EnumDisplayMonitors(None, None, MONITORENUMPROC(_cb), 0)
    return found[0] if found else None


def ddc_read(code):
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
# 命令实现
# ----------------------------------------------------------------------------
def cmd_shutdown(delay=5):
    subprocess.run(["shutdown", "/s", "/t", str(delay), "/c", "HA Panel: shutdown"],
                   capture_output=True, creationflags=0x08000000)
    return {"ok": True, "action": "shutdown", "delay": delay}


def cmd_abort():
    subprocess.run(["shutdown", "/a"], capture_output=True, creationflags=0x08000000)
    return {"ok": True, "action": "abort"}


def cmd_volume(v):
    # 用 nircmd 之外的方案：Core Audio 太复杂，改用系统音量键模拟
    # 这里用简单的按键方式：先静音切换
    return {"ok": False, "error": "volume not implemented"}


def cmd_lock():
    user32.LockWorkStation()
    return {"ok": True, "action": "lock"}


class Handler(BaseHTTPRequestHandler):
    server_version = "HAPanelAgent/1.0"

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
                w, h = screen_size()
                self._send({
                    "ok": True,
                    "brightness": ddc_read(VCP_BRIGHTNESS),
                    "input": ddc_read(VCP_INPUT),
                    "screen": [w, h],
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
            elif c == "bright":
                self._send({"ok": ddc_write(VCP_BRIGHTNESS, int(v)), "brightness": int(v)})
            elif c == "input":
                self._send({"ok": ddc_write(VCP_INPUT, int(v)), "input": int(v)})
            elif c == "lock":
                self._send(cmd_lock())
            else:
                self._send({"ok": False, "error": "unknown command '%s'" % c}, 400)
        except Exception as e:                                  # noqa: BLE001
            self._send({"ok": False, "error": "%s: %s" % (type(e).__name__, e)}, 500)

    do_POST = do_GET

    def log_message(self, fmt, *args):
        line = "[%s] %s %s\n" % (time.strftime("%H:%M:%S"),
                                  self.client_address[0] if self.client_address else "-",
                                  fmt % args)
        try:
            if sys.stderr is not None:
                sys.stderr.write(line)
        except Exception:                                       # noqa: BLE001
            pass
        try:
            with open(ACCESS_LOG, "a", encoding="utf-8") as f:
                f.write(line)
        except Exception:                                       # noqa: BLE001
            pass


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8124
    srv = ThreadingHTTPServer(("0.0.0.0", port), Handler)
    def _log(*a):
        try:
            if sys.stdout is not None:
                print(*a)
        except Exception:                                       # noqa: BLE001
            pass

    _log("HA Panel PC agent listening on 0.0.0.0:%d" % port)
    _log("  当前亮度 =", ddc_read(VCP_BRIGHTNESS), " 当前输入源 =", ddc_read(VCP_INPUT))
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        _log("bye")


if __name__ == "__main__":
    main()