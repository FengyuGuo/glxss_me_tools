# glxss_mirror — 把 G25 眼镜当软件第二屏

把 X11 桌面（整屏 / 指定区域 / 指定窗口）实时抓取、缩放到 640×400、通过 USB 推送到眼镜。
拖动被跟踪的窗口时，眼镜画面会跟着移动（0.25 s 内更新）。

## 1. 为什么是“软件第二屏”

Linux 上的“真扩展显示器”需要内核级虚拟输出驱动（`evdi`，或 Xorg `dummy` + 独立 seat），
要 root、DKMS 编译，通常还要重启 X。眼镜只有一个 USB 设备，没有 DRM/KMS 输出，
**不会出现在系统显示设置里变成一块真正的显示器**。

本工具做的是软件镜像：读取 X11 画面 → 缩放到面板 → 送屏。
效果上等价于「把窗口拖过去就能在眼镜里看到」，但系统层面仍然只有原来那几块屏。

## 2. 依赖

| 用途 | 依赖 |
|---|---|
| 编译 | g++（C++17）、CMake ≥ 3.10、pkg-config |
| 库 | `libusb-1.0`、`libX11`、`libXext`、`libXcomposite` |
| 运行环境 | X11 会话（`DISPLAY` 可用），不支持纯 Wayland |

Debian / Ubuntu：

```sh
sudo apt install build-essential cmake pkg-config libusb-1.0-0-dev \
                 libx11-dev libxext-dev libxcomposite-dev
```

## 3. 编译

```sh
cd virtual-display
mkdir -p build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make
```

产物：`virtual-display/build/glxss_mirror`。

> CMake 3.10 环境：不能用 `cmake -S . -B build`，也不能用 `target_link_directories`。

## 4. 运行前置条件

与 `cpp/` 相同：

1. 眼镜已用固件引导到 `2e09:0030`（`./cpp/build/glxss_lcd boot`）；
2. `/dev/bus/usb/...` 节点对 `plugdev` 可写（安装 `tools/99-glxss.rules`）；
3. 屏幕接口 3 未被其他进程占用（同一时刻只能一个客户端）。

## 5. 用法

```
glxss_mirror [--fps N] [--seconds N] [--region x,y,w,h] [--window SUBSTR] [--list-windows]
```

| 参数 | 默认 | 说明 |
|---|---|---|
| `--fps N` | 20 | 目标帧率，允许 1..60（USB 2.0 下实际约 43 封顶） |
| `--seconds N` | 0 | 运行时长，0 表示直到 Ctrl+C |
| `--region x,y,w,h` | 整屏 | 抓固定区域，1:1 缩放到面板（不是裁切，会等比缩放） |
| `--window SUBSTR` | 无 | 跟踪标题包含该子串的顶层窗口 |
| `--list-windows` | — | 列出所有可抓窗口（尺寸 + 位置 + 标题）后退出 |

### 示例

```sh
# 整屏镜像，20 FPS，直到 Ctrl+C
./build/glxss_mirror

# 后台跑 30 秒整屏
./build/glxss_mirror --fps 15 --seconds 30

# 跟踪标题含 "glxss-client" 的窗口
./build/glxss_mirror --window glxss-client --fps 25

# 抓屏幕右上角一块 640×400 区域
./build/glxss_mirror --region 3840,0,640,400 --fps 30

# 看看有哪些窗口可以抓
./build/glxss_mirror --list-windows
```

## 6. 行为说明

- **整屏 / 区域模式**：用 XShm 抓 root 窗口，界面把矩形裁到屏幕范围内。
- **窗口模式**：用 `XCompositeNameWindowPixmap` 抓窗口自己的离屏缓冲。
  - **被其他窗口遮挡时仍然显示自己的内容**（不再显示遮挡物）；
  - **窗口最小化**时，X11 会 `XUnmapWindow`，应用停止绘制，没有新内容可抓：
    此时保留最后一帧，并每 0.5 s 重发一次，眼镜上**定格**而不是跳回桌面；
  - 窗口关闭或标题改名导致匹配不到：继续定格 10 秒，之后退回整屏镜像；
  - 窗口恢复可见后立即恢复实时。
- 缩放保持宽高比并居中黑边（letterbox），不裁切。
- 进程退出后固件会清屏，画面不会保留。

## 7. 实测（4480×1440 双屏，USB 2.0 HS）

| 场景 | 帧率 | 单帧发送 |
|---|---|---|
| 整屏 4480×1440 | 15 FPS | 22.3 ms |
| 窗口 2493×1413 | 25 FPS | 23.0 ms |
| 窗口 2493×1413 | 20 FPS | 23.1 ms |

发送耗时约 23 ms/帧，接近 USB 2.0 HS 的 44 MB/s 上限，因此帧率主要受链路限制。

## 8. 限制与替代方案

| 需求 | 方案 |
|---|---|
| 窗口最小化后仍要实时 | 用 `../cpp/build/glxss_lcd play <video>` 直接解码播放，与窗口状态无关 |
| 真正的扩展桌面（显示设置里多一块屏） | 需要 `evdi` 内核模块 + Xorg 配置（root、DKMS、重启 X），本工具不涉及 |
| 窗口在另一个工作区 | 该窗口会被 unmap，效果等同最小化（定格） |
| 需要 1:1 像素显示 | 用 `--region` 抓 640×400 区域 |

## 9. 故障排查

| 现象 | 处理 |
|---|---|
| `cannot open X display` | 检查 `DISPLAY`，确认在 X11 会话内运行 |
| `G25 not found, boot the firmware first` | 先跑 `../cpp/build/glxss_lcd boot` |
| `cannot claim interface 3` | 关掉其他占用屏幕的进程（控制台 / `glxss_lcd` / 另一个 mirror） |
| 画面不跟随窗口 | `--window` 子串没匹配到；用 `--list-windows` 确认标题 |
| 画面卡住不动 | 窗口被最小化或跨工作区；日志会打印 `window hidden` |
| 帧率上不去 | 目标 FPS 超过链路能力（约 43）或抓取分辨率过大 |
