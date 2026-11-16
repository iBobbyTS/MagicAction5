# Action 5 Pro（AC204）开发过程与历史方案

> **本文件不是现行执行手册。唯一操作入口是 [ACTION5_RUNBOOK.md](./ACTION5_RUNBOOK.md)。**
> 下文阶段章节含已撤销的设置列表入口、早期构建路径和实验步骤；保留用于溯源，不从头复制执行。
> 当前有效入口是普通拍照的拍摄参数面板，初次安装、属性清理和回退按新手册执行。

> 本文记录 MagicAction5 轨道 A 的工作过程：2026-11-14 开发，2026-11-15 完成关机修正
> 与原厂量产引导下的保留验证。实验流水见 [ACTION5_TRACK.md](./ACTION5_TRACK.md)。
> [回退脚本](../deploy/rollback.sh) 恢复原厂 GUI 配置并停用 daemon，不等于自动恢复引导或锁状态。
>
> **实测环境**：DJI Osmo Action 5 Pro（AC204）· 固件 **10.00.16.13** · 高通二代 W232 工程线
> （Type-C 带按钮）· macOS。本机结果不自动代表其他固件、恢复锁状态后的组合或其他平台。
> 核心参考：[Alliot 解锁教程](https://blog.alliot.tech/post/osmo-action5pro-unlock-bootloader-adbd)
> 与 [AlliotTech/action-control](https://github.com/AlliotTech/action-control)（GUI 插件机制与本
> 文 Binder ABI 证据的来源；本机两库哈希与其记录完全一致）。

## 已验证的日常状态：原厂 ABL + MagicLapse

工程 ABL/root ADB 是临时开发安装通道，**不是 MagicLapse 日常运行的必要条件**。
本机安装完成后恢复原始活动槽 ABL，保留程序和配置，实测仍能：
- 在 `mp_state=production / androidboot.secure_debug=0` 下自动加载 GUI 插件与 daemon；
- 保留“开 / 20秒”，输出7296×5472 JPG及配套DNG，稳态间隔20秒；
- 停止拍摄后，纯电池及USB仅充电下关机均至少60秒不自启；拔电池断电后重开，入口和配置保留。

**当前 devinfo 解锁标志仍为1/1，未 relock，所以不是完全原厂状态。** 常规 USB ADB 不枚举
本机相机；后续维护需要合法的临时访问，不应直接把下文的 ADB 命令当作日常可用接口。
每次分区写入必须按当前设备的身份/GPT/备份另行批准、回读，不能照抄本机地址。

**重要：不要遗留 `persist.dji.gst_frwk.debug` 的 `0x40000` 禁止待机位。** 它曾用于截图，
本次确认会使原厂S3流程卡在相机锁，10秒后强制重启。维护态先读原值，仅在该位置位时
计算 `new = old & ~0x40000`、保留其他位；本机实际 `0x40000 → 0x0`。写后回读并完整重启
验证，不要盲清全部调试位，也不要给应用加入每次开机强制改系统属性的流程。

## 成果一览

| 交付 | 状态 |
|---|---|
| BL 解锁 + root ADB（factory/engineering 模式开机自启） | ✅ 全链路回读校验 |
| Binder 直调拍摄控制（~150 个官方 setter 可用） | ✅ 结构体 ABI 实测 |
| 40MP RAW 间隔拍摄引擎（7296×5472 DNG，2s 起步零丢帧） | ✅ 三轮实测 |
| 相机屏原生「间隔拍摄」面板（开关+间隔调节） | ✅ 自动化+真手指双验收 |
| 关键分区 + userdata 备份（双份 SHA256SUMS 校验；跳过若干大分区，非整机全量） | ✅ 本机 + 外置盘 |

## 阶段一：BL 解锁（EDL/9008）

**原理**：只改两个分区——devinfo 两字节解锁标志 + 工厂 ABL 写入活动槽（engineering 模式启动
→ adbd 开机自启 root）。不碰 userdata。

**要点（与公开教程的差异）**：
1. 工具锁定 `bkerler/edl@2f8e89a`；firehose 用红魔 8 Gen2 的 devprg（同 SM8550），
   工厂 ABL 恰好 1 MiB。两个文件哈希见 RUNBOOK。
2. **本机活动槽是 B**（教程作者为 A；GPT 属性 priority 15/successful 可判断）。适配方案：
   工厂 ABL 写 **abl_b（LUN4 扇区 190279，256 扇区）**——写非活动槽无效，切槽反而危险。
   devinfo 写入与槽无关（LUN4 扇区 239752，1 扇区）。
3. 每一步写入前后都回读 `cmp`（逐字节）；全量备份先行且双份。
4. 进 9008：关机 → **取电池** → 按住工程线按钮插线 → 主机枚举 `05c6:9008` → 松按钮装回电池。

**验收**：`adb shell id` → uid=0；`/proc/cmdline` 含 `mp_state=engineering`、
`secure_debug=1`、`SLOT_SUFFIX=_b`；`fastboot getvar unlocked` → yes。

## 阶段二：系统侦察（root ADB 后）

```bash
adb shell 'systemctl list-units --type=service --state=running'   # 关键服务见下
```

| 组件 | 位置 | 作用 |
|---|---|---|
| dji_camera3.service | /usr/bin/dji_camera3 | 相机服务（引擎+设置） |
| dji_config_store.service | /usr/bin/dji_config_store | 设置持久化 |
| gui.service | /usr/bin/dji_gui_on_disp0/1 | 前后屏 GUI（Weston + Embedded Wizard） |
| 设置白名单 | /system/etc/capability.json + dji_default_camera_*.json | UI 可选项定义 |
| 设置当前值 | /data/camera/dji_current_camera_ov50h40_us.json | config store 运行时状态 |
| Binder 客户端 | /usr/lib/libdcam_camera_service_client.so | **~150 个 camera_set_* 直调口** |
| 媒体落盘 | /mnt/media_rw/emulated/DCIM/DJI_001/ | 内置存储（48GB，sda13） |

关键发现：`/` 是 **ext4 ro**（remount,rw 可行但一般不需要）；GUI 经
`/etc/disp0_plugins_config.json` 的 `gui_image_loader_create` 条目加载图像插件 `.so`。

## 阶段三：协议与 ABI 逆向

### 3.1 camcap 值域编码（capability/白名单的十六进制串）

```
[u32 topic_id le][u16 subid][u8 count][1 字节 pad][values…]
```
values：枚举类 u8、时长类 u32。例：`camcap_timelapse_storage_format = 40000001 0400 03 00 0203`
→ 可选值 {0,2,3}（缺 1 = UI 隐藏值）。

### 3.2 枚举破解方法（strcmp 链反汇编）

`libdcam_duss_protocol_util.so` 导出 `<类型>_map2code/_map2name`。方法：
`objdump -d` 取函数体 → 提取每条 `strcmp` 的 `adrp+add` 目标地址和对应 `mov w8, #n` →
用 ELF program-header 把虚拟地址还原成字符串。成果：

- **延时格式**（timelapse_storage_format）：0=视频 1=仅JPEG 2=+JPEG 3=+RAW 4=JLS+视频 5=JPEG+RAW+视频
  （1/4/5 为 UI 隐藏；**实测引擎对 1 沉默回退纯视频——不要重走此路**）
- **照片格式**（photo_storage_format）：1=JPEG 2=JPEG+RAW(RNJ) 16=RAW 4=TIFF14 … 共 17 值
  （**16 被服务端编译级校验拒绝，改 capability.json 与 config store 缓存均无效——同样勿重走**）

### 3.3 timelapse_param 结构体（Binder getter 实测）

64 字节缓冲读回，有效 19 字节：`[04 00 版本头][fmt@2][间隔@3..4][0@5..15][存储系数@16..17][…]`。
setter 同构（`camera_set_lapse_param(handle, struct*)`）。

### 3.4 实证方法：UI 切换 + json diff

让用户在相机 UI 切换某设置，前后各 `adb pull /data/camera/dji_current_*.json` 做全树 diff
（flatten 成 path→value 后比对）——一次锁定「当前值」字段与联动关系。比纯静态反汇编快得多。

## 阶段四：程序化拍摄（哪些入口在哪个模式生效）

| 模式 | 启动 | 停止 | 备注 |
|---|---|---|---|
| 延时（profile=2） | `camera_start_capture` | `camera_stop_shooting` | `start/stop_recording` 返回 -1015 |
| 照片（profile=5） | `camera_start_capture` | —（单拍自止） | 40MP RAW 单帧 busy 2ms、文件稳定 ~1.9s |
| 视频（profile=1） | `camera_start_recording` | `camera_stop_recording` | action-control 已验证 |

模式切换：`camera_set_mode_profile(5)`（photo=5 video=1 timelapse=2）。
ctypes 连接模式（照抄 action-control 的 `native_camera_reader.py`）：CreateParams(16B 空回调) →
create → amount(必须=1) → connect(0) → 调用 → destroy；结构体 getter 一律 64B 缓冲。

## 阶段五：间隔拍摄引擎

设计要点（`tools/photo_tool.py`，daemon 版 `daemon/magiclapse.py`）：
- **绝对时钟调度**：`deadline[i] = t0 + i*interval`，错过不补拍、busy 跳过；
- 每帧判定完成：capture_state 离 0 再回 0，且新文件尺寸稳定；
- 实测能力：2.0–2.5s 精准节拍；请求低于 ~1.7s 物理地板时相机自限不丢帧；
- 每帧产物：DNG 80.3MB（7296×5472 全幅）+ JPG 2.8MB（3.5%，可事后删）。

## 阶段六：原生 GUI 面板

### 6.1 机制（早期设置列表方案，保留用于溯源）

> 下述设置列表插入、偏移与后面的 `settings/entry` 命令是历史方案，入口已撤销。
> 当前只从普通拍照参数面板进入；构建、首次安装与验证统一看 [现行手册](./ACTION5_RUNBOOK.md)，
> 不手工复用本节旧地址或把它当作当前部署步骤。

```
包装 gui_image_loader_create（dlsym 原库转发）
  → /proc/self/exe 指纹闸（不符则纯转发 = 安全回退）
  → dlsym get_gui_service_handle / EwGuiRegisterUserEvent / EwUpdateCycle
  → 注册 GUI 线程回调（每帧 tick）
  → tick 里扫描对象树：hook CameraSettingPage 的 load 槽 → 列表 +1 项「间隔拍摄」
  → 打开面板：CoreGroup + ViewsText/Rectangle/ListItem(hit) 自绘 UI
  → worker 线程做文件 IO（GUI 线程零阻塞）
```

EW 私有偏移（仅本指纹有效）：VIEW_PARENT=0x30、VIEW_BOUNDS=0x50、SETTINGS_LIST=0x13f8、
SETTINGS_ITEM=0x1568、SETTINGS_LOAD_SLOT=0x1770、SETTINGS_INDEX=0x1ab4、
SETTINGS_NATIVE_COUNT=0x2860、LIST_COUNT=0x6b8、ITEM_REFRESH_SLOT=0x1a0；
方向字段 root+0x4cd0；列表项 P2_Option=0x12（主文字|右箭头）。

### 6.2 构建（macOS 上交叉编译）

```bash
curl -L https://ziglang.org/download/0.16.0/zig-aarch64-macos-0.16.0.tar.xz | tar xJ
build-tools/zig-0.16.0/zig cc -target aarch64-linux-gnu.2.35 -std=c11 -O2 -fPIC -shared \
  -fvisibility=hidden -mbranch-protection=standard -Wall -Wextra -Werror \
  -Wl,-z,relro,-z,now,-z,nodelete,-Wl,--no-undefined \
  -o libmagiclapse_gui.so plugin.c sha256.c ui.c -ldl -pthread
```

### 6.3 部署（四步）

```bash
adb push libmagiclapse_gui.so magiclapse.py /data/magiclapse/
# ① daemon systemd 单元（/etc/systemd/system/magiclapse.service，enable --now）
# ② 备份并改 /etc/disp0_plugins_config.json：
#    gui_image_loader_create 条目 plugin→/data/magiclapse/libmagiclapse_gui.so
#    parameter=["image_loader_id=1;","ac_mode=menu;","ac_state=/run/magiclapse-gui;"]
adb shell 'systemctl restart gui.service'
```

### 6.4 无接触验证通道（不用手指即可全流程验收）

```bash
# GUI→插件命令文件（/run/magiclapse-gui/command）：
echo settings > …   # 开设置页（需先 swipe 356 60 356 320 唤出控制中心）
echo entry > …      # 滚动到我们的入口
echo "tap X Y" > …  # 注入点击（场景坐标 712×400）
echo dump > …       # 导出对象树 tree.txt（含每个控件 bounds）
# 插件→外部状态：/run/magiclapse-gui/status.json（500ms 刷新）
# 抓屏：action-control 的 tools/gui_display.py --capture（DMA 图层直读 PNG）
```

### 6.5 踩坑记录（按时间序）

1. **AOD 息屏污染抓屏与遗留调试位**：历史上曾用
   `setprop persist.dji.gst_frwk.debug 0x40000` 禁 camera standby。**不要将它作为日常步骤，
   也不要在截图后遗留。** 2026-11-15 日志与真机对照确认，残留此位会导致相机锁不释放、
   S3超时后主动重启；只清该位、重启后，保留 MagicLapse 的工程态与 production 均能关机保持。
   取证需记录原值并及时恢复，不为截图再次常驻禁止待机；详细验收见 [跟踪记录](./ACTION5_TRACK.md)。
2. **面板被模式切换连坐**：初版挂设置页，daemon 切照片模式时设置页关闭→面板消失。
   修复：挂 **liveview 层**（跨转场常驻），且 `detach_menu` 不再联动隐藏面板。
3. **liveview 层对象转场时重建**：面板对象被摘除但状态仍是 panel=1（悬空指针）。
   修复：tick 扫描时顺带检测面板在树上的存活性，被摘除 → 解锁旧对象（不做 remove，
   父指针可能悬空）→ 在当前 liveview 上静默重建。
4. **截图坐标系与场景坐标系有旋转变换**：像素级布局核对要用树转储的 bounds（场景坐标）
   为准，不要拿 PNG 直接对。
5. 误粘贴旧 reset 命令 + Ctrl+C 风暴 → edl 进程挂死但零写入（回读证实）。教训：
   **一次只贴一条命令块**。

## 附录 A：工具清单（现位于 `tools/`，原 `.agent-work/tmp/action5-recon/`）

| 文件 | 用途 |
|---|---|
| lapse_probe.py / lapse_set.py | 延时格式结构体读/写（含指纹闸） |
| shoot_control.py / rec_control.py | 延时/普通录像 程序化启停 |
| photo_probe.py / photo_tool.py | 照片档读取 / **间隔拍摄引擎**（fmt/cap/seq） |
| magiclapse.py | daemon（生产版引擎，systemd 常驻，文件协议） |
| gui-src/{plugin.c,ui.c,magiclapse.h} | GUI 插件源码 |
| build-tools/zig-0.16.0/ | 交叉编译工具链 |
| libs/ | 从设备拉回的全部关键 .so（离线分析用） |
| system-etc/ data-camera/ | capability/current 配置快照 |
| panel-screenshot.png / ui-diff/ | 验证证据 |
| check_state.py / track_probe.py | 能力源与状态检查 |

## 附录 B：回滚与升级风险

- **恢复原厂 UI**：`cp /data/local/tmp/disp0_plugins_config.json.bak /etc/disp0_plugins_config.json
  && systemctl restart gui.service && systemctl disable --now magiclapse.service`
- **恢复锁定**：工程线进 9008 → 写回备份 abl_b → 写回原始 devinfo（RUNBOOK §8）
- **OTA 风险**：①升级可能覆盖活动槽 ABL → ADB 消失（勿盲刷，先进 9008 核对）；
  ②GUI 二进制指纹变化 → 插件自动退回原厂行为（安全，功能失效需重适配）；
  ③libdcam 哈希变化 → daemon 的 ABI 闸会拒绝运行。

## 附录 C：关键负面结果（防止重复投入）

1. 延时格式 fmt=1（仅JPEG）：引擎接受设置但拍摄回退纯视频，零 JPEG。
2. 照片格式 RAW=16：服务端编译级校验拒绝；capability.json 与 config store 缓存两路白名单
   手术均无效（编辑存活但仍被拒）。
3. 照片档没有原生间隔拍摄（camcap_photo_timer_interval 是自拍倒计时，与 countdown 同值域）。
