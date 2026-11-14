# MagicAction5

DJI Osmo Action 5 Pro（AC204）双轨改造项目。

## 目录职责

| 目录 | 职责 | 跑在哪 |
|---|---|---|
| `docs/` | 项目文档：复现指南、实验流水（Track A）、Pocket 4P（Track B）、交接规范 | — |
| `gui/` | 后屏 GUI 插件源码（C，Embedded Wizard 私有 ABI）；`build.sh` 交叉编译 | 编译于主机，运行于相机 |
| `daemon/` | 间隔拍摄守护进程（Python，Binder 直调）+ systemd 单元 | 相机 |
| `tools/` | 一次性实验/验证脚本：协议探测、模式切换、树转储、evdev 注入、内存探针 | 主机或相机（各脚本头部注明） |
| `deploy/` | 部署与回滚：`deploy.sh`（编译+推送+重启）、`rollback.sh`（恢复原厂） | 主机 |
| `reference/` | 设备文件快照（capability.json、插件配置的原厂/当前对照、EW 类名清单等），只读参考 | — |
| `evidence/` | 实验证据：对象树转储、截图、配置 diff 快照 | — |

## 快速开始

见 `docs/ACTION5_REPRODUCTION.md`（从 EDL 解锁到 GUI 面板的完整复现指南）。
日常改动：编辑 `gui/` → `deploy/deploy.sh` → 相机屏幕验收。

## 约定

- `.agent-work/` 是 AI 会话工作区（工具链、二进制、备份），**永不入库**
- 相机 ADB serial `123456789ABCDEF`；Pocket 4P 是另一台设备，脚本默认只指 Action 5 Pro
- 相机侧风险纪律（写入审批、全量备份、固件冻结）见 `docs/research.md`
