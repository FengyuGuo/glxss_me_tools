# glxss_lcd — G25 C++ 客户端

用 C++ 直接通过 libusb 访问 LLVision GLXSS Me / G25 智能眼镜的最小客户端。不依赖官方 SDK、
不需要 Qt、不需要 ALSA/桌面音频服务，只链接 `libusb-1.0`。

覆盖功能：RAM 引导、屏幕参数/亮度/开关、整帧投屏、送屏测速、动画、视频播放、
传感器/按键中断端点读数、扬声器放音、1080p 拍照。

## 1. 依赖

| 用途 | 依赖 |
|---|---|
| 编译 | g++（C++17）、CMake ≥ 3.10、pkg-config、`libusb-1.0-dev` |
| 运行 | `libusb-1.0` 运行库 |
| 仅 `play` 子命令 | `ffmpeg` 可执行文件在 `PATH` 中 |

Debian / Ubuntu：

```sh
sudo apt install build-essential cmake pkg-config libusb-1.0-0-dev
# play 子命令需要：
sudo apt install ffmpeg
```

## 2. 编译

```sh
cd cpp
mkdir -p build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make
```

产物：`cpp/build/glxss_lcd`。

> 本机 CMake 是 3.10，因此：
> - 不能使用 `cmake -S . -B build`（3.13+ 语法）；
> - 不能使用 `target_link_directories`（3.13+ 命令），工程里用 `link_directories`。

## 3. 运行前置条件

1. **USB 权限**：设备节点必须是 `plugdev` 组可写，否则报 `permission denied on 2e09:0030 card`。

   ```sh
   sudo install -m 644 ../tools/99-glxss.rules /etc/udev/rules.d/99-glxss.rules
   sudo udevadm control --reload-rules
   sudo udevadm trigger --subsystem-match=usb
   ```

2. **固件**：眼镜上电先处于引导态 `03e7:2150`，必须先把固件下载到 RAM，才会枚举成
   `2e09:0030`。固件只写易失内存，拔电即失效。

3. **接口独占**：屏幕是接口 3，同一时刻只能被一个进程占用（本工具、`glxss_mirror`、
   Python 控制台互斥）。

## 4. 命令

所有命令的第一个参数是子命令。除 `boot` 外都要求设备已处于 `2e09:0030`。

| 命令 | 参数 | 作用 |
|---|---|---|
| `boot` | `[固件路径]` | RAM 引导，默认 `G25_MainFW_1.9.2.decrypted.img`（相对当前目录） |
| `info` | — | 屏幕尺寸/方向/旋转/亮度 + USB 链路速度 |
| `brightness` | `<0..254>` | 设置亮度 |
| `power` | `<0|1>` | 屏幕开关 |
| `image` | `<file.ppm>` | 投一张 PPM(P6) 图片 |
| `bench` | `[帧数=100]` | 连续送同尺寸帧，测单帧耗时与持续 FPS |
| `animate` | `[秒=10] [FPS=30]` | 播放内置测试动画，Ctrl+C 停止 |
| `play` | `<视频> [FPS=30]` | 用 ffmpeg 解码视频并实时送屏 |
| `hid` | — | 打印 HID 报告描述符，并读一次中断端点 `0x83` |
| `tone` | `[秒=2] [Hz=660]` | 扬声器播放正弦音 |
| `capture` | `[out.ppm] [1920x1080\|1280x720\|640x480]` | 拍照，输出 PPM |

### 常用示例

```sh
# 1) 加载固件（建议传绝对路径）
./cpp/build/glxss_lcd boot /home/guo/code/glxss-client/G25_MainFW_1.9.2.decrypted.img

# 2) 看屏幕参数和链路速度
./cpp/build/glxss_lcd info
# firmware 2e09:0030  lcd 640x400 orientation=1 rotation=180 brightness=10  link=high

# 3) 投一张图片（需要 PPM；Pillow 可转换）
python3 -c "from PIL import Image; Image.open('photo.png').save('/tmp/a.ppm')"
./cpp/build/glxss_lcd image /tmp/a.ppm

# 4) 测送屏上限
./cpp/build/glxss_lcd bench 60
# sustained 43.2 FPS, 44.2 MB/s (wall clock)

# 5) 动画 15 秒
./cpp/build/glxss_lcd animate 15 30

# 6) 放视频（无音频）
./cpp/build/glxss_lcd play movie.mp4 30

# 7) 拍照 1080p，转 PNG
./cpp/build/glxss_lcd capture /tmp/shot.ppm 1920x1080
python3 -c "from PIL import Image; Image.open('/tmp/shot.ppm').save('shot.png')"

# 8) 听个 660 Hz 测试音
./cpp/build/glxss_lcd tone 2 660
```

## 5. 协议要点（实现参考）

| 项目 | 值 |
|---|---|
| 引导设备 | `03e7:2150`，`set_configuration` 后向 EP `0x01` 整包写入 `.img` |
| 运行设备 | `2e09:0030`，7 个接口 |
| 屏幕 | 接口 3；控制读 `0xA1` / `req 4`（信息）、`req 1`（亮度）、`req 2`（开关），`wIndex=3` |
| 投屏帧 | 16 字节头 `<IIB7x>(w,h,1)` + `w*h*4` 字节 RGBA；640×400 时 1,024,016 字节 |
| 摄像头 | 接口 1，YV12，EP `0x81`；启停 `0x0D0D`（`wIndex=0x0400`），probe/commit `0x0100`/`0x0200`（`wIndex=1`） |
| 传感器/按键 | 接口 2，中断 EP `0x83`（64B，约 16 ms），28 字节报文与控制 `0x16` 同格式 |
| 扬声器 | 接口 5 alt 1，ISO OUT EP `0x02`，44.1 kHz/16bit/双声道，1 ms 包 44/45 帧 |

## 6. 实测数据（USB 2.0 High Speed，`link=high`）

| 项目 | 结果 |
|---|---|
| 固件上传 | 1,525,136 B / 98 ms（15.5 MB/s） |
| 单帧投屏 | 23.0 ms，44.5 MB/s |
| 连续送屏 | 60 帧平均 23.16 ms → 43.2 FPS（链路饱和） |
| 视频播放 | 150 帧 / 5.0 s @30 FPS，0 丢帧 |
| 1080p 拍照 | 3,110,400 B YV12 |
| 扬声器 | 3 s / 3000 包，0 packet error |

> 23 ms/帧 ≈ 44.5 MB/s，已接近 USB 2.0 HS 批量传输极限，因此送屏上限约 43 FPS。
> 换到 USB 3.x 端口才能更高；面板物理刷新率未测量。

## 7. 故障排查

| 现象 | 原因 / 处理 |
|---|---|
| `permission denied on 2e09:0030 card` | udev 规则未安装，见第 3 节 |
| `G25 2e09:0030 not found, run 'boot' first` | 设备还在引导态，先执行 `boot` |
| `cannot claim interface 3` / 短写 | 另一个进程占用了屏幕接口 |
| `camera control 0x100: Pipe error` | probe 的 `wIndex` 写错，必须是 1 |
| `unexpected UVC probe reply` | probe 结构体错位（`<HBBI` 在偏移 0） |
| `no valid ... frame received` | 首帧可能是旧分辨率，被尺寸过滤掉；重跑或换分辨率 |
| `mixer write ... failed` | 控制请求宽度错误（`0x0200` 不能用 `uint8_t`） |
| 画面在进程退出后消失 | 固件在 USB 会话结束时清屏，属正常行为；保持进程常驻才能常亮 |

## 8. 已知限制

- `image` 只接受 PPM P6，缩放用最近邻（测试级画质），生产可换 libswscale。
- `play` 无音频，也没有 A/V 同步。
- 亮度范围 0..254，出厂默认 10（较暗）。
- 固件只写 RAM，掉电丢失；不支持持久化刷写。
