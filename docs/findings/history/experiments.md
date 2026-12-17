# Action 5 Pro 实验流水（2026-11）

> **历史实验流水。** 当前操作见[工程模式](../../device/README.md)和[部署手册](../../deployment/README.md)。
> 项目名称及相应路径已统一采用当前命名。
> 本文按时间保留研究目标、失败尝试及后续修正；早期“当前任务”和接口判断不代表最新状态，
> 11 月的关机根因与量产态验收见本文末尾的持久调试位记录。当前风险约定见[设备操作纪律](../../device/safety.md)。
> 原始日志/底稿在本机私有工作区，不入库，也不再作为新手册的必需依赖。
> 相机 ADB 序列号 `123456789ABCDEF`，设备指纹和EDL身份仍须逐次核对。

2026-12-05 的 4K D-Log 曲线实拍、原厂预览还原与双机色卡方案见 [Action 5 原生 D-Log 研究记录](../dlog.md)。

## 1. 当前任务：延时模式增加「仅 RAW（不出视频）」格式（2026-11-14 用户设定）

UI 现状：延时格式只有 [视频, 视频+JPEG, 视频+RAW]。目标：加一个「仅 RAW」——只存 RAW 序列，不编码不出视频。

## 2. 已确立的机制（全部实测/反汇编验证）

### 2.1 设置体系三层结构

```
capability.json (/system/etc)      → 定义每个设置的可选值白名单（UI 菜单来源）
dji_current_camera_*.json (/data/camera/)  → 当前值（config store 运行时状态）
DUSS 消息总线 (@/duss/mb/0x1c00/0x1d00/0x1d07/0x1f00 等本地 socket)  → GUI/Mimo 的 SET 通道
```

- Binder 客户端 `libdcam_camera_service_client.so` 只有 getter
  （`camera_get_lapse_param`、`camera_get_picture_storage_format`、`camera_get_lapse_generate_video_time`…），
  **没有格式类 setter**——SET 全走 DUSS
- 设置服务：`dji_camera3.service`（相机）、`dji_config_store.service`（配置）、`gui.service`（主 GUI）
- 内核 Linux 5.15.123-ab602 aarch64（Android clang 构建），Android/Linux 混装用户空间

### 2.2 延时格式枚举（关键破解，2026-11-14）

`libdcam_duss_protocol_util.so!timelapse_storage_format_map2code`（0x166c0）
strcmp 链 → 完整枚举 0–5（ELF 虚拟地址读串严格验证）：

| 值 | 枚举名 | UI |
|---|---|---|
| 0 | TIMELAPSE_STORAGE_FORMAT_VIDEO | ✅ 视频 |
| **1** | **TIMELAPSE_STORAGE_FORMAT_JPEG** | ❌ 隐藏（**仅JPEG、无视频**）|
| 2 | FORMATT_JPEG_AND_VIDEO（DJI 拼写错误）| ✅ 视频+JPEG |
| 3 | RAW_AND_VIDEO | ✅ 视频+RAW |
| 4 | JLS_AND_VIDEO | ❌ 隐藏 |
| 5 | JPEG_RAW_VIDEO | ❌ 隐藏 |

**引擎没有「仅RAW」原生值**；1 号是唯一的"不出视频"档（JPEG）。
但 timelapse 引擎库（libdcam_cs_topmode_timelapse.so）有自己的 `p_storage_format`
getter/setter（`_cs_topmode_timelapse_get_p_storage_format`、
`topmode_on_event_p_storage_format_set`(U)、`_timelapse_liveview_on_event_set_p_storage_format`，
用户设置键 `US_V_STORAGE_FMT`）→ **"要不要视频"与"stills 是什么格式"可能是两个旋钮**，
组合 format=1 + stills=RAW 可能拼出「仅RAW无视频」（待实验）。

早期五份配置快照只在 `timelapse_param` 一处有差异。第 0 步基线与第 3 步 RAW+视频逐字节相同，格式字节为 `03`。第 1、2、4 步的格式字节分别为 `00`、`02`、`01`，同时该字段末字节从 `14` 变为 `05`。这组快照记录配置值，实拍结果见下文。

### 2.3 capability 编码（camcap 值域字节串）

`camcap_timelapse_storage_format = 40000001 04 0003 0002 03`：
`[u32 topic=0x01000040][u8 ?][u16le 数量][u8×数量 可选值]`。
普通模式 `{0,2,3}`、放大镜模式 `{0,2}`（无RAW）——印证解码。
`camcap_timelapse_duration`（topic 0x0100003c）9 档 = 0/300/600/1200/1800/3600/7200/10800/18000 秒。

### 2.4 文件系统

- `/` = /dev/sda8 **ext4 ro**（含 /system）→ root 下 remount,rw 可行（待验证），
  capability.json 白名单可改 → **UI 原生加选项**路线成立
- /overlay(sda14)、/data、/persist 独立挂载

### 2.5 资产（全部在 `.agent-work/tmp/action5-recon/`）

- `system-etc/`：capability.json、dji_default_camera_ov50h40_us.json(808K)、agent.json、
  plugins.conf、dji.json、cst_cases.json（config store 测试用例集）
- `data-camera/camera/`：dji_current_camera_ov50h40_us.json(336K) 等全部 current 状态
- `libs/`：libdcam_duss_protocol_util.so、libdcam_cs_topmode_timelapse.so、
  libdcam_cs_topmode_lapse_video.so、libdcam_capability.so、
  libdcam_camera_service_client.so、libdcam_cs_topmode_common_still.so

## 3. 路线图（风险升序）

| 路线 | 做法 | 风险 |
|---|---|---|
| R1 运行时 SET | root 直连 @/duss/mb socket 发隐藏值（迁移 4P 的 DUML 知识，4P 延时格式 SET=0x02/0x6C）| 最低：不改任何文件，可读回恢复 |
| R2 capability 白名单 | remount rw → capability.json 加值 → UI 原生出选项 | 中：改 /system 文件（先备份，OTA 可能覆盖）|
| R3 组合 RAW-only | format=1 + timelapse stills=RAW（若两旋钮独立）| 同 R1，需实验证明耦合关系 |
| ~~R4 引擎补丁~~ | 改 libdcam 二进制 | 与[当时制定的原则](initial-plan.md)相悖，未执行 |

## 4. 实验结果（2026-11-14 下午，全部真机）

### E-obs ✅ 完成
UI 切换三档，`timelapse_param[0]` 精确对应：视频=00、+JPEG=02、+RAW=03；
`p_storage_format` 全程不变（=01，延时模式下不联动）；尾字节 0x05/0x14 为派生的存储系数。

### Binder 通道 ✅ 打通（替代了原计划 E-duss）
- 客户端库导出 ~150 个 `camera_set_*`，含 `camera_set_lapse_param`（之前被 head 截断误导）
- 结构体（getter 实测，64B 缓冲）：`[04 00 版本头][fmt@2][0x0064@3..4][零@5..15][系数@16..17][0x64@18..19]`
- `lapse_set.py`（在 `.agent-work/tmp/action5-recon/`）：set_rc=0、读回生效、config store 即时同步
- **⚠️ UI 触碰会覆盖 Binder 值**（用户点了一下格式栏，值被拉回合法档）
- mode_profile 实测：延时=2（补全 action-control 表：photo=5 video=1）

### E-set1 ❌ 假设证伪（关键负结果）
fmt=1（仅JPEG无视频）设置被引擎接受（rc=0、系数自动 0x14→0x05）、全程保持，
但实拍产物 = **MP4+LRF，零 JPG** —— 拍摄管线对 fmt=1 沉默回退到纯视频。
枚举 1/4/5 号值只在协议层（map2code）存在，Action 5 的延时引擎未实现。
（注意：尚未区分「未实现」vs「capability 拦截」——R2 实验可一锤定音，见路线 C）

### 其它已回答
- 内置媒体路径：`/mnt/media_rw/emulated/DCIM/DJI_001/`（48GB 分区 sda13），root adb 直接拉取 ✅
- factory mode 持续有效（engineering/secure_debug=1/uid=0）
- 每次延时产物：`DJI_时间_编号_D_A00.MP4/.LRF` + MISC/THM 的 `.THM/.SCR`

## 6. 程序化控制闭环 ✅（2026-11-14，不再需要人工按快门）

| 操作 | API | 实测 |
|---|---|---|
| 延时启动 | `camera_start_capture`（快门语义；`start_recording` 在延时档返回 -1015）| rc=0，状态机 capture=2 → record=1/capture=1 |
| 延时停止 | `camera_stop_shooting` | rc=0，回到 record=3/capture=0 |
| 普通录像 | `camera_start/stop_recording`（action-control 已验证）| 延时档不适用 |
| 格式设置 | `camera_set_lapse_param`（结构体 fmt@字节2）| 即时同步 config store |

工具（`.agent-work/tmp/action5-recon/`，设备 `/data/local/tmp/` 同名）：
`lapse_probe.py`（只读）、`lapse_set.py <fmt>`、`shoot_control.py test|start|stop`。
自动化验证流程 = set fmt → shoot test → 查 `/mnt/media_rw/emulated/DCIM/DJI_001/`。

## 7. 当前主攻：GUI 选项插入（用户定向 2026-11-14：不做 web 控制台）

### 机制确认 ✅（2026-11-14）
- DJI GUI = Weston + Embedded Wizard（EW），经 `/etc/disp0_plugins_config.json`
  的 `gui_image_loader_create` 条目加载图像插件 `.so`
- **action-control 的路线已全链路验证**：包装该插件获得 GUI 进程内执行 →
  `EwGuiRegisterUserEvent` 在 `ew_gui_thread` 操作 EW 对象 → 原生设置列表末尾加
  菜单项（P2_Option bit1=主文字 bit4=右箭头）→ 自建原生面板（按钮/中文/触摸/
  二维码），显示验证用 DMA+DRM 图层读取工具离线核验
- **本机 `/usr/bin/dji_gui_on_disp0` SHA-256 = `30eb933b…56db1`，与 action-control
  验证指纹完全一致**——他们的插件代码、字段偏移、工具链对本机原样适用
- 部署：改 `/etc/disp0_plugins_config.json` 的 plugin 指针 + 重启 gui.service；
  回滚 = 恢复配置重启（他们的 installer 已实现 restore）
- 历史坑：一次显示冻结（触发点未定位）→ 他们建了 gui_trial_guard + 显示核验防线，
  沿用

### 下一步（GUI 工程线）
1. 通读 action-control `native/gui/{plugin.c,ui.c}` + `tools/build-gui-plugin.mjs`（Zig 构建）
2. 设计 MagicTimelapse 面板：间隔/时长/格式(RAW)/开始/停止/状态
3. 后端接已验证的 Binder API（Photo 模式 intervalometer = RAW 序列无视频）
4. 先 probe 模式试验，后持久安装；全程用他们的显示验证工具留证
5. 开工前按仓库规则确认是否走 $sectioned-feature-development（跨 GUI/daemon/ABI 多层）

## 9. ✅ 里程碑：40MP RAW 间隔拍摄达成（2026-11-14，零系统修改）

### 最终形态（已实机验收）
- **模式**：Photo（mode_profile=5），advance 子模式，p_storage_format=2（JPEG+RAW），LARGE 4:3
- **产物**：每帧 DNG **7296×5472=39.9MP 全幅**（80.3MB）+ JPG 副产物（2.8MB，3.5%，可事后删除）
- **节拍**：2.0–2.5s 稳定精准；物理地板 ≈1.7s/帧；低于地板时相机**优雅自限不丢帧**（10/10、6/6、6/6 三轮全交付）
- **调度**：绝对时钟 deadline（time.monotonic），busy 跳过不补拍
- **工具**：`.agent-work/tmp/action5-recon/photo_tool.py`（设备 `/data/local/tmp/`）
  - `fmt <n>` 设照片格式｜`cap` 单拍测时｜`seq <n> <interval_s>` 定时序列
- **系统改动**：**零**（capability 实验已回滚，哈希 `b736a0e5…` 与原厂一致）

### 本轮实验结论（全部实测）
| 项 | 结果 |
|---|---|
| 枚举 RAW=16 | `DUSS_MSG_P_STORAGE_FMT_RAW` 存在于协议层（17 值全表：JPEG=1 RNJ=2 RAW=16 TIFF/HEIC/BRAW…）|
| fmt 16 直设 | ❌ -1003：服务端校验拒绝 |
| capability.json 加 RAW + 重启 | ❌ 仍拒（该文件重启不重载）|
| config store 缓存直接改（停服编辑 current 树 camcap hex）| ❌ 仍拒——**校验编译在服务二进制里**，与能力文件无关；已全部回滚 |
| `camcap_photo_timer_interval`（照片档）| 是自拍倒计时（与 camcap_countdown 同值域），**非间隔拍摄**；真间隔引擎只在延时模式（19 档 max255）|
| `picture_format` 结构体 | offset8=size（03=M 04=LARGE）、offset9=aspect（00=4:3 01=16:9）|
| 40MP RAW 写入时序 | capture→文件稳定 ≈1.9s（busy 2ms，写盘 ~1.9s）|

### JPG 副产物清理（可选）
```bash
# 序列结束后删除延时产生的 JPG（DNG 保留）——按本次新增文件名匹配，不误删
adb shell 'cd /mnt/media_rw/emulated/DCIM/DJI_001 && ls -t | head -N ...'  # 或在 photo_tool.py seq 里加 --no-jpg
```
（photo_tool.py 可直接扩展 delete_jpg 选项）

### 相机当前状态
Photo 模式、JPEG+RAW、LARGE 4:3；测试产物 ~30 组文件在 DCIM（约 1.7GB，可在相册删除）；
工具脚本在 /data/local/tmp/（photo_tool/lapse_set/shoot_control/rec_control/lapse_probe）。

## 10. ✅ 里程碑：原生 GUI 面板交付（2026-11-14 晚）

### 功能（全部自动化实测通过）
相机屏原生「设置」列表末尾出现 **「间隔拍摄」** 入口 → 打开面板：
- **间隔 −/+ 阶梯**：2/3/5/10/15/30/60/120/300/600 秒，拍摄中可调（下一帧生效）
- **拍摄开关**：开→daemon 自动切照片模式+JPEG&RAW+LARGE 4:3 并按间隔拍 40MP RAW；关→停止
- **状态行**：拍摄中·已拍 N 张 / 已停止 / 就绪（500ms 刷新）
- **返回**；面板挂 liveview 层，**跨模式转场自动重建驻留**（拍摄期间一直在屏）

### 架构（全部已部署）
```
/data/magicaction5/libmagicaction5_gui.so   GUI 插件（包装 gui_image_loader；指纹闸 30eb933b）
/data/magicaction5/magicaction5.py          daemon（systemd: magicaction5.service，开机自启）
/etc/disp0_plugins_config.json          plugin 指向我们的 .so（备份: /data/local/tmp/*.bak）
/run/magicaction5/{cmd,status.json}       GUI↔daemon 文件协议
/run/magicaction5-gui/{status.json,command,tree.txt}  插件状态+自动化验证通道
```
源码+构建：`gui/`（zig cc 交叉编译，`gui/build.sh`；历史位置 .agent-work/tmp/action5-recon/gui-src/）
截图证据：`.agent-work/action5-archive/evidence/panel-screenshot.png`。

### 验证记录（自动化 tap + DMA 抓屏，未用真手指）
菜单注入（32+1 项）、面板打开、开关启动（5s×3 帧节拍精准）、转场驻留、
**拍摄中调间隔 5→10 即时生效**、停止（frames=4）、返回关闭（closes=1）。
踩坑记录：AOD 息屏会污染抓屏（setprop persist.dji.gst_frwk.debug 0x40000 禁待机）；
面板初版挂设置页被模式切换连坐 → 改挂 liveview + 存活性检测自动重建。

### 待办 / 已知边界
- [x] **用户真手指验收：通过（2026-11-14 15:45，「确实有效了」）**
- [ ] 截图坐标系与场景坐标系存在旋转变换，像素级布局微调待用户反馈
- OTA 升级：GUI 二进制指纹变化 → 插件自禁用（安全回退原厂图像插件）；升级后需重适配
- daemon 删除 JPG 副产物选项（可选，3.5% 开销）

## 11. 参数面板（右侧参数按钮）选项插入 —— 原型达成（2026-11-14 深夜）

用户需求：把「间隔拍摄」放进主页面右侧参数按钮打开的参数面板
（照片/延时模式条目：曝光、白平衡、格式；视频：曝光、白平衡、色彩、影调、增稳场景、图像调节），
第一步先插入一个**无实际效果**的小选项验证可行性。

### 面板结构（全部逆向实测，GUI 二进制 30eb933b…）
```
OsmoApp → MenuLayer → ImageSetting::ImageSettingPage      ← 懒创建（首次打开才实例化）
                        ImageSetting::ImageSettingPannel   ← 面板本体（0x2400+ 大对象）
                          Menu::RoundRectangleComponent    ← 滑入背景板 (336,0,1119,400)
                          ImageSetting::DynamicTextBtn × N ← 条目按钮 160×108 两列网格
                            RoundRect + AdvancedText(标题) + AdvancedText(当前值)
                          ImageSetting::ProSwitchButton    ← 右上 Pro 开关
```
- 条目数随模式：照片 3 / 延时 3（2×2 网格取前 3，**右下空位**）、视频 6（满格 2×3）
- 按钮 = CoreOutline 自动排列；`refreshBtns`（每次 ShowThisPage 必调）先 Remove 其内部
  指针数组（Pannel+0x1f0，计数 +0x2468，上限 16）里的按钮再由 traveImageSet/traveAudioSet 重建
- `HideThisPage` 仅 SetEnabled/Visible(0)；但面板真正关闭是整页从树移除（懒创建对称销毁）
- 触摸：页面级 SimpleTouchHandler **retarget** 机制——接管全部触摸，点击转给页面认识的
  按钮数组，不认识的点击蒸发（外部视图收不到）；滑动 = 关面板手势
- `DynamicTextBtn_OnSetChoiceOption` → 写 +0x170（当前值索引）

### 插入方案（已部署，自动验证通过）
- 仿制条目（Core::Group + 双 Rectangle 边框/底 + 两行 Text）挂 **Pannel 内部**，占右下空位
  (532,228,692,336)——挂内部的好处：面板显隐/销毁全跟随，refreshBtns 不清外部子节点
- 显示条件：Pannel 可见 && 真按钮数 0<n≤4（照片/延时显示；视频 6 满格自动隐藏，防重叠）
- **双布局适配**：UI 随相机姿态横竖切换——横屏 712×400 两列网格（槽位 532,228,692,336）、
  竖屏 400×712 单列（槽位 108,500,380,616），按 Pannel bounds 长宽比自动选择；
  refreshLayout 重排/对象池复用地址 → 每 tick 校正 bounds + 子链存活检查自动重挂
- **子对象必须用相对坐标**（EW 子视图坐标相对父视图原点）——初版写成场景绝对坐标导致
  背景文字全部画出界被裁剪，按钮空壳不可见（树转储只打印 group 节点，已扩展为全子对象）
- **开关切换能力**（2026-11-14 深夜追加）：按钮内嵌 CoreSimpleTouchHandler（四角=按钮
  四边），把事件槽**直写进 handler 对象 +0xc0 偏移**（`HandleEvent` 经 `EwSignal` 调
  handler+0x70/+0xa0/+0xc0 三个槽字段——EW 编译期绑定的属性，运行时可写）。点击 →
  slot → param_btn 值文字「关/开」切换+颜色变化。绕过了页面 retarget 只认自家按钮的
  限制。**实测 3 连 tap = pclicks 3，单次触发精确**（+0xa0 是 press、+0xc0 是
  release/主事件，两个都写会双计）
- 验证矩阵（树转储）：照片 3+1 ✓ / 视频 6 隐藏 ✓ / 回照片恢复 ✓ / 面板开合跟随 ✓ /
  用户视觉验收通过（2026-11-14 深夜「已确认按钮出现」）

### 本轮试错（重要负面结果，防止重走）
1. **ListItem 热区在 MenuLayer/Pannel 上下文不触发**（settings 列表同款机制在参数面板
   失效）——页面 retarget 只认自己管理的按钮；挂 MsgLayer/加 blocker 都无效
2. **真 DynamicTextBtn 插入**（EwNewObjectIndirect new + 填 AdvancedText 文字）：插入成功
   但触发页面重排 → **面板立即自动关闭**，不可用
3. **evdev 注入**：/dev/input/event6/8（fts 触摸屏，Protocol A：X/Y+TOUCH_MAJOR，无
   SLOT/TRACKING_ID）；事件结构 `<qqHHI` 紧凑 24 字节（`qqHiI` 对齐 28 字节会被静默丢弃）。
   注入广播成功但唤不醒 AOD（AOD 退出或需真实输入源）
4. **AOD/息屏污染**：相机 standby → GUI 进 AOD → 合成触摸全被吃 + DMA 抓屏全黑。
   插件新命令 `noaod`（SetVisible(AodPage,0)）可临时藏 AOD 层，但息屏背光仍黑，
   视觉验证需真手指唤醒

### 新增插件命令（/run/magicaction5-gui/command）
`showparam` / `hideparam`（面板 ShowThisPage/HideThisPage，需页面已懒创建）、
`noaod` / `resumeaod`（藏/恢复 AOD 层）、status.json 新字段 `param`/`pclicks`

**📖 复现指南：[早期实现过程](early-implementation.md)**（全过程+命令+方法+踩坑，
从解锁到 GUI 面板的独立复现文档）

### 开关切换 + 真实启停 + 状态持久化（2026-11-14 深夜二期，用户验收通过）
- **daemon 为唯一状态权威**：param 按钮只是它的一个视图——点击发 start_request
  （GUI 线程）→ worker 写 `/run/magicaction5/cmd`（`start` 无参 → daemon 用 config.json
  持久间隔）→ worker 500ms 轮询 daemon status.json → tick 刷新按钮文字/颜色。
  「持久化」因此无需额外存储：面板重开、**gui 重启（daemon 继续拍）**后按钮自动
  显示真实 running 态（实测重启期间 frames 继续增长、恢复后 running=1 同步）
- 按钮三态显示：busy 黄「启动中…/停止中…」→ running 绿「开」/ 灰「关」
- 实测矩阵：点击→拍摄启动（frames 按 3s 节拍）✓ 停止 ✓ 面板重开恢复显示 ✓
  gui 重启中拍摄不断、状态恢复 ✓ busy 防重复点击 ✓
- **原生限制（自动化反复确认）**：拍摄进行中相机锁定参数面板入口——停止走设置
  「间隔拍摄」大面板（挂 liveview 层，拍摄中常驻）
- 踩坑：相机系统时钟比真实慢约 70 分钟（文件名时间戳=相机钟），核对照片按
  mtime/序号，别按文件名时间

## 12. 配置语义 + 原生录制键接管（2026-11-14 深夜三期，用户验收通过）

需求：参数面板开关改为**配置**（非工作状态），启停由**机身录制键**操作。

### 架构（已部署）
- **配置**：`config.json` 增 `enabled`；daemon `enable <0/1>` 命令 + status.json 上报；
  param 按钮点击只切配置（`enable_request` → worker → cmd），三态显示：
  拍摄中(绿) > 配置开(绿) > 关(灰)
- **录制键接管（evdev 旁路，不拦原生）**：daemon 常驻 `key_monitor` 线程监听
  `/dev/input/event0` **KEY_RECORD(0x163)** 按下沿；`enabled=1` 时经 `/run/magicaction5/cmd`
  自发自收启停；`enabled=0` 完全忽略（原生行为不变）。1 秒防抖。
- **首拍语义（`startdelay`）**：录制键触发的 start **首拍延迟一个 interval**——按键时
  原生立刻拍的那张算第 1 张（frames=1 起），间隔拍摄从下一节拍接续。GUI 开关路径
  仍是立即首拍。**已知并接受的副作用**：停止那次按键原生也会多拍一张（用户拍板保留）。

### 关键发现（本轮最大认知修正）
- **主取景 UI 是 WebView**（DjiWebView2:: 命名空间，DjiWebView2::Image/Frame 渲染取景
  与按钮列），`MenuLayer` 仅在菜单类页面（参数面板/设置）出现；
  **CameraCtrlPage 在本固件不显示** → `OnPressSnapshot` slot 置换 hook 永不触发
  （代码保留在 gui/ui.c，若未来界面出现则自动生效）
- 录制键 = gpio-keys `/dev/input/event0` code **0x163 (KEY_RECORD)**——由 daemon
  keys.log 学习器实测捕获（`/data/magicaction5/keys.log` 记录全部 EV_KEY 按下沿）
- AOD/息屏快拍：黑屏按录制键由固件直接拍照（不经过 GUI），亮屏按键走 WebView 原生
- evdev 事件结构：紧凑 `<qqHHI` 24 字节；**evdev 注入广播成功也唤不醒 AOD**（只认真
  实输入）；busybox dmesg 无 -w

### 踩坑（时序类）
- **adb shell 的 `>` 重定向非原子**：`echo stop; echo enable 0` 连发会互相覆盖丢命令
  （stop 丢失导致拍摄遗留 2 分钟）——多条 cmd 之间必须 sleep 或逐条确认
- python `struct.Struct` 无 `.data` 属性（unpack_from 应直接用方法）——监听线程静默
  空转报错，按键事件全丢；先看日志再怀疑硬件

## 13. 主页面倒计时角标（2026-11-14 深夜四期，用户验收通过）

需求：拍摄时在主页面（取景界面）显示到下一张的倒计时。

### 实现（已部署）
- **叠加而非改 WebView**：主取景 UI 是 WebView（§12 发现），改其内容不可行；改为在
  **LiveviewLayer 叠原生 EW 角标**（半透明黑条 0x80101010 + 绿字），位于右上
  (width-168,68,width-8,124)，拍摄运行时创建/停止即撤，跟随 liveview 层重建
- **倒计时链路**：daemon status.json 增 `next_in`（距下一拍秒数，**相对值**——两进程
  CLOCK_MONOTONIC 基准在休眠后存在偏差，绝对时间戳不可用）；running 时 0.25s 高频写
  （每拍后立即写）；GUI worker 500ms 轮询读到后 `本地now + next_in` 换算绝对时刻，
  tick 每帧本地倒数
- **显示节拍**：`下一张 10s → 2s` → `拍摄中…`（最后 1 秒并入 + 写盘 ~1.9s ≈ 3s）→ 新一轮
- status.json 新增诊断字段 `nextus`（worker 换算后的微秒时刻）

### 本轮三个 bug 的教训（全是显示数值错误类）
1. **`static int now_us()` 返回类型**：monotonic 微秒 ~6.4e9 溢出 int32 → 倒计时显示
   4304 这种大数——**两进程时钟基准差是错觉，先查自己的类型截断**
2. 相对基准转换前的第一版用绝对 `next_at`，被上一条 bug 掩盖成「基准差 4304s」
3. 写盘期间 daemon 周期写出负值/微小正值 next_in → 屏幕在「拍摄中」/「下一张 1s」
   间闪烁——最后 1 秒并入「拍摄中…」后节拍流畅

### 运维注意（本轮实际发生）
- **照片格式被原生切走 → 启动失败**：用户在参数面板把格式切成纯 JPEG 后
  `camera_set_picture_storage_format(2)` 恒 -1003（重试 3 次无用，与顺序/尺寸无关）；
  恢复 = 用户在参数面板把格式切回 RAW+JPEG。daemon 已带 3 次重试 + 明确失败文案
- prepare 失败时 daemon 写 state 文案到 status.json，GUI 大面板可见

### 回滚

此时的实验回退只恢复后屏。当前由[应用层回退](../../deployment/README.md#应用层回退)恢复两块屏的原厂配置并停用附加功能。

## 14. 选项仅普通拍照模式显示——档位门控（2026-11-14 五期，用户验收通过）

需求：「间隔拍摄」选项只在**普通拍照模式**的参数面板出现，其他模式（延时/视频/慢动作
等）一律隐藏。

### 关键判断：面板结构无法区分照片/延时
照片与延时模式的参数面板**完全同构**——同样 3 个 DynamicTextBtn（曝光/白平衡/格式）、
同样槽位、同样 ProSwitchButton，EW 树层面无任何可判特征。必须拿**系统档位**信号：
`camera_get_mode_profile`（daemon 已有该 binder 通道，`PHOTO_NORMAL` 实测 = 5，
见 capability.json `DUSS_MSG_MODE_PROFILE_*` 枚举；照片/延时/视频/慢动作各是不同值，
本轮实测轨迹 5→1→40→52→2→5 与手动切档一一对应）。

### 实现（已部署；§17 修订：空闲常连引发关机回归，已改为按需一次性查询）
- **daemon**：空闲也保持 camera 连接（stop 不再 close——多客户端本就与原生共存），
  每 0.5s 轮询档位；status.json 新增 `"profile"`（5=普通拍照，-1=连接失效/未知），
  档位变化写日志（`profile A -> B`，验收对账就靠它）；连接断开静默重连（2s 节流，
  连接失败不刷状态文案）；空闲状态写入节拍 1s→0.5s
- **GUI**：worker 解析 profile → `ml_status.photo_mode`（==5 才 1）；`inspect_param`
  显示条件改为 `面板可见 && 真按钮 0<n≤4 && photo_mode`。daemon 不在/档位未知 →
  隐藏（保守）。gui status.json 新增诊断字段 `photo`
- 切档 → 按钮显隐全链路延迟 ≤ ~1.5s（daemon 轮询+写状态 0.5s + worker 读 0.5s）

### 顺带修复的两个预存 bug
1. **gui 重启静默关配置**：`enable_request` 零初始化=0 是合法值（关），worker 启动即
   向 daemon 发一条 `enable 0`，把用户持久化的 enabled 清掉（本次部署日志抓到现行）。
   修复：attach 时哨兵初始化为 -1
2. **deploy.sh 只 `enable --now`**：不会重启已在运行的 daemon → 推了新代码跑的还是旧
   进程。修复：改 `systemctl restart`

### 验收（用户 2026-11-14 「全部符合」+「已经确认照片模式选项恢复」）
① 照片模式显示 ② 延时隐藏 ③ 视频隐藏 ④ 切回照片恢复；daemon 日志轨迹
`5→1→40→52→2→5` 与操作序列吻合，终态 `profile:5, photo:1, param:1`。

## 15. 间隔选择——仿白平衡交互演进（2026-11-14 六期，用户验收通过）

需求：模仿原生白平衡调节做间隔选择；最短 5s，7 档：**5/10/20/30/60/120/240s**。

### 原生 WBPage 结构（用户真手指打开 + 树转储实测，逆向资产）
点参数面板「白平衡」→ MenuLayer 下新增**整页** `ImageSetting::WBPage`（与
ImageSettingPage 同级）：顶部 MiniStatusWin ×2、中部 SmartList ×2 叠放（M/AWB
切换显隐，VerticalList 73px 行 + SlideTouchHandlerEx 拖动 + 渐变遮罩 + 中央大字）、
底部 SimpleSwitchButton「M|AWB」(16,304,348,384) + NormalButton「确定」
(364,304,696,384)。**合成触摸点不开原生按钮**（retarget 只认真输入路径），结构
抓取靠用户真手指保持界面打开。

### 演进：整页选择器（已撤销）→ 参数面板循环切换条（最终形态）
- 第一版（`c55c9a0`）：设置面板间隔行点击弹全屏选择页（仿 WBPage 布局，7 值平铺
  点选+取消/确定）。用户验收后改需求：**选择器搬进参数面板、单击循环、不要二级界面**
- 最终形态：参数面板「间隔拍摄」开关按钮**下方**加横向「间隔时间」条
  （横屏 (356,344,692,396) 跨两列、竖屏 (108,628,380,692)），左白标题右绿当前值，
  **单击循环 5→10→…→240→回 5**，即时生效并持久化；设置面板的间隔数值行同样改为
  单击循环。间隔阶梯 `{2,3,5,10,15,30,60,120,300,600}` → `{5,10,20,30,60,120,240}`

### 实现要点（gui/ui.c）
- 间隔条与开关同款仿制（Core::Group + 双 Rectangle + 内嵌 SimpleTouchHandler 直写
  +0xc0 事件槽），挂 Pannel 内、生命周期/显隐/槽位校正与开关完全共用
  （`make_param_strip`/`drop_param_button`/`inspect_param` 统一管理）
- `cycle_interval()`：下标 +1 取模 → 立即上屏（strip+面板行）→ `interval_request`
  交 worker 发 daemon
- **同步竞态教训（本轮 bug 修复）**：daemon 状态滞后请求 ~1s，期间若按 daemon 旧值
  回同步下标，显示会「新值→旧值→新值」回跳两跳（用户实测抓到）。修复 = **ack 锁**：
  本地请求置 `param_iv_acked=0`，仅当 daemon 间隔 == 本地下标值才解锁；解锁稳态下
  daemon 值变化（外部改动/GUI 重启初始化）才回写下标。`!interval_request` 判断不够
  （worker 发完即清零，daemon 状态还没跟上）

### 验证
- 用户实测：间隔条单击循环 ✓、回跳修复后「没问题」✓（其间手点 10 次循环+持久化正常）
- 采样验证：点击后 `interval_idx` 1→2 单调跳变后稳定，无回跳；240→5 回卷 ✓
- daemon 外部直设 60 → GUI 稳态回同步 idx=4 ✓；60s 档实拍文件间隔分秒不差（见上轮）
- gui 命令文件必须**带换行**（`echo -n` 的命令被 strcmp("…\n") 静默吞掉，本轮踩坑）

## 16. 撤销设置列表入口（2026-11-14 七期，用户验收通过）

用户定向：删掉设置页底部的「间隔拍摄」条目，只留参数面板入口。

- 删除 `menu_load`/`open_slot`/`detach_menu` 与设置页 hook/列表 count+1 注入，
  `settings`/`original_load` 静态量随之移除；`inspect_menu` 只剩**快门接管 hook**
  与控制页探测（shutter 接管不受影响）
- 间隔拍摄面板（间隔行循环/启停开关/状态/返回）代码保留，用户 UI 不再可达，
  仅经调试命令 `panel`（/run/magicaction5-gui/command）打开——保留调试通道
- `menu_attached`/`entries`/`menu_loads`/`native_items` 状态字段保留恒 0（上报
  格式不动，试跑工具兼容）；`entry` 命令成空操作
- EW ABI 符号（list_* / native_load 等）解析保留未用——偏移资产，后续复用

验收：用户确认设置无该条目、参数面板两控件照常、快门启停正常（2026-11-14）。

## 17. 电源关机回归与自启兜底（2026-11-14 八期，用户验收通过）

症状：长按电源出现 DJI 变暗关机动画后又回到拍摄页。连带发现 daemon 开机不自启。

### 定性与根因
- uptime 连续、dmesg 无任何 PM/poweroff 记录、GUI 全程 `in system shutdown progress:
  false`——**关机在用户态被逆转，内核从未下电**
- 中止签名（dmesg）：按键后 `cam_sensor_stream_off` → **0.12s 后** `CAM_START_DEV
  Success` → `CamDev1st liveview frame is ready`（伴随 `Hibernation: Sensor Start`
  boot marker）——相机栈在关机收纳瞬间被整体重新拉起
- 根因 = §14 引入的空闲常态 dcam 连接 + 0.5s 档位轮询：相机服务关机收纳时发现仍有
  活跃客户端/请求，重新初始化相机栈，关机管理放弃。隔离验证：`systemctl stop
  magicaction5` 后关机真实完成（adb 设备消失、重开机 uptime 清零）

### 修复：空闲零 dcam + 档位按需一次性查询
- **daemon**：删除空闲常态连接与档位轮询；`stop` 即 `cam.close()`；新增 `profile`
  指令 = 一次性短连接（connect → `camera_get_mode_profile` → close），实读时刻写入
  `profile_at`（monotonic 秒）
- **GUI**（`inspect_param`）：面板打开瞬间发 `profile` 请求；**只采纳
  `profile_at` > 请求时刻的数据**（两进程 CLOCK_MONOTONIC 同基准），面板关闭即清零
  photo_mode——陈旧档位绝不在他档面板闪现；1.5s 无响应重发。门控时延由近乎即时变为
  面板打开后 ~0.5–1.5s（首次打开可感知，用户接受）
- 本轮顺带验证：EW 树在照片/视频/延时档间**仅 liveview 画幅不同**（4:3 vs 16:9），
  档位 UI 全在 WebView 层——树内档位签名确认不可行（§14 判断仍成立）

### 自启发现与兜底
- 现象：`systemctl enable` + wants 软链齐全，unit 开机从不启动（`ConditionResult=no`）；
  最小 oneshot 测试 unit 同样不起 → 系统级问题，非本 unit 特有
- 根因：`/etc` 是 **automount overlay**（`overlay on /etc ... lowerdir=/etc,
  upperdir=/overlay/etc, x-systemd.automount`）——开机 systemd 扫描 unit/wants 时
  只见只读底层（原厂 unit），运行期写入上层的 unit 永远错过 boot-time wants 处理；
  运行期 `systemctl start` 正常（overlay 已挂载）
- 兜底：GUI 插件 worker 首轮幂等 `systemctl start magicaction5.service`（GUI 每次必起，
  插件经 /data + overlay 层 `/etc/disp0_plugins_config.json` 加载，跨重启可靠）。
  真冷启动验证：开机日志出现全新 `daemon start` 行（休眠 resume 不会重跑 main，
  证明是新拉起的进程）

### 操作语义与证据修正
- 短按电源 = 熄屏待机；**待机中长按不关机**，须先短按唤醒回拍摄页再长按。
- USB 下仅显示充电图标/动画，不等于再次完整开机；也不能以 ADB 消失证明关机完成。
  先前把“约10秒自启”称为 MCU/USB 固有行为的判断已撤回，见下文实测修正。
- 拍摄进行中长按关机未专门处理；本次最终关机验收均在停止拍摄、保存完成后进行。

### 当时验收（2026-11-14 用户确认）
① 拍照档面板选项正常 ② 视频档门控隐藏 ③ 快门接管启停实测（frames=1）
④ 当时以 ADB 消失和重开机 uptime 清零判断关机 ⑤ 新启动 daemon 自动拉起
⑥ enabled=1 跨重启保留。**其中④证据不足，不能据此声称关机保持已通过**；最终关机
保持结论以 2026-11-15 的双供电60秒观察、断电重开及日志对照为准。

## 18. 关机自动重启与整体回退的历史记录（2026-11-14；原根因判断已更正）

§17 修复后仍观察到约10秒自动重启。当时用户要求保存成果并恢复官方状态；回退执行
及用户当时的正常启动/关机观察保留，但不能把多项同时回退的结果单独归因于 ABL。

### 当时证据的边界
- PMIC PON 的 `PS_HOLD / HARD_RESET` 和新 boot 会话只能说明存在重启，不能定位
  哪层请求重启，更不能据此认定工程 ABL 自带定时器。
- ADB 掉线可以发生在关机准备的 USB 组合切换，早于最终低功耗状态；“ADB 消失”不是
  断电或关机保持证明。
- 同期还回滚了 GUI/daemon、锁状态并重新上电。先前“与所有用户态因素无关”和
  “工程 ABL 必然带回自启副作用”的断言均撤回，不倒推当时未测到的属性值。

### 当时处置与终态
- 代码保存于 `ad91118`；设备工件、EDL 工具和本机/外置盘双备份均已保存并校验。
- [回退脚本](../../../deploy/rollback.sh) 恢复原厂插件配置并停用 daemon；原始 ABL/devinfo
  写后逐字节回读通过。2026-11-14 当时设备回到全原厂、MagicAction5 停用。
- **2026-11-15 后续单变量对照证明原厂 ABL 也会复现；清理禁止待机调试位后，工程态
  和 production 均通过关机保持。最新设备不是上述全原厂终态，详见下节。**

## 持久调试位清理与原厂引导保留 MagicAction5（2026-11-15，用户验收通过）

### 确认的直接机制与配置来源

此前为防 AOD 干扰截图，曾设置 `persist.dji.gst_frwk.debug=0x40000`，用于禁止相机待机。
**这是持久调试设置，不是 MagicAction5 日常运行条件；不能在截图后遗留。**

本次真实 blackbox 日志把机制串起来（以下时刻为相机日志时间）：
- 原厂 `production / secure_debug=0` 下，13:03:34.689 请求 S3 并启动 force timer；
- 相机框架打印 `enable_debug_disable_standby for test, dont control display`，
  `OV50H40` 锁未释放；
- 13:03:44.689 恰好10秒后 force timer 超时，SysMode 主动执行 `Do system reboot`。
  功能设关、不打开参数面板也能复现；这不是已断电后被 ABL 定时拉起。
- 原厂库经 `property_get` / `strtol` 将该属性写入 `g_frwk_debug_android_prop`；
  bit18（`0x40000`）置位时跳过待机处理。反汇编和 ELF 重定位均核对了同一全局。

### 最小修正（不改功能代码）

临时工程 ADB 实时读到的值确为 `0x40000`。记录原值后仅清除该位，计算
`new = old & ~0x40000`，本机得到 `0x0`；其余位保留。完整重启后回读仍为0。
没有修改 [daemon](../../../daemon/magicaction5.py)、[GUI 功能源码](../../../gui/plugin.c)、PMIC或看门狗；
**清位对照期间** devinfo 一直保持1/1，未再次改变。也没有增加开机强制改属性的常驻修复进程。

清理后的系统日志有正证据：`OV50H40` 释放、`global_lock[2]=0`、正常 `Do system suspend`
并停止 force timer；对应清理后窗口不再走强制重启分支。不能把旧日志中此前启动的
调试消息与新启动混为一谈。

### 用户最终验收与设备终态

- 恢复本机原始活动 B 槽 ABL，写后回读精确匹配；**devinfo 仍1/1，未 relock**。
  这不是全原厂状态，不把未测试的恢复锁状态算作通过。
- 普通文件传输取回新的 production/debug0 启动记录，直接记录调试属性0；
  拔掉 USB 和电池后重开，又得到不同的新 boot_id、`vbat_mode`、production/debug0/属性0。
- MagicAction5 入口和“开 / 20秒”自动保留；生产模式最终短测新增8对 JPG/DNG，
  JPG 为7296×5472，稳态文件名时间间隔连续20秒。原生首拍过渡21秒、停拍额外照片
  仍保留，不把首尾过渡冒充严格定时帧。
- 用户确认：停止拍摄后，USB仅充电及纯电池下关机均至少60秒不自启；物理断电后
  再开机，入口与开关/间隔保留。USB仅显示充电图标不算完整自启。
- 当前是**原厂 ABL + production + MagicAction5**；常规 USB ADB 不枚举相机。
  不需要为日常功能常驻工程引导；维护时仍需合法临时访问和逐笔写入授权。
- 功能代码未改；仅保留少量一次性启动取证脚本/文本及测试照片。原始日志可能含
  机身身份，不随照片公开分享。本轮未做长时间耐久、功耗测量或拍摄进行中关机测试。

## 5. 经验与坑

- `/etc` 为 automount overlay：上层 unit 的 boot 扫描时序不能靠 enable 推定；本机
  已验证的 GUI 加载链可幂等拉起 daemon（§17）。
- 截图调试属性须记录原值并及时恢复；**禁止把禁待机位作为安装或日常使用步骤**。
- 短按电源是待机；关机从唤醒拍摄页长按验证。ADB 消失与 USB 充电图标都不能单独
  证明最终电源状态，纯电池与 USB 场景须分别观察。
- 相机默认自动关机会杀 ADB——已设「从不」（2026-11-14）。
- 2026-12-14 记录的快拍离线现象，已用次日原厂日志和固件核实，见[快拍恢复与休眠](../../device/snapshot-recovery.md)。
  自动化期间的意外录像按[快拍会话操作纪律](../../device/safety.md#快拍会话)立即停录并报告。
- `nm -D` 看导出：客户端库 getter 命名 `camera_get_*`，无 `camera_set_*` 格式类。
- map2code 的 strcmp 链顺序 ≠ 枚举数值顺序，必须回读 rodata 字符串地址严格对应。
