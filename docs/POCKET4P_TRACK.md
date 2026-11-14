# Pocket 4P（HG224）轨道计划

## 0. 定位与战略

【当前主线】轨道 B（2026-10-04 起，Action 5 等待工程线期间）。与轨道 A（Action 5 Pro root + 原厂 API 复用）**路径完全不同**：Pocket 4P 没有任何公开 root 通道，社区成果集中在外部协议层。

**主线：取得运行时代码执行 / shell / root（P0）。固件逆向降级为情报支线（P1）——服务于找入口和未来 ABI/Hook，不再把「先解出完整固件」当前置条件。**

理由：固件包加密保护的是 at-rest 的 update package；设备运行时代码必然以可执行形式存在。root 之后可直接 pull 运行时明文（ELF/.so/配置/camera service），STUE 届时可能不再重要（或成为最佳新观察点：hook updater 看 plaintext 何时出现）。

加功能的最终形态（与轨道 A 同哲学）：**stock boot chain + stock OS + stock camera stack 之上跑我们的 daemon/plugin**（"Pocket 4P Magic Lantern"），不做自定义固件重打包。

```text
层级                        公开状态（2026-10-03 核实）
─────────────────────────────────────────────────────
BLE 发现/配对/WiFi 凭据      已逆（osmosis，真机验证）
DUML 数据链路 / 媒体传输     已逆（osmosis MEDIA_PROTOCOL.md）
拍摄控制/云台/曝光           已逆（OpenPocketCine，4P 主测试机）
固件包获取（OTA 直链）       ✅ 本项目打通（mitmproxy）
固件容器解析（IM*H/tar）     ✅ 本项目打通
固件 payload 解密            ❌ STUE 家族加密（2026 全系，无已验证密钥）
Linux shell / root           未找到任何公开成果
UART / 工厂测试点            未找到
Bootloader / EDL             未找到（QCA2541/2551 丝印不证明支持 9008）
```

## 1. 已固化事实（本地实测 + 已核实来源）

### 固件包（2026-10-03 抓取）

- 抓到的是 **HG224 `0802` 模块**：`hg224_0802_v10.02.01.14_20260921.pro.fw.sig`，972MB，
  SHA-256 `6b8f7743e07f65da54cac79548ba478a31ea47e5e46b00c314636a5cfd269668`
- **版本双域已证实**（AeroTab Lito 1 对照：整机 01.00.0300 / 0802 模块 v10.00.07.29）：
  `10.02.01.14` 是 0802 模块版本；整机 firmware 版本（社区报告 V01.01.7131 一类）是另一套编号，
  **需要从 cfg.sig / update manifest 建立映射，暂不下结论**
- 容器：IM*H，pkg_format=2018；单一 chunk `0802`（type E4，无压缩），**enc_key=STUE**，熵 8.000
- `scramble_key_encrypted`（16B）已存档于 `unpack1/hg224_mod_head.ini`
- **STUE 是 DJI 2026 新一代全系加密家族**（AeroTab：Lito 1/wa152 除明文 cfg 外全模块 STUE，
  scheme-only 无已验证密钥）——破局不指望「搜到密钥」，历史上 PUEK 来自内部刷机工具白盒提取，
  新一代密钥可能 TEE 派生、host 端永无裸 key

### librclone（明文突破口，已解出并初步逆向）

- 云相册镜像 `librclone_01.01.09.12.img` 的 IM*H 容器 **enc_key 为空** → 明文
  `rclone_mod_RCLN.bin`：**DJI fork 的 rclone v1.71.1（upstream e51a70959c1e + dirty 修改）**，
  Go 1.26.0，2026-09-20 构建，ARM64，以 **librclone 共享库**形态被 DJI 服务 **CGO dlopen**（同进程调用）
- DJI 定制内容（`backend/skyalbum`、`backend/baidupan`、`netdisk huawei`）：
  - **SkyAlbum = DJI 自有云相册**，控制面 **`https://aura.dji.com`**；设备身份持久化（deviceName/SN）、
    apiSign 会话签名、断点续传、**DNG raw 上传**（"expected dng file as raw photo origin"）
  - 百度网盘（open.xpan API，含 OAuth ClientId 类型）、华为网盘（cloud OAuth）
  - rclone **rc HTTP API**（默认 :5572）与 **serve nfs** 能力编译在内（是否启用未知）
- 详见 `.agent-work/reference/STEP1_READING_NOTES.md`

## 2. rclone 入手评估（对「能否借 rclone 拿权限」的回答）

rclone 不是已知 root 漏洞，但是**运行时攻击面侦察的第一目标**：

1. **rc API 路径**（最有价值）：若设备端启用 rc 且绑定到相机 AP 可达地址 →
   `operations/*` 对 `local:` 后端 = **以宿主服务身份任意文件读写** + `core/command` →
   权限提升材料（覆盖被更高权限执行的文件 / 直接读敏感配置）。rc 是否启用/端口/绑定/鉴权全部是
   运行时问题，一次相机 AP 端口普查即可回答。
2. **解析面路径**（research 级）：skyalbum/baidupan/huawei 后端解析服务器响应；Go 默认信任系统 CA，
   若相机 OS 无证书固定，相机 AP 内 MITM + 自签 CA → 恶意"服务器响应" → 服务进程内内存破坏
   （CGO 部分扩大面）。
3. **情报路径**（已兑现）：aura.dji.com 控制面、签名方案、设备身份、云上传架构全部明文可读。

## 3. 工作树

```text
P0 — Runtime access（主线）
├─ USB 枚举普查（各开关机/按键组合下 lsusb/system_profiler，找隐藏 interface class ff）
├─ 相机 AP 端口普查（重点 :5572 rc、NFS 2049、osmosis 已知 DUML 9004/HTTP 33333）
├─ rclone rc 可达性测试（若开放：local: 读写 → privesc 评估）
├─ DUML 诊断/服务命名空间 survey（抓 Mimo 建立合法命令集，找信息泄漏；禁止 brute-force）
└─ 更新传输观察（Mimo 刷机时相机侧的接收端口/协议）

P1 — Firmware intelligence（支线）
├─ 保存已抓 0802 包；下次 Mimo 更新时补抓完整模块集（dji_system.tar / cfg.sig[明文] / manifest）
├─ 建 product-version ↔ module-version 映射
├─ 对照 hg214（Pocket 4）确认同密钥族
├─ 监控社区新密钥/工具（o-gs issues、AeroTab、4PDA、XDA）
└─ rclone fork 全量逆向（aura.dji.com 协议、签名算法、OAuth client_id）

P2 — Once code execution exists（拿到执行后）
├─ 文件系统/进程/服务清点 → pull 原生二进制 → 定位 camera stack → IPC 映射
├─ hook updater 观察 STUE plaintext 出现点（/proc/$PID/mem、block dump）
└─ 非持久化相机控制原型

P3 — Feature framework（远期）
└─ daemon / fingerprint gate / camera API wrapper / GUI / failsafe（结构同轨道 A）
```

## 4. 运营规则

- **版本冻结**：逆向优先期间暂不升级 4P 固件（旧固件是潜在 exploit 载体，DJI 无降级路径）；
  Mimo 提示更新时**只抓包存档不安装**（URL 有时效，这是模块连续性的唯一保障）。
- 现阶段全部操作离线或对自有设备的只读侦察（H0/H1），不刷机不拆机；未来设备端操作套用
  research.md 第 3 节 H0–H3 等级制。
- DJI 私有 binary 只存 `.agent-work/`，公开产出只含 hash/符号/逆向笔记。
- 本轨道让位轨道 A，在等待窗口期（W232 海运等）推进。

## 5. P0 USB 普查结果（2026-10-03 实测，全部完成）

三种 USB 模式枚举（VID 均 `0x2CA3`，序列号报占位符 `123456789ABCDEF`）：

| 模式 | PID | 暴露内容 |
|---|---|---|
| USB 传输 | 0x0020 (class 0) | 纯 MSC：SD 卡 exFAT 挂载（DCIM + MISC：PP-041.db 索引 + THM/IDX） |
| 网络摄像头 | 0x0023 (class EF) | 标准 UVC+UAC（VC/VS/AC/AS×2），无 vendor 接口；XU 待查 |
| **仅充电** | 0x0020 (class EF) | **9 接口服务复合设备**（见下） |

「仅充电」模式实际是服务模式：IF0/1 RNDIS 网络、IF2 MSC、**IF3–7 五个 vendor bulk（FF/43）**、
IF8 MSC+UAS。macOS 不认 RNDIS 所以此前看起来"什么都没有"。

### ✅ 重大突破：USB 有线 DUML 通道（P0 核心成果）

- **IF4（EP OUT 0x04 / IN 0x85）为双向 DUML 通道**：libusb 直接收发，无需 WiFi/BLE/Mimo
- 帧格式 = osmosis/OpenPocketCine 的 DUML v1（SOF 0x55、CRC8 init 0x77 poly 0x8C、CRC16 init 0x3692 poly 0x8408）
- `DeviceInfo (0x00/0x81)` 请求得到应答，payload 含 ASCII **`hg224`**（平台 ID 在协议层确认）
- 相机把 USB 主机地址记为 `0x2a`；通道上有持续推送：`0x02/0xDC StoragePerStore`（~2Hz）、
  未知 `0x00/0xF1` 心跳（sender 0x04 ×2 实例）；seq 计数跨连接连续（会话长驻）
- IF3/5/6/7 发 GetVersion 超时（可能是媒体/专有流，需会话协商后才有响应）
- 探测脚本存档：`usb-survey/duml_probe.py`、`duml_session.py`、`usbdump4.py`（uv venv + pyusb）

### P0 后续（新路径）

1. 用 osmosis/OpenPocketCine 命令字典经 USB 通道做**只读设置面 survey**
   （camcap_photo_size / photo_storage_format / timelapse 参数等 53 个订阅名 = 现成字典）
2. `0x53/0x10 SessionWake` + `0x00/0x99 Subscribe` 建立完整会话，解锁设置读回
3. UVC-XU GUID 检查（切回网络摄像头模式后跑 usbdump 即可）
4. RNDIS（IF0/1）：macOS 无原生驱动；若需要 IP 层，可考虑 Linux 盒子或用户态实现——
   目前有 DUML 直连，优先级降低

### 会话层探测记录（2026-10-03 深夜，相机重启后）

- 注册(0x00/0x88→0x28)、订阅(0x00/0x99→0x28，含文档逐字节原帧)、参数GET(0x02/0x8e→0x01)
  **均无应答**；对相机 0x00/0x81 重传回 ACK(flags 0xC0) 不止住；UDP-datalink 包装握手（裸/8B包装）无响应
- 现象与 osmosis 警告吻合：「Pocket 4/3 会保持上次连接的会话，查询永不回应；需重握手或重启」
  ——怀疑我们最初的探针（receiver=0x01 + flags 0x40 的非规格 DeviceInfo）把会话管理器卡住
- 通道持续活跃：0x02/0xDC(~2.5Hz) + 0x00/0xF1 心跳×2(~1Hz) + 0x00/0x81 重传(~1Hz)，全部只走 IF4
- 下次开机计划（正确首接触序列，不发杂散探针）：
  ① SessionWake 0x53/0x10 → receiver 0x1C（OpenPocketCine BLE 流程第一步，USB 未试过）
  ② DeviceInfo 0x00/0x81 → receiver 0x48, flags 0x80, seq 0xa000（文档原样）
  ③ Register 0x00/0x88 → 0x28（文档原帧）
  ④ Subscribe cam_status（文档原帧）→ 逐步扩展到 camcap_photo_size 等
- 若①-④仍无响应：考虑 IF4 之外的控制通道假设已被否定（5 端点同听实验），转而
  对照 Mimo iPad 版的有线会话（它就是官方 USB 客户端）抓它的首接触序列——需先解决
  macOS 上拦截 USB bulk 的手段（USB 协议分析仪或 Linux + usbmon）

### 会话僵死状态记录（2026-10-03 深夜续）

重启后完整首接触序列（SessionWake/0x53-10 唤醒/DeviceInfo/Register/Subscribe 全部文档原帧）仍无应答；
sender=0x2a 变体、seq 匹配 ACK(0xC0)、甚至最初成功过的 GetVersion 原样重放全部无应答。
0x00/0x81 重传从开机即存在（~1Hz→0x2a），确认僵尸客户端状态**跨电源循环持久**。

已排除：Mac 上无 Mimo 进程；5 端点同听无隐藏通道；sender/flags/seq/包装各变体无效。

关键时间线：最初应答正常的那次探测发生在「网络摄像头→仅充电」模式切换（USB 重新枚举）之后。
两个待验证假设：
  A. 会话管理器只在 USB 重新枚举后的窗口期接受新客户端 → 模式循环后立即正确首接触
  B. 需要真实 Mimo 会话来清除/替换僵尸客户端记录 → 手机 Mimo 正常连一次再试 USB

### RNDIS 探测结果（2026-10-04 凌晨）

- ✅ RNDIS **控制面**完全工作：INIT/SET(包过滤器)/QUERY(MAC=f6:81:48:b9:f5:44) 全部成功；
  注意该设备**不发中断通知**，响应需轮询 GET_ENCAPSULATED_RESPONSE（rndis_ctrl 0xA1/1）
- ❌ RNDIS **数据面**沉默：DHCPDISCOVER（修正包结构后）与 ARP×6 全部无响应；
  bulk OUT 写入在 USB 层被接受但相机侧无 IP 应答
- ❶ **修正早前结论**：IF4 并非双向命令通道——回看时间线，最初所谓「应答」与 1Hz 周期
  DeviceInfo 广播时间重合，raw DUML 命令很可能**从未被接收过**。IF4 = 相机→主机遥测流。
- ❷ 模式循环（假设A）无效：拔线重插重选模式后行为完全相同，僵尸状态跨电源与重枚举持久

### 当前模型与下一步

模型：USB 服务面（命令注入 + IP 栈）被某个未知的「会话建立」动作门控——
Mimo 作为参考客户端知道怎么做，我们不知道。IF4 遥测和 RNDIS 控制面是无门控的。

**【已被 BLE 突破取代，降为 P2 备选】Windows ARM 虚拟机参照系**
  1. UTM（免费）装 Windows 11 ARM 评估版，USB 直通相机（仅充电模式）
  2. 装 Windows 版 Mimo（RNDIS 参照客户端）+ Wireshark/npcap
  3. 让 Mimo 真实连接一次，完整抓下首接触序列（RNDIS 帧级 + NDIS 网卡级）
  4. 对照回放 → 拿到门控序列与真实命令通道
备选：Linux 盒子 + usbmon（如用户有树莓派）；手机 Mimo 走一次正常连接（旧假设B，已降级）

## 6. 2026-10-04 凌晨：帧构造 bug 根因修复 + BLE 控制通道全线打通

### 根因（影响此前所有实验）
DUML 帧长度字段写错：应为 `len = 13 + payload`（含 CRC16 的完整帧长），我写成 `11 + payload`。
**此前 USB/BLE 发出的每一帧都是畸形的，被相机静默丢弃**——「僵尸会话」「门控」等中间结论
中「命令从未被处理」的部分由此解释；帧构造器已通过文档已知好帧逐字节自检（Register/Subscribe 双 PASS）。
教训已立：**新协议实现必须先对已知样例做逐字节自检再上设备**。

### ✅ BLE 控制通道（Mac 蓝牙 + bleak）——已验证全通
- GATT: 服务 fff0，写命令→fff5（Write-Without-Response），通知←fff4；**msgid 字段为大端**
- 流程（全部实测通过）：arm pairing(fff4←[01 00]) → SetPairingPIN 0x07/0x45（payload=packString(identifier)+packString("osmo")，
  identifier="284ae5b8d76b3375a04a6417ad71bea3"）→ 相机弹屏确认 → 0x07/0x46 请求→回 ACK(0xC0,[00])
  → GetWifiSsid 0x07/0x07 / GetWifiPassword 0x07/0x0E（payload 空，回包 [status][len][utf8]）
- 配对持久：此后 0x07/0x45 直接回 `00 01`（已配对快速路径），**无需再按相机屏幕**
- sessionWake 0x00/0x2b[04 00]→0xF0 应答；0x53/0x10→0x1C 应答 `01 00 00 00`（AP 唤醒）
- WiFi 凭据实测可读：SSID=OsmoPocket4P-XXXX / 12 位密码
- 遗留：BLE 上 Register+Subscribe(0x00/0x99) 未收到参数推送（0/10）——下一步排查
  （可能：注册 ACK 未确认、订阅推送需 datalink、beat 时序；脚本 ble_survey.py 待修）

### USB IF4 最终结论
修复帧后复测（Ubuntu + pyusb + udev 0666 权限）：裸 DUML / UDP-datalink 包装（裸、8B 头、
包装 Register）四种变体全部零响应。**IF4 bulk OUT 不是命令入口**（或需未知前置）。
USB 命令通道降为 P2（需真实客户端 USB 流量分析，如 Windows VM / Android+usbmon）。
IF4 IN = 遥测流（0x02/0xDC、0x00/0xF1×2、0x00/0x81 广播 ~1Hz）。

### 环境（已就绪）
- Mac：`.venv-mac`(bleak) + `.venv`(pyusb)，脚本在 usb-survey/；frame_selftest.py = 帧构造自检
- Ubuntu(ibobby-pc-4060)：~/dji-lab（pyusb 源码 PYTHONPATH 方式，免 sudo）；udev 规则
  99-dji-usb.rules（VID 2ca3 → 0666）；RNDIS 驱动 rndis_host 正常；限令 sudo（tcpdump/dnsmasq/nmap/ip/arp-scan）
- 硬件注意：Mac 侧扩展坞部分口对相机不枚举（换口/直连）；长线（现用）是好的数据线

## 7. 终极目标（用户设定，2026-10-04）——本轨道现为项目主线（Action 5 等工程线期间暂停）

联机路径（USB/WiFi/BLE）与写入扩展程序的路径都要尝试。三个功能目标：

1. **延时模式拍 33MP 照片**：延时模式目前固定 8MP；拍照模式已有 8MP/33MP 两档 →
   目标是把拍照模式的 33MP 档位应用到延时
2. **延时保存格式增加「仅 RAW」**：UI 现有 [视频, 视频+JPEG, 视频+RAW]，目标增加仅 RAW 选项
3. **拍照模式 4:3 全幅**：系统只给 16:9 和 1:1；用户实测自行 fit 4:3 画布时中间区域完全重合
   → 传感器实为 4:3，理论上可读全幅（边角画质可能劣于中心，可接受）

关键观测（用户提供）：`camcap_photo_size` / `cam_photo_param_new`（含 size/aspect 字段，
osmosis 在 Nano 上解码为 size:u8 [03=M,04=L] + aspect [00=4:3,01=16:9]）/
`camcap_timelapse_duration` / `cam_lapse_param` 是最相关的参数族。

### 运行约定
- 相机 USB 常驻 Ubuntu（ibobby-pc-4060），一切 USB 操作走 SSH，**不要在 Mac 本地枚举**
- BLE 探测在 Mac；需要用户操作时用 feishu-message-sender 发通知
- 中间成果随手记录到本文件

### SET 通道调查（2026-10-04 续）

- OpenPocketCine/osmosis 均无 named-param SET 实现（只读/监控类 app）
- 0x02/0x8E pid SET 格式已知（`01 01 pid len value`，ACK=单字节 00），已知 pid 无照片尺寸/画幅
- 拍摄模式切换 = 0x02/0xE1 [mode]（2=TimeLapse, 5=Photo）；警告：枚举该命令会冻结 Nano，禁止扫值
- RTL8822BE monitor 模式实测不可用（3分钟3包，无 beacon）——WiFi 空口抓包路线废弃
- **采用 OpenPocketCine capture-guide 的官方方法：iPhone RVI（rvictl）** —— 手机 USB 连 Mac
  虚拟出 rvi0 抓手机自身 IP 流量，无加密问题；一键脚本 usb-survey/phone_capture.sh 已备
- 待用户配合抓 Mimo 三组设置操作（尺寸/延时格式/画幅），分析器 analyze_rvi.py 已就绪

### SET 实验进展（2026-10-04 深夜二）

- iPhone RVI 抓包成功（69MB, 89952 包），**Mimo SET 全部破解**：
  - 模式 0x02/0xE1: 01=Video 02=TimeLapse 17=Photo(4P)（OpenPocketCine 注释确认 4P Photo=0x17）
  - 照片 0x02/0x12 [size,aspect]: 00=8MP 04=33MP; aspect 01=16:9 03=1:1; **00/02 为 UI 未用值（4:3 候选）**
  - 延时 0x02/0x6C [04 00 FMT 14 ×12]: FMT 00=视频 02=+JPEG 03=+RAW; **01 为隐藏值（目标2候选）**
  - 快门 0x02/0x01 [01]；录像 0x02/0x02 [01/00]；LiveViewEnable 0x09/0xA8→0x08
  - Mimo register 原版 payload=`1700002300415050...`（osmosis 文档版=`170008237b...`，两者均有效）
- 自己会话实测：0x02/* 命令**无 ACK 但有效**（cam_status byte4 模式字节跟随 0xE1 变化 02↔17）
  ——判定「生效」必须看效果（参数值/产物），不能等 ACK
  ⚠️ **2026-11-02 更正：本条观察后被「凌晨三」对照实验否定**（控制条件下 0x02/* 零效果，
  用户确认无新照片；疑似与手机 Mimo 并发会话串扰或误读）。以凌晨三结论为准：0x02/* 未解锁。
- 前置序列二分：无帧会杀死会话（早前 experiment2 全哑是偶发僵死，重启相机可解，复现条件不明）
- 待决：4 次远程快门是否真出片（等用户相册确认）→ 出片则直接分析分辨率矩阵
- 媒体列表 0x00/0x26 需先进回放模式（0x02/0x0C [01010001] + 0x01/0x01 特殊序列）——已写入 final_exp.py 待验证
- SD 的 USB MSC 在 WiFi 会话期间不可见（相机锁卡），读文件走 HTTP 媒体服务

### 2026-10-04 凌晨三：控制面攻坚记录（0x02/* 尚未解锁）

已排除的假设（全部实测）：
- Mimo 214 条前置全量回放（含 00/74 blob、双端口握手形态、1Hz presence 应答、订阅 ACK 应答、
  非零 session id、07/ba 改为本机 MAC 声明）→ 0x00/* 全通（订阅 ACK 应答 176 次），
  0x02/*（E1 模式/12 照片参数/6C 延时/01 快门）依旧零应答零效果（连逐字节原样回放 Mimo 数据报也一样）
- 相机对 Mimo 的 SET 应答形态（从 phone_rvi.pcap 确认）：`0x02/12 fl=c0 [00]` 同 seq ACK +
  `0x04/50 [00 01 04 01 ...]` 应用确认；register ACK = `00/88 fl=c0 [18 00 00 00]`
- presence 双向舞（相机 `[19 00]` 探询 → App `fl=0x80 [1a 00 00 00 00]` 应答）：**WiFi 上相机从不向我们
  发探询；BLE 上发！** BLE 路径已实现自动应答（11 次探询全答）
- **BLE 控制通道重大进展**：register 在 BLE 上获得 ACK `[18 00 00 00]`（WiFi 从未给过），
  presence 探询也在 BLE 上激活；但 0x02/* 在 BLE 上仍无应答
- Mimo 会话结构（传输层）：探询 socket(session a59a) 握手 → 相机应答回到另一个工作端口 51394 并给出
  **相机分配的 session id 0x6a8f** → 工作端口用该 session 重新握手后跑命令。
  我们单 socket session=0 或自选非零都未获相机分配 session —— 怀疑控制面权限与相机分配的
  session/channel 绑定，而分配可能由 BLE 阶段的握手决定（osmosis：camera_channel 来自 BLE 心跳）
- 修复两个基础 bug：DUML ds 序号 16 位溢出；脚本名 bisect.py 遮蔽标准库（两次！）

下一步（下次会话）：
A. 抓 Mimo 的 **BLE HCI 流量**（capture-guide 的 PacketLogger 路线）看 BLE 阶段全对话——
   特别是相机分配 channel/session 的帧，以及 Mimo 是否在 BLE 上就发了控制命令
B. 或用 RVI pcap 里 Mimo 工作端口 51394 的完整首 30 包（含二次握手细节）做逐包复刻
C. 实验资产：usb-survey/{experiment5..9, replay_full, ble_control2}.py 全部可复跑
