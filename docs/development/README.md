# Action 5 Pro 开发指南

## 从哪里改

| 模块 | 源码入口 | 边界 |
|---|---|---|
| 前后屏 | [插件入口](../../gui/plugin.c)、[共用 UI](../../gui/ui.c) | 两块屏加载同一份构建产物，共用 Embedded Wizard 对象访问和原厂参数面板绑定。 |
| 间隔拍摄 | [间隔 UI](../../gui/ui_interval.c)、[拍摄调度](../../daemon/magiclapse.py) | 普通拍照参数面板提供开关和秒数，后台按档位处理物理快门并调度拍摄。 |
| 仅 RAW | [原生格式菜单](../../gui/ui_raw.c)、[预览压缩](../../daemon/preview_compactor.py) | 格式选择和选中状态独立于间隔调度。实拍保留 DNG 和供机内回放的 JPEG 预览。 |
| D-Log | [原生色彩菜单](../../gui/ui_video_color.c)、[色彩状态](../../daemon/video_color.py)、[ISP 调校](../../daemon/dlog_native.c) | 前后屏沿用 D-Log M 的「预览还原」。主录像 ISP 处理曲线和矩阵，原厂 Main10 编码器接手。 |
| 相机控制 | [命令收发](../../daemon/control_socket.py)、[原厂相机 API](../../daemon/camera_control.py) | GUI 通过本地命令入口让后台串行操作相机。ABI 和固件校验集中在相机控制层。 |

先在拥有对应行为的模块内修改。功能确实需要同一个面板绑定、命令入口或相机调用时，复用表中的共用层。固件配置的位置与来源见[固件参考文件](../findings/firmware-reference.md)。历史抓屏和对象树归档在本机 `.agent-work/action5-archive/evidence/`。

## 主机构建与测试

从项目根运行。构建脚本使用 Zig 0.16.0。若 Zig 放在脚本默认路径之外，先将 `ZIG` 设置为该可执行文件的绝对路径。 [构建脚本](../../gui/build.sh)

```bash
bash gui/build.sh
python3 -m unittest discover -s tests -p 'test_capture_toggle.py'
```

构建产物是 `gui/libmagiclapse_gui.so` 和 `daemon/libmagiclapse_dlog.so`。涉及 RAW 预览、媒体文件或数据库索引时，再运行 [预览压缩测试](../../tests/test_preview_compactor.py)。其中有依赖 Linux inotify 的媒体事件测试，macOS 会跳过该项。

## 真机验证

按改动选择后屏快速更新或全量部署。常用检查包括前后屏入口、实体快门的模式边界、重启后的选中状态与真实照片或视频产物。具体验收和异常回退集中在[部署手册](../deployment/README.md)。设备固件与备份相关的要求见[设备操作纪律](../device/safety.md)。

经过用户实机验收后更新现行说明。实验结论、局限和失败证据放在[逆向发现](../findings/README.md)。原始固件、私有脚本和含机身信息的证据留在 `.agent-work/` 或外置备份。
