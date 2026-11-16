# MagicAction5

DJI Osmo Action 5 Pro（AC204）双轨改造项目。

## 目录职责

| 目录 | 职责 | 跑在哪 |
|---|---|---|
| `docs/` | 现行操作手册、历史研究记录（Track A）、Pocket 4P（Track B）、交接规范 | — |
| `gui/` | 后屏 GUI 插件源码（C，Embedded Wizard 私有 ABI）；`build.sh` 交叉编译 | 编译于主机，运行于相机 |
| `daemon/` | 间隔拍摄守护进程（Python，Binder 直调）+ systemd 单元 | 相机 |
| `tools/` | 一次性实验/验证脚本：协议探测、模式切换、树转储、evdev 注入、内存探针 | 主机或相机（各脚本头部注明） |
| `deploy/` | 编译部署、应用层停用，以及一次性只读启动取证；`rollback.sh` 不恢复引导或锁状态 | 主机脚本/相机诊断 |
| `reference/` | 设备文件快照（capability.json、插件配置的原厂/当前对照、EW 类名清单等），只读参考 | — |
| `evidence/` | 实验证据：对象树转储、截图、配置 diff 快照 | — |

## 快速开始

**唯一现行执行入口：[Action 5 Pro 操作手册](docs/ACTION5_RUNBOOK.md)。**
从全原厂准备/本机备份到临时工程访问、首次安装、禁止待机位清理、仅恢复原厂 ABL、无 ADB 验收和不同回退分支，均按该手册逐步执行。

[历史复现记录](docs/ACTION5_REPRODUCTION.md) 和 [实验流水](docs/ACTION5_TRACK.md) 用于理解来源，不从头粘贴历史 A 槽模板、旧设置页或截图命令。

本机已验日常状态：原厂 `production/debug0` + MagicLapse，自启及关机保持正常，devinfo仍1/1（未relock，不是完全原厂）。日常无需工程 ADB；后续代码部署须先合法取得临时访问、核对指纹，再调用 [部署脚本](deploy/deploy.sh)，不能在 production 无 ADB 时盲重刷。

本仓库不含第三方固件、工具链或敏感原始备份；来源、版本与哈希见操作手册。只读启动取证脚本和 drop-in 已在正式部署目录，不再依赖私有会话目录。

## 约定

- `.agent-work/` 是 AI 会话工作区（工具链、二进制、备份），**永不入库**
- 相机 ADB serial `123456789ABCDEF`；Pocket 4P 是另一台设备，脚本默认只指 Action 5 Pro
- 相机侧风险纪律见 [研究规范](docs/research.md)；本次实际备份范围与双副本校验见操作手册，不能把跳过大分区的关键分区备份称为整机全量镜像。
