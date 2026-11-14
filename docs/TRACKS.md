# MagicAction5 双轨项目总览

本项目包含两条完全独立的轨道。共同目标：**在不破坏原厂影像管线和保修状态的前提下，为设备补充 DJI 官方未提供的功能**。路径、风险等级、前置条件互不相同，进度互不阻塞。

| | 轨道 A：Action 5 Pro（AC204） | 轨道 B：Pocket 4P（HG224） |
|---|---|---|
| 计划文档 | [research.md](./research.md) | [POCKET4P_TRACK.md](./POCKET4P_TRACK.md) |
| 目标功能 | 40MP 高分辨率延时摄影（intervalometer） | 待定（候选：设备端自动化、深度本地控制；协议层社区已逆，差异化价值在固件/系统层） |
| 路径 | **已有 root 通道**：社区验证的 BL 解锁 + engineering ABL → root ADB → 复用原厂 Binder camera API | **无 root 通道**：外部协议已逆（osmosis/OpenPocketCine），固件层被新加密阻断 |
| 当前状态 | **✅ 第一期功能交付（2026-11-14）**：解锁 → 40MP RAW 间隔拍摄引擎 → 相机屏原生「间隔拍摄」面板（开关+间隔调节），真手指验收通过。复现文档 [ACTION5_REPRODUCTION.md](./ACTION5_REPRODUCTION.md)，实验流水 [ACTION5_TRACK.md](./ACTION5_TRACK.md) | 固件包已抓取（v10.02.01.14）；解包被 STUE 密钥阻断；明文 librclone 已解出 |
| 阻塞项 | 无（后续：视觉微调/JPG清理可选，OTA 升级前需评估） | STUE 对称密钥（全网未公开） |
| 风险基线 | H0–H3 人工介入等级见 research.md 第 3 节 | 全部离线分析为主，风险极低；未来任何设备操作参照轨道 A 的等级制 |

## 共用资产

- `.agent-work/reference/` — 参考仓库（action-control、osmosis、OpenPocketCine、dji-firmware-tools、Osmo-GPS-Controller-Demo）与跨轨笔记 STEP1_READING_NOTES.md
- `.agent-work/tmp/pocket4p-fw-capture/` — HG224 固件包与解包产物（私有，不入公开仓库）
- iOS + mitmproxy 抓包方案（2026-10-03 验证）：两轨抓固件 URL 通用
- 飞书通知通道（feishu-message-sender skill）：长任务完成通知

## 执行原则（两轨通用）

1. 复用 > 逆向 > hook > 修改原厂 binary，能上层完成绝不向下层走。
2. 每阶段按 research.md 第 19 节格式汇报。
3. 私有 DJI binary/固件只在 `.agent-work/` 离线分析，不入公开仓库。
