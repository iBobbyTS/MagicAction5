# MagicAction5 交接报告（2026-11-02）

> 写给接手继续推进的人。本报告是入口和地图：先读这里建立全貌，细节都在文中指到的 living docs 和实验脚本里。
> 配套打包：`outputs/pocket4p-handoff/`（含本报告、全部文档、实验脚本、关键抓包、会话日志，见包内 `MANIFEST.md`）。

---

## 1. 项目是什么

MagicAction5 = 双轨相机逆向项目，共同哲学：**stock boot chain + stock OS + stock 相机栈之上补充 DJI 官方没有的功能**（"Magic Lantern" 路线），不刷机、不重打包固件、不破坏保修状态。

| | 轨道 A：Action 5 Pro（AC204） | 轨道 B：Pocket 4P（HG224）|
|---|---|---|
| 目标 | 40MP 高分辨率延时（intervalometer） | 见 §2 三个功能目标 |
| 路径 | root ADB（社区已验证 BL 解锁 + engineering ABL）→ 复用原厂 Binder camera API | 外部协议层（BLE/WiFi/USB 上的 DUML 协议）|
| 状态 | **暂停**，等 W232 高通工程线海运到货（买的两根都在途） | **当前主线**，协议层全线打通，卡在控制面权限（见 §5） |
| 文档 | `docs/research.md` | `docs/POCKET4P_TRACK.md`（living doc，全程实验记录） |

总览文档：`docs/TRACKS.md`。

## 2. Pocket 4P 的三个功能目标（用户设定）

1. **延时模式拍 33MP 照片**：延时模式目前固定 8MP；拍照模式有 8MP/33MP 两档 → 把拍照模式的 33MP 档应用到延时
2. **延时保存格式增加「仅 RAW」**：UI 现有 [视频, 视频+JPEG, 视频+RAW]，协议里存在 UI 未暴露的隐藏值（见 §4 SET 字典）
3. **拍照模式 4:3 全幅**：系统只给 16:9 和 1:1；用户实测自行把照片 fit 到 4:3 画布时中间区域完全重合 → 传感器就是 4:3，理论上可读全幅（边角画质可能劣于中心，用户接受）

另要求：联机路径（USB/WiFi/蓝牙）和「写入扩展程序」的路径都要探索；中间探测成果随手记入 `POCKET4P_TRACK.md`。

## 3. 一页纸现状（截至 2026-11-02）

**已打通（全部真机验证）：**
- 固件 OTA 直链抓取（iOS + mitmproxy）→ HG224 v10.02.01.14 固件包 972MB 已存档（STUE 加密，解不开但可存）
- 明文突破口：云相册模块 `librclone` IM*H 容器 enc_key 为空 → 解出 DJI fork 的 rclone v1.71.1（含 skyalbum/百度/华为网盘后端、rc HTTP API、aura.dji.com 控制面）
- **BLE 全控制信道**：配对（持久免屏幕确认）、WiFi SSID/密码读取、AP 唤醒
- **WiFi AP 从 Ubuntu 一键入网**（nmcli profile + 单次唤醒）
- **UDP datalink 会话**：握手/保活/注册/订阅全通，82 参数持续推送，camcap 能力全表已解码
- **Mimo SET 字典全部破解**（iPhone RVI 抓包 69MB，三个功能目标对应的命令字节全部拿到）
- 相机侧确认证据链：相机对 Mimo 的 SET 有 ACK 形态可对照（`0x02/12 fl=c0 [00]` + `0x04/50`）

**卡住（唯一的 gate）：**
- 相机**忽略我们发的所有 `0x02/*` 控制命令**（模式/照片参数/延时/快门）——无 ACK、无效果，WiFi 和 BLE 都一样，连逐字节原样回放 Mimo 的数据报也不行
- 证据指向：控制权限绑定在**相机分配的 session/channel** 上（Mimo 获得过 `0x6a8f`，我们从未获得）——见 §5

**下一步（已规划好，见 §5.3）：** 抓 Mimo 的 BLE HCI 全对话，或复刻 Mimo 工作端口二次握手序列。

## 4. 协议知识精华（一个月实测的结晶）

### 4.1 DUML 帧（v1）

```
[0x55][len_lo][(ver<<2)|len_hi][crc8] [sender][receiver][seq u16][flags][cmdSet][cmdId][payload] [crc16 u16]
```

- **len = 13 + payload_len**（含 CRC16 的完整帧长）⚠️ 曾经写成 11+payload 导致所有帧被静默丢弃——这是本项目最大的一个 bug，浪费了整晚实验。帧构造器必须先过 `frame_selftest.py`（对文档已知好帧逐字节比对）再上设备
- CRC8：init 0x77, poly 0x8C；CRC16：init 0x3692, poly 0x8408
- **BLE 的 msgid 字段是大端；UDP datalink 的 DUML seq 是小端**（两处端序不同，别混）
- flags：0x40=命令需应答，0xC0=ACK，0x80=应答（presence 用）

### 4.2 BLE（Mac 蓝牙 + bleak，已全通）

- GATT：服务 `fff0`；写命令→`fff5`（Write-Without-Response）；通知←`fff4`
- 配对：arm pairing（fff4 收 `[01 00]`）→ SetPairingPIN `0x07/0x45`，payload = packString(identifier)+packString("osmo")，identifier=`284ae5b8d76b3375a04a6417ad71bea3`（OpenPocketCine 的）→ 相机弹屏，用户确认 → 相机发 `0x07/0x46` 请求 → 回 ACK(fl=0xC0, `[00]`)。**配对持久**，此后 0x07/0x45 直接回 `00 01`
- WiFi 凭据：`0x07/0x07` SSID / `0x07/0x0E` 密码（payload 空，回 `[status][len][utf8]`）
- `0x53/0x10` → receiver 0x1C 唤醒：相机回 `01 00 00 00` 并**切换 AP 状态——这是个 toggle，只能发一次**，发多了会把 AP 和客户端都搞掉
- AP 空闲 ~10s 自动掉；保活 = UDP 握手 ping 每 2s（不要用 0x53/0x10 保活）

### 4.3 WiFi UDP datalink（相机 AP 192.168.2.1:9004）

- 外层 UDP：`[8B transport][12B routing][DUML]`
  - transport = `[len|0x8000 u16le][session u16le][seq u16le][pktType u8][xor(前7B)]`
  - routing = `[ackSeq=seq-8][ownSeq] 00000000 [counter] 01 00 00`
  - pktType：0=握手, 1=遥测/推送, 2=视频, 3=需应答数据, 4=ack, 5=命令
- 握手 payload 40B：前 2B = 随机 8 对齐 baseSeq，其余固定模板 `000064006400c005140000640000019001c005140000640014006400c00514000064000101040102`
- 握手应答 bytes[16:18] = **camera_channel**；命令传输 seq 从 channel+8 起、步进 +8
- 订阅 `0x00/0x99`→rx 0x28：payload = `02 02 00 00` + sub_id(u32le) + `000 000` + (name_len+6 或补到 24) + name_len + name + zeros
- 订阅推送解析：verb@0(`02 06`)、sub_id@4、total@11、**name_len@pl[13:15]、name@pl[15:]**（这里有过 off-by-one）
- presence 舞步：相机 `0x00/0x88` fl=0x40 `[19 00]` ~1Hz 探询 → 必须同 seq 回 fl=0x80 `[1a 00 00 00 00]`。**相机只在 BLE 上向我们发探询，WiFi 上从不**（对 Mimo 在 WiFi 上发）——这个差异本身就是线索

### 4.4 Mimo SET 字典（RVI 抓包破解，三个目标的钥匙）

| 命令 | 字节 | 已知值 |
|---|---|---|
| 模式 `0x02/0xE1` | `[mode]` | 01=Video, 02=TimeLapse, **17=Photo(P4P 专用)**, 00=SlowMo, 0A=HyperLapse |
| 照片参数 `0x02/0x12` | `[size, aspect]` | size **00=8MP, 04=33MP**；aspect **01=16:9, 03=1:1**；**00/02 是 UI 未用值 → 4:3 候选（目标1/3 钥匙）** |
| 延时格式 `0x02/0x6C` | `[04 00 FMT 14 ×12]` | FMT **00=视频, 02=+JPEG, 03=+RAW**；**01 = UI 隐藏值 → 仅RAW/仅JPEG 候选（目标2 钥匙）** |
| 快门 `0x02/0x01` | `[01]` | 拍照/启停 |
| 录像 `0x02/0x02` | `[01/00]` | |

相机成功应答形态：同 seq ACK `fl=c0 [00]` + `0x04/0x50 [00 01 04 01 ...]` 应用确认。

⚠️ **禁止枚举 0x02/0xE1 的未知值**——osmosis 记录会冻结 Nano 的相机进程。aspect/FMT 的候选值做单点实验、看完读回立即恢复。

### 4.5 Mimo 的会话结构（RVI pcap 里看到的，我们没复现出来的部分）

1. Mimo 探询 socket（自选 session `0xa59a`）发握手
2. 相机应答时**源端口换到工作端口 51394**，并给出**相机分配的 session `0x6a8f`**
3. Mimo 从工作端口用分配的 session **重新握手**，之后所有命令走这个会话

我们：单 socket、session=0 或自选非零 → 相机永远回 session=0，从不分配。**控制面权限极可能与这个相机分配的 session/channel 绑定，而分配可能由 BLE 阶段的握手决定**（osmosis：camera_channel 来自 BLE 心跳）。

### 4.6 USB（普查完成，命令入口未找到）

| 模式 | PID | 内容 |
|---|---|---|
| USB 传输 | 0x0020 | 纯 MSC（SD 卡 DCIM + MISC/PP-041.db） |
| 网络摄像头 | 0x0023 | 标准 UVC+UAC，XU 待查 |
| 仅充电 | 0x0020 (class EF) | **9 接口复合**：IF0/1 RNDIS、IF2 MSC、IF3–7 vendor bulk FF/43、IF8 MSC+UAS |

- **IF4 = 相机→主机遥测流（OUT 方向不是命令入口，已否定）**；IF3/5/6/7 需会话协商才可能响应
- RNDIS 控制面通（INIT/QUERY MAC），数据面沉默（无 IP 应答）
- USB 命令通道降为 P2：需真实客户端 USB 流量（Windows VM + Mimo，或 Android + usbmon）

## 5. 核心卡点：0x02/* 控制面权限

### 5.1 现象

- `0x00/*`（注册/订阅）从我们在 **WiFi** 上发：相机正常处理（订阅 ACK 应答 176 次）
- `0x02/*`（模式/照片/延时/快门）从我们发：**任何通道都零应答零效果**
- register 的 ACK（`[18 00 00 00]`）只在 **BLE** 上拿到过；WiFi 上相机从不 ACK 我们的 register
- WiFi 上相机从不向我们发 presence 探询（BLE 上发，我们已实现自动应答，11 次全答）

### 5.2 已排除的假设（全部实测，别再走回头路）

- ❌ 帧构造错误（len bug 修复后，字节级自检通过，文档原帧逐字节一致）
- ❌ 缺前置命令：Mimo 连接前的 **214 条命令全量回放**（含 00/74 blob、双端口握手形态、1Hz presence 应答、订阅 ACK 应答、非零 session id、07/ba 改为本机 MAC 声明）→ 0x00/* 全通，0x02/* 依旧死
- ❌ 逐字节原样回放 Mimo 的 0x02/* 数据报（改 MAC/不改 MAC 都试过）→ 死
- ❌ BLE 直发控制命令（含 presence 自动应答）→ register 有 ACK 了，0x02/* 仍死
- ❌ session id 自选非零 / 0 / 跟随握手 → 无区别
- ⚠️ 早前记录「0x02/* 无 ACK 但有效（cam_status 模式字节跟随 E1 变化）」（POCKET4P_TRACK.md §SET 实验进展）**后被对照实验否定**：控制实验下零效果，用户确认无新照片。该次观察疑似与手机 Mimo 并发会话串扰或误读，**以凌晨三节的结论为准**

### 5.3 下一步（优先级序，资产全部就绪）

- **A. 抓 Mimo 的 BLE HCI 全对话**（OpenPocketCine `docs/capture-guide.md` 的 PacketLogger 路线）：iPhone 连 Mimo 的同时录蓝牙 HCI + RVI，重点看 BLE 阶段相机**分配 channel/session 的帧**、以及 Mimo 是否在 BLE 上就发控制命令。这是当前最强假设的直接检验
- **B. 复刻 Mimo 工作端口二次握手**：从 `phone_rvi.pcap` 提取 Mimo 工作端口 51394 的完整首 30 包，逐包复刻（第二 socket、等相机分配 session、再握手）
- **C. 兼行**：Windows ARM VM/Android usbmon 抓 Mimo 的 USB 有线会话（USB 命令入口，P2）
- 解锁后立即跑的实验（设计好待执行）：
  - E1 拍照 `0x02/0x12 [00,00]` → 读回看 4:3 → 恢复 `[00,01]`
  - E2 拍照 `0x02/0x12 [04,00]` → 33MP+4:3
  - E3 延时 `0x02/0x6C FMT=01` → 读回 → 恢复
  - E4 延时 `0x02/0x12 [04,01]` → 延时 33MP → 实拍验证
  - 判定生效必须看**效果**（参数读回/实际产物），不能等 ACK；地面真值：媒体列表 `0x00/0x26`（需先进回放模式 `0x02/0x0C [01010001]`，已写入 `final_exp.py` 未测）→ HTTP 走 lighttpd 192.168.2.1 下载 → JPEG SOF/DNG 尺寸解析

## 6. 环境、资产与运行约定

### 机器与角色

- **Mac（ibobby 本机）**：BLE 探测（`.agent-work/tmp/pocket4p-fw-capture/usb-survey/.venv-mac` = bleak）；iPhone RVI 抓包（`phone_capture.sh`）；SSH 到 Ubuntu。**相机 USB 不连 Mac——永远不要在 Mac 本地枚举相机**（用户明确要求）
- **Ubuntu（ibobby-pc-4060）**：相机 USB 常驻这里。SSH：`ssh ibobby-pc-4060-root`（HostName 192.168.0.85，key `~/.ssh/dji_lab_key`，账户 dji-lab，NOPASSWD sudo，**此电脑没有重要内容但也不许乱删**）。`~/dji-lab/`：全部实验脚本 + pyusb（PYTHONPATH 方式）；udev 规则 99-dji-usb.rules（VID 2ca3→0666）；WiFi 入相机 AP：`sudo nmcli con up campa`（profile 已建，psk `[redacted]`）；iw/tshark 已装
- **相机（Pocket 4P）**：设置已恢复基线（Photo 模式，8MP+16:9）；自动关机已设为永不；USB 模式选「仅充电」（服务模式）
- **iPhone**：装 Mimo，抓参照流量用；**不用时务必关手机蓝牙和 WiFi**（否则 Mimo 抢占相机，BLE/WiFi 全被挡——踩过多次）
- **用户通知**：需要用户物理操作（按相机屏幕/连手机）时用 feishu-message-sender skill 发飞书：
  `/Users/ibobby/miniconda3/bin/python /Users/ibobby/.zcode/skills/feishu-message-sender/scripts/feishu_send_once.py "消息"`

### 关键资产（路径都在 Mac 项目根 `/Users/ibobby/Projects/MagicAction5`）

- `docs/` — research.md（轨道A）、TRACKS.md（总览）、POCKET4P_TRACK.md（轨道B living doc，§5/§6/§8 是协议细节）
- `.agent-work/tmp/pocket4p-fw-capture/usb-survey/` — **实验室主目录**，全部脚本可复跑：
  - `frame_selftest.py` 帧构造自检；`ble_pair_full.py`/`full_wake_seq.py` BLE 配对+唤醒；`keeper.py` UDP 会话+抓包；`orchestrate3.py`/`run_exp.py` 全自动编排（BLE 唤醒→Ubuntu 连 AP→跑实验）；`experiment5..9.py`/`replay_full.py`/`ble_control2.py` 控制面实验；`analyze_rvi.py`/`decode_params.py` 分析器
  - `phone_rvi.pcap`（69MB）— **Mimo 参照会话，最宝贵的数据**；`REPLAY_NOTES.md` SET 字典；`mimo_set_datagrams.txt` 原样数据报；`session_replay_list.txt` 214 条前置
  - `cap_session1.bin`（437KB）+ `decoded_params_full.txt` — 我们自己会话的 82 参数全量
- `.agent-work/tmp/pocket4p-fw-capture/` — 固件资产：`hg224_...fw.sig`（972MB，SHA-256 6b8f77…9668）、`firmware-url.txt`+`dump_dji.py`（重下方法）、`librclone_01.01.09.12.img`（50MB）+ `unpack_rclone/`（明文 rclone 模块）、`unpack1/`（STUE 模块 INI，含 scramble_key_encrypted 16B）
- `.agent-work/reference/` — 五个参考仓库（action-control、osmosis、OpenPocketCine、dji-firmware-tools、Osmo-GPS-Controller-Demo，均为公开 GitHub clone）+ `STEP1_READING_NOTES.md`（通读笔记，rclone 逆向细节在里面）

## 7. 坑与教训（全部踩过，别再踩）

1. **DUML len=13+payload 不是 11**（§4.1）——新协议实现先做逐字节自检
2. **脚本命名遮蔽标准库**：`bisect.py` 害了两次（Ubuntu 和 Mac cwd 各一次）——已改名 `pre_bisect*.py`；起名避开标准库
3. **DUML seq 16 位溢出**：回放长序列要 `&0xFFFF`
4. **`0x53/0x10` 是 AP toggle**：只能发一次；保活用 UDP 握手 ping
5. **手机 Mimo 抢占相机**：做实验前确认手机蓝牙/WiFi 已关
6. **相机 USB 模式选择对话框会挡住 AP**：如果 AP 连不上，看相机屏幕是不是在等选 USB 模式
7. **会话僵死**（握手 OK 但不处理命令）：WiFi down/up，不行就相机电源循环（osmosis 记录的 Pocket 4 已知行为）
8. **`grep -c` 只输出计数**：shell 成功检查要用 `grep xxx >/dev/null && echo OK` 再判字符串
9. Ubuntu 后台任务用 `sudo systemd-run --unit=X --collect ...`（`ssh -f` 会失败，`&` 会被收割，`pkill -f keeper.py` 会自杀——用 `[k]eeper` 模式）
10. nmcli/polkit：SSH 里要 `sudo nmcli`
11. Ubuntu 网卡曾被留在 monitor 模式：恢复 = `ip link down` + `iw set type managed` + `nmcli managed yes`
12. **判定 SET 生效看效果不看 ACK**；早前「无 ACK 但有效」的观察被对照实验否定（§5.2）

## 8. 规则与红线

- 风险等级制 H0–H3 见 `research.md` §3；现阶段全部是离线分析或对自有设备的只读侦察
- **任何设备端写入（EDL/bootloader/刷机）必须先获用户明确批准**（轨道 A 的 9008 线也一样）
- **禁止扫 0x02/0xE1 未知值**（冻结 Nano 前科）；候选值单点实验+立即恢复
- **版本冻结**：逆向期间不升级 4P 固件；Mimo 提示更新时只抓包存档（URL 有时效）
- DJI 私有 binary（固件/抓包/解包产物）只在 `.agent-work/` 与交接包内流转，**不入任何公开仓库**
- Ubuntu 机器有完全 root 但**不许乱删**（用户原话）

## 9. 遗留清理（项目彻底结束时）

- Ubuntu：`sudo userdel -r dji-lab && sudo rm /etc/sudoers.d/90-dji-lab`（用户要求结束时移除临时账户）
- Ubuntu：mimo-cap 相关 systemd transient units（已 --collect，理论上自清）
- 轨道 A 到货后：W232 工程线 ×2（不同店各一根，海运在途）→ 按 `research.md` 走 EDL 解锁流程

## 10. 本交接包内容

见包内 `MANIFEST.md`（完整清单 + 排除项与大文件的位置/校验和）。会话日志是导出时的快照（会话仍在进行，缺最后几分钟的打包过程本身）。

---

**交接人备注**：这个项目最大的一笔资产是「已排除清单」——§5.2 里每一条都是真机实测，接手后请先读完 §5 再动手，能省掉至少一周的重复实验。卡点的两个突破口（A：BLE HCI 抓包；B：51394 二次握手复刻）都已规划到可执行粒度，祝早日听到快门声。
