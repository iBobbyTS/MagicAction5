# MagicAction5

为 DJI Osmo Action 5 Pro（AC204）二次开发功能。必须有高通工程线，可以让Agent辅助刷入，但是一定要做好安全准备，避免刷成砖。本人开发用的是GPT-6.2-Sol，目前还没成砖，大家刷的时候小心。

## 功能列表

### 其他
- [ ] 屏幕自动亮度
- [x] 热预算（过热）进度条

### 视频
- [x] 可开关的 LRV 录制 (没法彻底关闭，只能做到改为1fps录制以减少体积，录制功耗差约40-50mW)
- [x] D-Log、C-Log2
    - [x] Dlog、C-Log2官方lut预览。
    - [x] Log回放 (通过lut烧入lrv实现)
    - [x] Log正确的exif
- [x] 24/30/48/60/120/240整数帧率

### 照片
- [ ] 机内HDR合成
- [x] 压缩RAW
- [x] heic/dng预览
- [x] 可调压缩质量的JPEG和HEIC照片
    - [ ] （整活性质的）codex同款Light, Medium, High, Extra High, Max码率GUI
- [x] HEIC照片
- [x] 间隔拍摄
    - [x] 类似延时模式里的低功耗设计
    - [x] “间隔拍摄”和“间隔时间”做进类似曝光调整的GUI。
- [x] HDR照片 (苹果的 Gain Map 方案)
- [ ] Live Photo
- [ ] 3M+1L高速连拍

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
| `daemon/` | 相机控制与后台入口。照片功能见 `daemon/photo/`，录像色彩与帧率见 `daemon/video/` |
| `deploy/` | 应用安装、停用与启动取证 |
| `tools/` | 调试、探测和验收脚本 |
| `tests/` | 主机侧测试 |

设备操作遵循[设备操作纪律](docs/device/safety.md)。原厂配置与实验快照归档在本机 `.agent-work/action5-archive/`，恢复方法见[固件参考文件](docs/findings/firmware-reference.md)。

## 参考与致谢

- Alliot 的博客文章记录了 Action 5 Pro 的早期开发工作。 [给 Action 5 Pro 解锁 BL 并开启 adbd](https://blog.alliot.tech/post/osmo-action5pro-unlock-bootloader-adbd)
- 本项目参考了 Action Control 的原生相机控制和 GUI 插件实现，沿用了其中的 SHA‑256 实现及部分 GUI 代码。 [AlliotTech/action-control](https://github.com/AlliotTech/action-control)

除 [AlliotTech/action-control](https://github.com/AlliotTech/action-control) 的上游代码及由其改写的部分继续采用 MIT 许可证外，本项目的原创代码与文档采用 [MITNC-1.0 许可证](LICENSE)。AlliotTech 的原版权声明与完整 MIT 许可文本见 [第三方声明](THIRD_PARTY_NOTICES.md)。
