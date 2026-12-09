# MagicAction5

为 DJI Osmo Action 5 Pro（AC204）增加间隔拍摄、仅 RAW、D-Log 和 C-Log2。前后屏使用原厂界面入口。

在普通 Video Pro 的 4K59.94 档，可从前屏或后屏的原生色彩菜单选择 D-Log 或 C-Log2。「预览还原」关闭时，两块屏显示所选 Log 的平坦取景。打开时，使用对应的 SDR 监看曲线。录制按所选 Log 输出原厂 HEVC Main10。[双屏预览与实拍记录](docs/findings/dlog.md#2026-12-06-双屏-log-预览与灰闪修复)

普通拍照支持用原厂定时档位连拍 HEIC 和 HEIC+RAW。选中连拍档位时，前后屏的 Live Photo 和计算摄影显示「不可用」，切回单拍后各自恢复原来的开关状态。[连拍实测与互斥行为](docs/findings/heic-burst.md)

## 快速开始

首次连接或没有工程 ADB，先看[工程模式与设备连接](docs/device/README.md)。已有工程 ADB 时，先[确认设备和固件](docs/device/README.md#核对root模式和两项固件指纹)，然后从项目根按[部署手册](docs/deployment/README.md)操作。

```bash
bash deploy/deploy.sh 123456789ABCDEF
```

全量部署会构建并更新前后屏插件和拍照、录像功能组件，自动备份并更新两份原厂插件配置。已全量部署当前后台、只改后屏时，可以用[后屏快速更新](docs/deployment/README.md#开发调试)。

**验收后默认保留工程 ADB。** 只有设备所有者明确要求「切回日常模式」，才另行[恢复原厂引导](docs/device/recovery.md#切回日常模式)。要停用附加功能，走[应用层回退](docs/deployment/README.md#应用层回退)。

## 文档

| 事项 | 入口 |
|---|---|
| 工程模式、原件备份、日常模式与完整恢复 | [设备操作](docs/device/README.md) |
| 更新方式、前后屏验收和应用层回退 | [部署手册](docs/deployment/README.md) |
| 模块分工、构建、测试与真机开发 | [开发指南](docs/development/README.md) |
| 固件机制、色卡校准、关机问题与历史实验 | [逆向发现](docs/findings/README.md) |

各章节的适用范围见[文档索引](docs/README.md)。Pocket 4P 的研究与交接文档在本机独立项目 `/Users/ibobby/Projects/MagicPocket4P`。

## 源码目录

| 目录 | 职责 |
|---|---|
| `gui/` | 前后屏共用的 C 插件和 Zig 交叉构建脚本 |
| `daemon/` | 相机控制、间隔拍摄、RAW 预览压缩与 Log 录像和取景调校 |
| `deploy/` | 应用安装、停用与启动取证 |
| `tools/` | 调试、探测和验收脚本 |
| `tests/` | 主机侧测试 |

设备操作遵循[设备操作纪律](docs/device/safety.md)。原厂配置与实验快照归档在本机 `.agent-work/action5-archive/`，恢复方法见[固件参考文件](docs/findings/firmware-reference.md)。

## 参考与致谢

- Alliot 的博客文章记录了 Action 5 Pro 的早期开发工作。 [给 Action 5 Pro 解锁 BL 并开启 adbd](https://blog.alliot.tech/post/osmo-action5pro-unlock-bootloader-adbd)
- 本项目参考了 Action Control 的原生相机控制和 GUI 插件实现，沿用了其中的 SHA‑256 实现及部分 GUI 代码。 [AlliotTech/action-control](https://github.com/AlliotTech/action-control)

本项目采用 [MIT 许可证](LICENSE)，并保留 AlliotTech 的原版权声明。
