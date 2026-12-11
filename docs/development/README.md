# Action 5 Pro 开发指南

## 从哪里改

| 模块 | 源码入口 | 边界 |
|---|---|---|
| 前后屏 | [插件入口](../../gui/plugin.c)、[共用 UI](../../gui/ui.c) | 两块屏加载同一份构建产物，共用 Embedded Wizard 对象访问和原厂参数面板绑定。 |
| 间隔拍摄 | [间隔 UI](../../gui/ui_interval.c)、[拍摄调度](../../daemon/magicaction5.py) | 普通拍照参数面板提供开关和秒数，后台按档位处理物理快门并调度拍摄。 |
| 照片格式 | [原生格式菜单](../../gui/ui_photo_format.c)、[照片服务](../../daemon/photo/heic/heif_service.py) | 前后屏共用照片格式菜单。仅 RAW 的单拍和间隔拍摄把小 JPEG 预览嵌入 DNG。 |
| 录像色彩 | [原生色彩菜单](../../gui/ui_video_color.c)、[色彩状态](../../daemon/video/color/video_color.py)、[ISP 调校](../../daemon/video/color/video_log_native.c) | D-Log 和 C-Log2 共用档位选择与恢复逻辑。主录像 ISP 处理各自的曲线和矩阵，原厂 Main10 编码器接手。 |
| Log 取景 | [原厂还原开关读取](../../gui/ui_log_preview.c)、[取景 ISP 调校](../../daemon/video/color/video_log_native.c) | 前后屏插件读取原厂「预览还原」，取景 ISP 根据当前档位选表。开着还原切换 Log 时，双屏沿用同一套原厂 SDR 显示调校。 |
| 相机控制 | [命令收发](../../daemon/control_socket.py)、[原厂相机 API](../../daemon/camera_control.py) | 前后屏和快门通过 `/run/magicaction5/command.sock` 把命令交给后台串行处理。ABI 和固件校验集中在相机控制层。 |

先在拥有对应行为的模块内修改。功能确实需要同一个面板绑定、命令入口或相机调用时，复用表中的共用层。固件配置的位置与来源见[固件参考文件](../findings/firmware-reference.md)。历史抓屏和对象树归档在本机 `.agent-work/action5-archive/evidence/`。

前后屏在原厂 D-Log M 档就会发布还原状态。相机服务收到自定义色彩选择后，可在下一轮取景 ISP 调校时选表。待机和录像中的取景节点均为 IPE0，主录像使用独立的 IPE1。还原的显示补偿在相机服务启动时合入取景 Gamma 表，逐帧使用原有硬件路径。[节点与切换时序](../findings/dlog.md#2026-12-06-双屏-log-预览与灰闪修复)

## 照片磁盘暂存

仅 RAW 通过小票据确认当前照片卷和快门就绪。Bayer 写入 DNG 的暂存文件，内嵌预览只取缩小后的画面。HEIC 和 HEIC+RAW 在确实收到要交给编码器的全尺寸 NV21 时，才创建 `frame.nv12` 并分块写入。编码结束或拍摄失败后清理暂存。两条路径待机时都只保留小票据。 [卷和快门票据](../../daemon/photo/heic/heif_shutter.c) · [按需取帧](../../daemon/photo/heic/heif_native_capture.c) · [发布与清理](../../daemon/photo/heic/heif_service.py)

新增功能默认沿用所需的原厂缓冲和处理链。只有明确需要在归还上游缓冲后继续使用全尺寸画面，并且确实需要磁盘中转时，才复用 HEIC 的暂存方案。暂存与当次拍摄绑定，消费完成或失败时释放。

## 主机构建与测试

从项目根运行。构建脚本使用 Zig 0.16.0。若 Zig 放在脚本默认路径之外，先将 `ZIG` 设置为该可执行文件的绝对路径。 [构建脚本](../../gui/build.sh)

```bash
bash gui/build.sh
python3 -m unittest discover -s tests -p 'test_capture_toggle.py'
```

构建产物是 `gui/libmagicaction5_gui.so` 和 `daemon/libmagicaction5_video_log_native.so`。涉及 RAW 预览、媒体文件或数据库索引时，再运行 [预览压缩测试](../../tests/test_preview_compactor.py)。其中有依赖 Linux inotify 的媒体事件测试，macOS 会跳过该项。

## 真机验证

按改动选择后屏快速更新或全量部署。常用检查包括前后屏入口、实体快门的模式边界、重启后的选中状态与真实照片或视频产物。具体验收和异常回退集中在[部署手册](../deployment/README.md)。设备固件与备份相关的要求见[设备操作纪律](../device/safety.md)。

经过用户实机验收后更新现行说明。实验结论、局限和失败证据放在[逆向发现](../findings/README.md)。原始固件、私有脚本和含机身信息的证据留在 `.agent-work/` 或外置备份。
