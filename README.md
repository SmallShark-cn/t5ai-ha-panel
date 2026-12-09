# HA Panel · 涂鸦 T5AI-Board 家庭控制面板

用一块 **涂鸦 T5AI-Board（3.5" ILI9488 480×320 RGB + GT1151 触摸）** 做的墙面式 Home Assistant 控制面板。
纯 C + LVGL v9，走 HA 的 **REST API**（不用 MQTT，因为 MQTT 无法枚举设备清单）。

---

## 功能

### Home 页（灯 / 插座 / 场景 / PC / 显示器 全在一页）
- HA 里的 `light.*` / `switch.*` / `scene.*` 全部拉成卡片，网格排列
- **点卡片 = 开/关**（缩放回弹动画）；**长按 = 进详情**（亮度、色温 2700–6500K、RGB 预设）
- 卡片左侧竖条 + 底色表达状态；离线设备默认隐藏
- 3 秒轮询 HA，状态实时同步；本地乐观锁 4 秒，不会被轮询值打回去
- **PC 卡**：点 = 黄色 5 秒倒计时关机，再点取消；PC 离线时点 = WoL 唤醒
- **Monitor 卡**：点 = 显示器开/关；长按 = 亮度滑条（DDC）+ DP1/HDMI1 输入源切换

### EDIT 排版模式
- 顶部 `EDIT` 按钮进入编辑模式，所有卡片切换为 2 列网格
- **按住任意卡片拖动**，松手自动吸附并对其它卡片让位
- 顺序存 KV（`ord1`），重启保持
- 编辑模式下点击/长按不会触发开关，避免误触

### 详情页
- PC：`SHUTDOWN (5s)` / `SLEEP PC` / `LOCK PC` / `WAKE (WoL)` / `AUDIO OUT`

### 音频输出控制
- PC 详情页实时显示当前默认输出设备
- 点 `AUDIO OUT` 打开设备列表，当前设备绿色高亮，**点任意一行立即切换**
- 面板端先切 UI 再发命令（本地覆盖 6 秒，互斥高亮），网络延迟不体现在视觉上
- Monitor：亮度滑条 0–100、`MON ON/OFF`、输入源（当前源高亮）
- 设备：电源、亮度、色温、颜色预设

### Setup 页
- 立即息屏 / 自动息屏开关 / 息屏延时（15s–5min）
- 板载 LED 开关
- 逐设备显示开关（存 KV，重启保持）

### 其他
- **睡眠**：关背光 + 停刷屏 + 触摸轮询降频；单击唤醒后强制整屏重绘
- **PC 地址自动发现**：PC 端每 3 秒从局域网网卡广播 `HAPC|<ip>|<port>`，
  面板监听 UDP 8125 自动跟随，**DHCP 换 IP 也不需要改固件**
- 顶部**时钟**（从 HA 模板一次请求取回，零额外 HTTP）
- 背景图（320×480 RGB565，编译进固件）

### 其他
- **睡眠**：关背光 + 停刷屏 + 触摸轮询降频；单击屏幕唤醒（唤醒后强制整屏重绘）
- 顶部**时钟**（时间从 HA 模板一次请求取回，不额外发 HTTP）
- 背景图（320×480 RGB565，编译进固件）

---

## 硬件

| 项 | 说明 |
|---|---|
| 主控 | 涂鸦 T5AI（BK7258，双核 Cortex-M33） |
| 屏幕 | 3.5" ILI9488，480×320，RGB565 并口 |
| 触摸 | GT1151（I2C） |
| Flash | 4 MB（AP 分区 3808 KB，应用占用 ~1.6 MB） |
| 内存 | SRAM 空闲 ~142 KB，PSRAM 空闲 ~7.6 MB |

---

## 软件架构

```
source/embedded/
├── include/
│   ├── app_config.h        # WiFi / HA 地址 / PC agent 地址（不含密钥）
│   ├── app_secrets.h       # ★ HA token（本地生成，已被 .gitignore 忽略）
│   ├── ha_client.h         # HA / PC 客户端接口
│   └── ui.h                # 界面接口
└── src/
    ├── tuya_app_main.c     # 入口：netmgr 连 WiFi → LVGL 起屏 → 轮询线程
    ├── ha_client.c         # 裸 TCP 手写 HTTP/1.1；实体解析；PC 命令队列；WoL
    ├── ui.c                # 全部 LVGL 界面（4 页签 + 详情页）
    ├── bg_image.c          # 背景图（由 assets/background.jpg 转换）
    ├── cjk_16.c / cjk_22.c # 中文子集字库（lv_font_conv 生成）
    └── tuya_app_main.c
tools/pc_agent/             # Windows 端小服务（DDC/CI + 关机 + WoL 配合）
```

### 关键设计

1. **不用 SDK 自带 HTTP 客户端**：`http_client_wrapper.c` 的请求头缓冲只有 `255 + 32×n` 字节，
   装不下 190 字节的 Bearer token（会报 `HTTPInsufficientMemory`）。因此用 `tal_net` 裸 TCP
   自己拼 HTTP/1.1。
2. **一次请求拿全部数据**：用 `POST /api/template` 让 HA 服务端渲染精简实体表
   （`id|name|state|bright|ct|ctmin|ctmax|modes~~`），8 KB 响应缓冲足够；顺带在末尾追加
   时间标记 `#TM#HH:MM|date`，时钟零额外请求。
3. **所有网络操作在后台线程**：LVGL 线程只读写内存 + 入队，绝不发 HTTP。
   命令队列由 200ms 周期轮询线程执行。connect 使用非阻塞 + 1.2s 超时。
4. **详情页单层绝对坐标**：不用 flex、不用可滚动容器（在 T5 上会导致布局死循环）。
5. **刷新率限制 30fps**：SDK 默认 `LV_DEF_REFR_PERIOD=10`（100fps），全屏 300 KB/帧跑不动。
6. **PC 控制全部走后台线程**：UI 只在队列里放命令；connect 用非阻塞 + 1.2 秒超时，
   PC 关机时点按钮也不会卡死界面。
7. **音频端点走 Windows COM**：MMDevice API 枚举 + IPolicyConfig 设默认设备，
   纯 ctypes 实现（不引入 pycaw 等依赖）；注意 COM 是线程相关的，
   切换命令必须在发起请求的线程里重新 `CoInitializeEx`。
8. **DDC/CI 不放在 HTTP 线程里**：显示器的 DDC 读取在 DPMS 关闭时可能阻塞数秒，
   PC agent 用后台线程维护缓存，`/status` 只读缓存（实测 8–9 ms）。

---

## 踩过的坑（重要）

| 现象 | 根因 | 修法 |
|---|---|---|
| 界面卡死（触摸无响应） | 事件回调用了 `LV_EVENT_ALL`，把 `DRAW_*` 也送进回调，回调里又改文本 → 无限重绘 | 滑条只注册 `VALUE_CHANGED / RELEASED / PRESS_LOST` |
| 长按详情页卡死 | 详情页用了 flex + 可滚动容器嵌套 | 改成单层绝对坐标 |
| 详情页打开后整个界面不再刷新 | 收起动画的 `ready_cb` 忘了复位 `s_sheet_anim` | 动画结束必须复位标志 |
| 唤醒后设备名空白 | RGB 屏无显存，停刷屏后画面丢失，LVGL 只重绘“变化过”的区域 | 唤醒时 `lv_obj_invalidate()` 强制整屏重绘 |
| 点关闭后的 PC 按钮时整机卡死 | UI 线程同步发 HTTP，PC 关机后 connect 长时间阻塞 | 命令入队 + 非阻塞 connect |
| 中文显示成方块 | 内置 CJK 字库只有 1000 常用字 | 用 `lv_font_conv` 按实际设备名生成子集字库 |
| 触摸完全无反应 | `CONFIG_ENABLE_LVGL_TP` 未开（只开了硬件 `ENABLE_TP`） | Kconfig 打开 LVGL TP |
| `ar` 报 `could not create temporary file` | TEMP 目录权限/占用 | 清 `.build/lib/*.a` 重试 |
| 长时间息屏后 PC/显示器状态变 OFF | PC 的 IP 被 DHCP 改掉，面板还连旧地址 | 改为 UDP 广播自动发现端点 |
| 状态查询偶发超时/卡顿 | DDC 读写在 HTTP 线程里，显示器休眠时阻塞 | DDC 移到后台线程，`/status` 只读缓存 |
| 局域网收不到广播 | Windows 从 VPN 网卡（Radmin）发出了 255.255.255.255 | 发送前 `bind` 到局域网网卡，并改用子网广播地址 |

---

## 编译与烧录

前置：TuyaOpen SDK + IDE（`tuyaopen.workspaceRoot` 指向 `D:\Tuya\TuyaOpenIDE`），
SDK 的 venv 已初始化。

```powershell
# 1) 编译（必须在 source/embedded 下）
cd D:\Tuya\TuyaOpenIDE\projects\t5ai-homeassistant-panel\source\embedded
D:\Tuya\TuyaOpenIDE\TuyaOpenSDK\.venv\Scripts\python.exe D:\Tuya\TuyaOpenIDE\TuyaOpenSDK\tos.py build

# 2) 烧录（tyutool 放在 D:\ 下会被 ACL 拦，建议复制到用户目录运行）
C:\Users\<你>\tyutool\tyutool_cli.exe write -d t5 `
  -f .\.build\bin\t5ai-homeassistant-panel_QIO_1.0.0.bin -p COM4 --plain

# 3) 看日志（日志口是另一个 COM，波特率 460800）
C:\Users\<你>\tyutool\tyutool_cli.exe monitor -p COM3 -b 460800
```

> 板子有两个 USB-CDC 串口（CH342）：一个烧录、一个日志。波特率 **460800**（不是 115200）。

---

## 配置

### 1. HA token（必须）

```powershell
copy source\embedded\include\app_secrets.h.example source\embedded\include\app_secrets.h
# 编辑 app_secrets.h，填入 APP_HA_TOKEN
```

Token 获取：HA → 左下角用户名 → 安全 → 长期访问令牌 → 创建。

### 2. WiFi / 地址

编辑 `source/embedded/include/app_config.h`：

```c
#define APP_WIFI_SSID   "你的2.4G WiFi"     /* T5 只支持 2.4GHz */
#define APP_WIFI_PASS   "密码"
#define APP_HA_HOST     "192.168.1.100"     /* HA 地址 */
#define APP_HA_PORT     8123
#define APP_PC_HOST     "192.168.1.19"      /* 跑 pc_agent 的电脑 */
#define APP_PC_PORT     8124
#define APP_PC_MAC0..5  ...                  /* 电脑网卡 MAC，WoL 用 */
```

### 3. PC 端服务（控制关机 / 显示器）

`tools/pc_agent/ha_pc_agent.py`：纯 Python 标准库，用 ctypes 调 `dxva2.dll` 做 DDC/CI。

```powershell
# 前台运行（调试）
python tools\pc_agent\ha_pc_agent.py

# 后台自启：把 start_agent.vbs 放进启动文件夹
copy tools\pc_agent\start_agent.vbs "%APPDATA%\Microsoft\Windows\Start Menu\Programs\Startup\"
```

接口：

| 请求 | 作用 |
|---|---|
| `GET /status` | 亮度 / 当前输入源 / 分辨率 |
| `GET /cmd?c=monoff` / `monon` | 显示器 DPMS 关/开 |
| `GET /cmd?c=input&v=15` | 切输入源（DDC VCP 0x60） |
| `GET /cmd?c=bright&v=60` | 设亮度（VCP 0x10） |
| `GET /cmd?c=shutdown&v=5` / `abort` | 关机（N 秒后）/ 取消 |
| `GET /cmd?c=sleep` | 电脑睡眠（S3） |
| `GET /cmd?c=lock` | 锁屏 |
| `GET /audio` | 音频输出设备列表（`AU\|<index>\|<is_default>\|<name>`） |
| `GET /cmd?c=audio&v=N` | 切换默认音频输出设备 |

### 4. WoL 开机（BIOS）

- BIOS：`ErP Ready = Disabled`，`Power On By PCI-E = Enabled`（华硕 A520M-K 实测）
- Windows：关闭快速启动 `powercfg /h off`；网卡勾选“魔术封包唤醒”
- 网卡驱动：`魔术封包唤醒 = 开启`、`关机 网络唤醒 = 开启`

---

## 已知限制

- **不支持 OTA**：`ota` 分区 2940 KB，当前整包 3012 KB 已超；只能 USB 刷
- 中文字库是**按当前设备名生成的子集**，新增中文设备名需要重新生成字库
- 显示器输入源的 VCP 值因厂商而异，`app_config.h` 里的 `MON_INPUT_DP1/HDMI1` 需按实测调整
- 显示器开关状态是**本地假定**（DDC 不提供可靠的开关回读）

## Roadmap

- [ ] AP 热点 + 网页配网（SSID / 密码 / HA 地址 / token 全部走网页，存 KV）
- [ ] 中文字库扩到常用 500 字
- [ ] 分区表调整以支持 OTA

---

## License

MIT
