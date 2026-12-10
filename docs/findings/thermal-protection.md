# Action 5 Pro 原厂温控与新增拍摄流程

2026-12-10 在 Action 5 Pro（AC204）核对真机服务、固件配置与 REA 反编译结果。实测覆盖常温下的 C-Log2 切换和录像。

## 原厂拍照温控

- 真机的 Qualcomm `thermal-engine.service` 在部署前后均运行。DJI 的 `dji_sys` 另有温度状态处理，接收传感器温度组的状态，更新标志并发送过热告警。
- 设备上的 `/system/etc/dji.json` 配置了壳体 NTC、SoC、DDR、传感器和电池等温度组。其 `process.dji_sys.sysmode.standard_state.capture` 对 `temp_serious` 事件配置了 `S5` 动作，状态转换的 `timeout` 字段为 `3000`。这表明严重过热事件覆盖原厂拍照状态。配置无法给出单张照片的拒拍温度、实测关机时间或文件收尾结果。Linux 的 `camera-0`、`camera-1` 热区各自报告 115°C 的被动触发点，原厂应用的拍照许可温度仍未确认。
- 原厂 DUSS 代理通过 `camdev_set_overheat` 保存过热标志，在 `camduss_proxy_get_system_status` 中读回并打包。DUSS 和 Binder 的普通拍照入口都发送 `0x102000b`。在已检查的入口及 `cs_comm_still_topmode_start_capture` 主体内未见直接读取该标志拒拍的逻辑，间接调用和运行时状态变化的覆盖范围仍待确认。

设备配置与离线样本的 SHA-256 一致。配置指纹为 `b1cc0287deba481bd1cc36438b9d8baf475f6859215c3306f2ed19cfb399aedf`。REA 记录及输入文件指纹见本机 `.agent-work/archive/photo-thermal-policy/` 内的 `temperature-*.evidence.json`、`capture-api.evidence.json`、`still-capture-body.evidence.json` 和 `overheat-set.evidence.json`。

## 新增拍照流程的覆盖范围

| 功能 | 原厂与项目的职责 |
|---|---|
| 计算摄影（1L + 3M） | 每次曝光由原厂拍摄接口发起，整组的调度、等待与收尾由项目控制。原厂拒绝某次曝光时，整组能否有序结束仍待验证。 [拍摄调度](../../daemon/photo/bracket/photo_bracket.py) |
| HEIC／HEIC+RAW | 直出单拍在原厂拍照入口处转入项目的直接捕获分支。连拍仍调用原厂拍照主体，Bayer 暂存和后续 HEIC 编码由项目控制。 [捕获分支](../../daemon/photo/heic/heif_direct_app.c) |
| HDR HEIC | 通过 HEIC 直出路径取帧，另由项目分条渲染 Gain Map。 [渲染流程](../../daemon/photo/heic/heif_grid.py) |
| Live Photo | 项目从取景帧获取数据并持续运行单独的编码任务，原厂静态快门只负责照片。 [捕获与编码调度](../../daemon/photo/live_photo/live_photo_capture.c) |

整机温控继续作用于设备。原厂热状态能否及时停止额外捕获、编码或整组拍摄，并保留已经完成的文件，尚未经过真机高温验证。因此保留 Live Photo 的 62°C 检查及计算摄影的 65°C 检查。若将来改用原厂温控状态，需要确认可订阅的状态及其语义，再验证各任务收到状态变化后的取消和文件收尾。

## 录像色彩切换与实测

已移除 C-Log2 色彩切换时项目自设的 65°C 要求。Log 运行时安装和重载仍单独执行温度与内存预检，普通录像继续使用原厂录像入口。录像色彩切换的内存检查已在后续真机对照中调整。 [运行时预检](../../deploy/video-log-runtime.sh) · [色彩切换的内存边界](capture-memory.md#录像色彩)

真机全量部署后通过项目控制入口切换 C-Log2，以普通 Video Pro 录制约 3 秒并按计划停止。相机温度采样为 39.0–41.8°C，成片为 3840×2160、60/1 fps HEVC Main10，160 帧全部解码。此次验证了常温切换、录制和停录，未触发原厂高温保护。部署日志、录像状态及解码结果保存在同一归档目录。
