# DJI Osmo Action 5 Pro 40MP Timelapse / Intervalometer 开发计划

> 项目启动时的 Action 5 延时拍摄计划，保留当时的假设、风险模型和实验顺序。当前要求见[设备操作纪律](../../device/safety.md)，实装结构见[开发指南](../../development/README.md)。

## 0. 项目目标

目标设备：**DJI Osmo Action 5 Pro（AC204）**

目标功能：

> 在保留 DJI 原厂系统、原厂 sensor/ISP/remosaic/DNG/JPEG 管线的前提下，实现高分辨率静态照片序列延时摄影。

第一阶段目标不是修改 DJI 原生 Timelapse，而是：

```text
DJI Stock Firmware
        ↓
Photo Mode
        ↓
40MP / 7296×5472
        ↓
原生 camera_start_capture
        ↓
自定义 interval scheduler
        ↓
40MP JPEG / DNG 序列
```

DJI 官方规格确认 Action 5 Pro 的单张照片最高为 **7296×5472、约 40MP**，而内建 Timelapse 输出为 4K/2.7K/1080p，并支持 0.5 秒至 60 分钟的一系列间隔。也就是说，高分辨率静态路径本身是原厂已经实现的。

### 本项目暂不包含

第一阶段明确不做：

- 替换 DJI kernel；
- 替换 rootfs；
- 修改 bootloader；
- 修改 Qualcomm Secure Boot；
- 修改 DSP firmware；
- 修改 sensor driver；
- 破解 DJI 固件签名；
- 修改 DJI OTA 包；
- 通过 EDL 写入任何 partition；
- 重新实现 ISP/remosaic；
- 强行修改原厂 Timelapse pipeline；
- 实时生成 8K Timelapse MP4。

如果实现 40MP interval capture 不需要这些，就禁止扩大范围。

---

# 1. 总体开发原则

## 1.1 优先级

始终按照：

```text
复用已有 API
    ↓
逆向已有 API
    ↓
hook 原厂逻辑
    ↓
修改原厂 binary
    ↓
修改系统 partition
```

从上到下选择。

**能在第一层完成，就绝不进入第二层以下。**

---

## 1.2 不修改影像管线

40MP 照片必须继续由 DJI 原厂完成：

```text
CMOS
 ↓
DJI sensor configuration
 ↓
Qualcomm/DJI ISP
 ↓
Quad-Bayer/remosaic
 ↓
NR / defect correction / lens processing
 ↓
JPEG / DNG
 ↓
DJI media service
 ↓
SD card
```

我们的程序只负责：

```text
设置模式
+
定时
+
触发 shutter
+
判断 capture 是否完成
+
记录状态
```

---

# 2. 必须参考的仓库

## P0：主要实现参考

### `AlliotTech/action-control`

这是本项目最重要的基础。

当前项目已经在 Action 5 Pro 上实现/验证：

- root 环境运行；
- 复用 `libdcam_camera_service_client.so`；
- 连接原生 `camera_manager` Binder 服务；
- `camera_get_record_state`；
- `camera_get_capture_state`；
- `camera_start_capture`；
- `camera_get_mode_profile`；
- `camera_set_mode_profile`；
- 拍照模式=5；
- 视频模式=1；
- 固件 client/server library SHA-256 闸控；
- 原生 GUI 插件；
- systemd 持久服务。

尤其重要的是，它不是自己实现拍照管线，而是让 DJI 原生 camera service 完成实际拍摄和保存。

必须完整阅读：

```text
README.md

docs/NATIVE_CAMERA_REUSE.md

cmd/action-control/
native camera adapter
GUI integration
installer
firmware fingerprint logic
```

**不要复制文档中固定的函数地址后直接调用。**

首先确认当前设备固件和库 hash，再重新验证符号/地址。

---

## P0：官方协议语义参考

### `dji-sdk/Osmo-GPS-Controller-Demo`

这是 DJI 官方公开的 R SDK 示例。

用途：

- Action 5 Pro device ID；
- DJI 对 camera mode 的官方枚举；
- Photo/Timelapse 等公开状态定义；
- command/response 语义；
- photo format 等字段；
- mode switching；
- 状态订阅；
- 错误码设计。

DJI 官方明确支持 Action 5 Pro，并公开 BLE R SDK protocol 和相机状态/控制结构。

注意：

> **R SDK 的 CmdSet/CmdID 不能直接假定等于内部 Binder API。**

它只能作为：

```text
名称
枚举
状态语义
模式关系
```

的参考字典。

内部实现仍然必须通过实际 ELF / Binder 路径验证。

---

## P1：辅助参考

### `AlliotTech/osmoControl`

用途：

- Action 系列 R SDK 实际客户端实现；
- BLE 状态；
- 模式控制；
- DJI 协议语义交叉验证。

不作为核心实现基础。

---

## P2：历史 DJI firmware RE

### `fvantienen/dji_rev`

用途仅限：

- 理解 DJI 历史 firmware image 结构；
- 签名/加密体系；
- DJI 固件逆向方法论；
- 老 DJI 项目经验。

它是历史 DJI firmware reverse-engineering 工具集合。

**不要假定旧 DJI firmware 格式适用于 AC204。**

---

## P3：仅作为恢复知识库

### `bkerler/edl`

Qualcomm EDL/Sahara/Firehose 工具。

仅用于：

```text
理解 recovery path
读取设备信息
必要时准备灾难恢复方案
```

第一阶段禁止使用它写 partition。

除非人工明确批准，否则：

```text
edl write
edl qfil
fastboot flash
partition erase
```

全部禁止。

---

# 3. 人工介入等级

定义四个等级。

## H0 — Agent 可自主执行

包括：

- clone/reference repository；
- 阅读源码；
- 离线 ELF 分析；
- strings/readelf/objdump/Ghidra 分析；
- 编译程序；
- 单元测试；
- ADB 只读查询；
- `adb pull`；
- hash 文件；
- 查询 systemd 状态；
- 查询 camera native status；
- 查看日志；
- 比较照片 metadata；
- 分析 JPEG/DNG；
- 编写 scheduler；
- 主机端模拟测试。

不需要人工确认。

---

## H1 — 需要用户进行物理/UI 操作

Agent 应明确告诉用户做什么，然后等待结果。

包括：

- 在相机屏幕上切换到 Photo；
- 手动选择 40MP；
- 选择 JPEG/DNG/JPEG+DNG；
- 插入/更换 SD 卡；
- 拍摄一张人工基准照片；
- 拍摄一段原厂 Timelapse 对照；
- 查看屏幕是否正常；
- 确认实体按键工作；
- 拍摄实际场景供画质检查。

这些操作通常不危险，但 agent 无法可靠替代人。

---

## H2 — 必须取得明确人工批准

以下操作执行前停止：

- 第一次调用一个**此前未实机验证的 native setter**；
- 第一次连续自动拍摄；
- 首次进行 100+ 张自动测试；
- 安装 persistent systemd service；
- 修改 DJI GUI plugin configuration；
- 修改 `/etc`；
- 替换任何 DJI 原厂文件；
- 30 分钟以上高负载/高温测试；
- 开机自动运行；
- 对自动恢复机制进行重启测试。

每次批准可以覆盖一个明确的测试阶段，不需要每张照片询问。

---

## H3 — 强制 Hard Stop

以下情况 agent **不得自行执行**：

```text
EDL partition write
fastboot flash
bootloader unlock/relock
boot.img 修改
vbmeta 修改
system/rootfs partition 修改
DSP firmware 修改
Qualcomm firmware 修改
DJI OTA package 修改并刷入
删除/覆盖原厂 binary
factory partition 修改
```

必须先提交：

```text
为什么现有 Binder/用户空间方案不可行
需要修改什么
风险
完整恢复路线
现有 backup 是否足够
```

由人工另行决定。

本项目预期**不应进入 H3**。

---

# 4. Phase 0 — 建立不可变 baseline

目标：

> 在不修改设备的情况下建立设备基线和恢复证据。

收集：

```text
device model
firmware version
kernel version
boot ID
CPU architecture

adb shell id
mount
df
systemctl service state

/usr/lib/libdcam_camera_service_client.so
/usr/lib/libdcam_camera_service_server.so
相关 topmode libraries
GUI camera libraries
```

对所有关键 ELF：

```text
sha256
file
readelf -h
readelf -d
readelf -Ws
strings
```

保存：

```text
evidence/
  DEVICE_BASELINE.md
  device-baseline.json
  library-hashes.json
  service-baseline.txt
  mount-baseline.txt
```

把需要分析的 proprietary library 用 `adb pull` 拉到本地私人分析目录。

### 禁止

不要把 DJI proprietary binaries 提交到公开 git repository。

只提交：

- SHA-256；
- symbol name；
- reverse-engineering notes；
- ABI description；
- offset 对应的 firmware hash。

---

# 5. Phase 1 — 建立照片基准

## H1 人工操作

让用户依次拍：

### Sample A

```text
Photo
低分辨率/默认模式
JPEG
```

### Sample B

```text
Photo
40MP
JPEG
```

### Sample C

如果支持：

```text
Photo
40MP
DNG
```

### Sample D

```text
原厂 Timelapse
保存原始照片
5–10 帧即可
```

Agent 自动读取：

```text
image dimensions
EXIF
DNG metadata
file size
CFA
ActiveArea
DefaultCrop
BlackLevel
WhiteLevel
bit depth
compression
creation timestamps
DJI proprietary tags
```

输出：

```text
PHOTO_PIPELINE_BASELINE.md
photo-metadata.csv
```

要回答：

1. 40MP JPEG 是否确实为 7296×5472；
2. 40MP DNG raw dimensions 是多少；
3. Timelapse 原始照片实际尺寸；
4. Timelapse 与普通照片 metadata 的主要差异；
5. 是否存在明显 sensor mode / photo mode identifier；
6. 10MP 与 40MP 是不同 raw readout，还是 ISP 后端 resize/remosaic 差异。

不要提前下结论。

---

# 6. Phase 2 — 最低风险 MVP

## 目标

**完全不逆 40MP setter。**

用户手动：

```text
Photo → 40MP
```

程序只负责重复调用原厂拍照入口。

---

## 6.1 首先直接复用 action-control

检查当前 HEAD 是否仍然暴露：

```text
native camera status
native mode
native capture
```

`action-control` 当前已经确认 `camera_start_capture` 会进入 DJI 原有拍照事件路径，而不是建立第二套采集 pipeline。

不要一开始 fork/rewrite action-control。

先验证：

```text
manual 40MP mode
        ↓
native capture
        ↓
40MP file appears
```

---

## H2：第一次程序化拍照

执行一张。

验证：

```text
camera service 未重启
GUI 正常
实体键正常
新照片出现
照片尺寸正确
EXIF/DNG 正常
```

如果：

```text
7296×5472
```

成功，则项目核心假设成立。

---

# 7. Phase 3 — Host-side Intervalometer Prototype

暂时不要安装新的 device daemon。

由电脑通过现有 Action Control/native adapter 定时调用 capture。

测试顺序：

```text
10 s × 10 frames
5 s × 10 frames
2 s × 10 frames
1 s × 10 frames
```

每一级只有前一级完全通过才继续。

0.5 秒仅作为后续探索目标，不属于 MVP。

---

## Capture state machine

禁止：

```text
capture()
sleep(interval)
capture()
```

必须建立：

```text
IDLE
 ↓
check:
 record_state == idle
 capture_state == idle
 ↓
DISPATCH
 ↓
camera_start_capture
 ↓
CAPTURING
 ↓
observe capture_state / media file
 ↓
FILE_CONFIRM
 ↓
confirm new file
confirm stable size
 ↓
READY
```

### 原则

`camera_start_capture()` 返回 0 只表示请求被原厂接受。

**不能等价为照片已经完成。**

这一点应继承 action-control 对录像状态的设计原则。

---

# 8. Scheduler 设计

使用：

```text
CLOCK_MONOTONIC
absolute deadlines
```

定义：

```text
deadline[n] = T0 + n × interval
```

而不是：

```text
capture
sleep(interval)
```

避免 cumulative drift。

如果一次拍摄超过 interval：

```text
不要快速补拍
不要 burst catch-up
```

而应：

```text
记录 missed deadline
跳到下一个未来 deadline
```

例如：

```text
interval = 2s

0
2
4  ← capture still busy
6  ← 下一次可用
```

不能：

```text
4.8
4.9
```

连续补两张。

---

# 9. Phase 4 — 确定稳定最低 interval

测试：

### JPEG

```text
10 s
5 s
3 s
2 s
1 s
0.5 s（仅实验）
```

### DNG

重新进行：

```text
10 s
5 s
3 s
2 s
1 s
```

### DNG+JPEG

如果原厂支持，再测试。

每种至少记录：

```text
capture request timestamp
native return code
capture-state transitions
file-created timestamp
file-size-stable timestamp
file dimensions
file size
temperature
free RAM
CPU load
service PID
```

输出：

```text
CAPTURE_LATENCY.csv
INTERVAL_LIMITS.md
```

不要猜：

> “40MP 应该能 1fps。”

必须用数据决定。

---

# 10. Phase 5 — Device-side daemon

只有 Phase 3/4 成功才开始。

目标：

> 不依赖电脑、不依赖网络，Action 5 自己执行 interval schedule。

建议：

```text
action5-intervald
```

职责非常小：

```text
connect native camera
validate firmware fingerprint
validate mode
start schedule
capture
observe completion
log
stop
restore state
```

不要把：

```text
media browser
Wi-Fi manager
preview
firmware updater
AI
```

等功能塞进去。

---

## Native adapter

优先继承 `action-control` 的隔离方式：

```text
main daemon
    ↓
isolated native adapter subprocess
    ↓
ctypes / native client library
    ↓
Binder
```

优势：

如果 proprietary native library 崩溃：

```text
adapter dies
≠
主 daemon dies
```

更不能让 native library 直接污染一个大型长期运行进程。

---

# 11. Phase 6 — 自动设置 40MP

到这里之前：

> 用户手动选 40MP 已经应该可以正常使用完整 intervalometer。

所以自动设置分辨率属于 UX 改进，不是项目 blocker。

---

## 11.1 首先找 getter

在：

```text
libdcam_camera_service_client.so
libdcam_camera_service_server.so

photo topmode libraries
DJI GUI camera libraries
```

搜索：

```text
photo
format
resolution
size
image_size
capture
still
large
medium
L
M
40M
7296
5472
```

以及：

```text
camera_get_*
camera_set_*
```

---

## 11.2 从 GUI 反向追踪

最可信路径：

```text
用户点击 40MP
        ↓
GUI callback
        ↓
setting/model layer
        ↓
camera client API
        ↓
Binder
        ↓
camera service
```

不要从字符串搜到某个函数就立即调用。

必须证明：

```text
GUI actually calls it
```

或：

```text
client + server 两侧 ABI 对应
```

---

## 11.3 Getter-first

如果发现：

```text
camera_get_photo_xxx
camera_set_photo_xxx
```

首先只实现 getter。

人工：

```text
10MP
→ read

40MP
→ read
```

看返回值是否改变。

只有语义确认后才允许 setter。

---

## H2：第一次 resolution setter

必须人工批准。

测试：

```text
read current
set target
read back
capture one photo
verify file
restore original
```

失败：

```text
不自动重试
不枚举随机整数
不 brute-force profile values
```

---

# 12. Phase 7 — 完整 Intervalometer 功能

最终功能建议：

```text
Resolution
- Current
- 40MP

Format
- JPEG
- DNG
- JPEG+DNG

Interval
- 1s
- 2s
- 3s
- 5s
- 10s
- 15s
- 30s
- 1m
- custom

Duration
- frame count
- duration
- infinite

Exposure
- Leave camera setting unchanged

Start
Stop
```

第一版不要自己实现：

```text
ISO
shutter
WB
EV
```

继续使用相机当前原厂设置。

之后再分别研究这些 setter。

---

# 13. Phase 8 — DJI GUI 集成

只有 daemon 已稳定以后才做。

参考 `action-control` 当前 GUI plugin 方法。该项目已经能在原生系统设置中增加自己的 Action Control 面板，并对 firmware fingerprint 做闸控。

建议加入：

```text
System Settings
  ↓
High-Res Timelapse
```

进入：

```text
40MP Intervalometer

Resolution    40MP
Format        DNG
Interval      5 s
Duration      ∞

[Start]
```

运行时：

```text
Frames        125
Elapsed       10:25
Missed        0
Last capture  OK
Storage       62 GB
Temperature   ...
```

---

# 14. Phase 9 — 长时间可靠性测试

## H2：人工批准长测

顺序：

### T1

```text
40MP JPEG
10 s
100 frames
```

### T2

```text
40MP JPEG
5 s
100 frames
```

### T3

使用验证过的最低安全 interval：

```text
100 frames
```

### T4

DNG：

```text
10 s
100 frames
```

### T5

最终长期：

```text
10 s
30 min
```

如果存储空间允许再增加。

---

## 需要监控

```text
temperature
CPU
memory
camera service PID
media service PID
free storage
file count
capture errors
scheduler misses
filesystem errors
kernel log
```

停止条件：

```text
thermal warning
camera UI freeze
camera service restart
filesystem error
repeated capture rejection
temperature异常持续上升
连续两次 unknown capture state
```

停止后不要自动重启测试。

---

# 15. 恢复与 Fail-safe

daemon 必须做到：

### 任何异常都不修改原厂拍摄 pipeline

如果：

```text
firmware hash unknown
ABI unknown
camera service unavailable
mode unknown
capture state unknown
```

则：

```text
REFUSE TO RUN
```

而不是尝试兼容。

---

## Firmware fingerprint

至少 hash：

```text
libdcam_camera_service_client.so
libdcam_camera_service_server.so
```

如果功能依赖 photo/topmode library，则也纳入 manifest。

结构：

```text
firmware-support.json

{
  model,
  firmware_version,
  hashes,
  verified_capabilities
}
```

每项能力分开：

```text
native_capture
mode_set
photo_resolution_read
photo_resolution_set
gui_plugin
```

不要用：

```text
firmware supported = true
```

一个布尔值概括所有 ABI。

---

# 16. 升级兼容原则

DJI 更新 firmware 后：

```text
hash mismatch
        ↓
disable native controls
        ↓
read-only diagnostics only
        ↓
offline diff old/new ELF
        ↓
重新验证 ABI
        ↓
仅恢复已验证 capability
```

禁止自动：

```text
pattern scan → 找一个类似函数 → 调用
```

升级适配要基于：

```text
symbol/xref
caller
server-side implementation
ABI
real-device read-only test
real-device controlled test
```

逐级恢复。

---

# 17. 成功标准

## MVP

以下全部满足即可认为项目成功，不需要修改原厂 Timelapse：

1. 相机人工设置 40MP；
2. 程序能调用原厂 native capture；
3. 连续得到 7296×5472 图像或对应 full-resolution DNG；
4. 定时可配置；
5. 使用 absolute scheduler；
6. 不产生 cumulative drift；
7. busy 时不重复触发；
8. 不自动重试不确定 capture；
9. 100-frame test 无损坏文件；
10. 停止程序后相机原厂功能完全正常。

---

## Full Version

增加：

1. 自动读取/选择 40MP；
2. JPEG/DNG 选择；
3. 相机本机 daemon；
4. 原生 GUI；
5. 开机后可使用；
6. 固件 fingerprint compatibility gate；
7. 完整 uninstall；
8. 长时间测试通过。

---

# 18. 不应作为第一阶段目标的内容

以下全部建立独立 future work，不得阻塞当前项目：

```text
原生 Timelapse 直接输出 40MP source
机内 8K Timelapse MP4
修改 sensor register
自定义 Quad-Bayer remosaic
RAW sensor dump
ISP tuning
NR/sharpen control
D-Log M still
自定义 encoder
更高 bitrate
完整 custom firmware
custom ROM
```

先完成：

> **原厂 40MP Photo pipeline + intervalometer**

然后再根据逆向过程中自然发现的 API 决定是否扩展。

---

# 19. Agent 每阶段报告格式

不要写长篇过程报告。

每阶段只输出：

```text
STATUS
PASS / BLOCKED / FAILED

EVIDENCE
- ...

CHANGED
- ...

DEVICE MUTATION
- none / exact files/settings

RESULT
- ...

OPEN QUESTIONS
- ...

NEXT
- ...

HUMAN ACTION REQUIRED
- none
```

如果需要人工：

```text
HUMAN ACTION REQUIRED

Risk level: H1 / H2 / H3

Action:
...

Why:
...

Expected observation:
...

Do not proceed until:
...
```

---

# 20. 最重要的执行顺序

严格按照：

```text
1. Clone/read action-control + DJI R SDK
2. Read-only device baseline
3. Manual 40MP baseline photo
4. Inspect existing native_capture implementation
5. One native 40MP capture
6. 10-frame interval prototype
7. Determine minimum stable interval
8. 100-frame reliability test
9. Device-local scheduler
10. Reverse photo-resolution getter
11. Reverse photo-resolution setter
12. Persistent daemon
13. GUI
14. Long-run testing
```

禁止倒序。

---

# 21. 第一阶段最终决策 Gate

完成步骤 1–6 后必须给出一个结论：

### A — Native Photo 路径直接可用

如果：

```text
manual 40MP setting
+
camera_start_capture
=
40MP output
```

则继续本计划。

这是预期最佳路径。

### B — Capture 会强制降到低分辨率

调查：

```text
camera_start_capture
→ topmode
→ photo mode
→ resolution policy
```

寻找 resolution/profile setting。

仍然不要修改 sensor driver。

### C — 40MP 必须通过完全不同的原厂 capture entry

逆向 GUI 40MP 单拍路径，并复用该入口。

### D — 必须修改 sensor/ISP/boot firmware

**停止项目。**

提交证据说明为什么 A/B/C 均不可行。

不要自动进入 firmware modification。

---

## 最终原则

这个项目的目标不是证明：

> “我们能改 Action 5 固件。”

而是证明：

> **“我们可以利用 Action 5 已有的 40MP 原厂影像路径，安全地补上 DJI 没提供的高分辨率 interval shooting。”**

如果能以一个小型 userspace daemon 完成，就认为这是比 custom firmware 更好的实现。
