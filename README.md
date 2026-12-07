# MagicAction5

DJI Osmo Action 5 Pro（AC204）双轨改造项目。

## 目录职责

| 目录 | 职责 | 跑在哪 |
|---|---|---|
| `docs/` | 现行操作手册、历史研究记录（Track A）、Pocket 4P（Track B）、交接规范 | — |
| `gui/` | 前后屏共用的 GUI 插件源码（C，Embedded Wizard 私有 ABI）；`build.sh` 交叉编译 | 编译于主机，运行于相机 |
| `daemon/` | 相机控制、间隔拍摄、RAW 预览压缩和 D-Log 录像管线 | 相机 |
| `tools/` | 一次性实验/验证脚本：协议探测、模式切换、树转储、evdev 注入、内存探针 | 主机或相机（各脚本头部注明） |
| `deploy/` | 编译部署、应用层停用，以及一次性只读启动取证；`rollback.sh` 不恢复引导或锁状态 | 主机脚本/相机诊断 |
| `reference/` | 设备文件快照（capability.json、插件配置的原厂/当前对照、EW 类名清单等），只读参考 | — |
| `evidence/` | 实验证据：对象树转储、截图、配置 diff 快照 | — |

## 快速开始

**部署后默认保留工程 ADB。** 只有设备所有者明确要求「切回日常模式」时，才单独恢复原厂引导。已能通过工程 ADB 连上相机时，可直接按手册开发调试或全量部署。

[历史复现记录](docs/ACTION5_REPRODUCTION.md) 和 [实验流水](docs/ACTION5_TRACK.md) 用于理解来源，不从头粘贴历史 A 槽模板、旧设置页或截图命令。

| 用途 | 操作 |
|---|---|
| 开发调试 | 全量部署过当前后台后，可用 `bash deploy/deploy.sh 123456789ABCDEF --rear-gui-only` 只更新后屏插件。前屏、后台和 D-Log 库的改动走全量部署。见[开发调试](docs/ACTION5_RUNBOOK.md#开发调试)。 |
| 全量部署 | `bash deploy/deploy.sh 123456789ABCDEF`。安装前后屏、间隔拍摄、仅 RAW 和 D-Log，自动备份并更新两份插件配置。见[全量部署](docs/ACTION5_RUNBOOK.md#全量部署)。 |
| 切回日常模式 | 保留已装功能，单独恢复原厂 ABL。重启进入 `production` 后，常规 USB ADB 通常不可用。见[切回日常模式](docs/ACTION5_RUNBOOK.md#切回日常模式)。 |
| 应用层回退 | `bash deploy/rollback.sh 123456789ABCDEF`。恢复前后屏原厂插件配置并停用功能，保留引导和锁状态。见[应用层回退](docs/ACTION5_RUNBOOK.md#应用层回退)。 |
| 完整恢复 | 停用应用后另行恢复本机原始 ABL 和锁状态。见[恢复原始锁状态](docs/ACTION5_RUNBOOK.md#恢复原始锁状态)。 |

D-Log 运行时和 RAW 预览压缩有[单项调试入口](docs/ACTION5_RUNBOOK.md#开发调试)。仓库没有已验证的无 ADB 功能更新方式。相机处于 `production` 且无 ADB 时，按手册[重新取得工程访问](docs/ACTION5_RUNBOOK.md#从日常模式重新取得工程访问)。

本仓库不含第三方固件、工具链或敏感原始备份；来源、版本与哈希见操作手册。只读启动取证脚本和 drop-in 已在正式部署目录，不再依赖私有会话目录。

## 约定

- `.agent-work/` 是 AI 会话工作区（工具链、二进制、备份），**永不入库**
- 相机 ADB serial `123456789ABCDEF`；Pocket 4P 是另一台设备，脚本默认只指 Action 5 Pro
- 相机侧风险纪律见 [研究规范](docs/research.md)；本次实际备份范围与双副本校验见操作手册，不能把跳过大分区的关键分区备份称为整机全量镜像。
