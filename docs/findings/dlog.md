# Action 5 原生 Log 录像与取景研究记录

更新于 2026-12-07。参考提交 `b0e5a9b52b2d6acfa62e127f8e312b8ddce8a86c`。设备为 Osmo Action 5 Pro（AC204），传感器调校为 OV50H40。相机的 CamX、CHI override 和 Chromatix 文件均与本机固件副本核对过 SHA-256。

现行默认录像保留原厂高光处理，再在 IPE1 应用所选 Log 的曲线和色域矩阵。高光增益与亮端色度抑制实验已封存，代码位置、保留条件和回归实拍见 [Log 高光实验](log-highlights.md)。

## 2026-12-06 双屏 Log 预览与灰闪修复

实现见提交 `3d7fa91`。在普通 Video Pro 4K59.94 档，「预览还原」关闭时，D-Log 和 C-Log2 各自的曲线和色彩矩阵作用于取景 ISP。打开时，前后屏继续使用原厂 D-Log M 的 SDR 显示调校，取景 ISP 加载所选档位的监看曲线。两条监看曲线对齐中灰，高光过渡各自调校。

待机取景使用 `DjiLowpowerPreview_IPE0`，录像中的取景使用 `DjiCommonRealtimeEISPreview_IPE0`。两条取景分支均通过主 pass 的 Gamma151 和 CC141 调校。录像的 Gamma151 和 CC141 属于独立的 `DjiCommonOfflineEISVideo_IPE1` 主 pass，输出交给原厂 HEVC Main10 编码器。[ISP 调校源码](../../daemon/dlog_native.c)

旧版从开启还原的 D-Log M 切到 D-Log 时，后屏显示色彩表比新取景 Gamma 早约 317 毫秒切换，期间露出灰平画面。修复后切档期间保持原厂 SDR 还原模式，两个自定义档位的 SDR 补偿在服务启动时合入 Gamma 表。补偿取自前后屏实测的视频平面与显示输出 3D LUT 的中性灰响应，适用于机内监看，验证范围为灰阶近似。计算在启动时完成，逐帧转色由已有 ISP 和显示硬件完成。

真机从原生菜单切换 D-Log M → D-Log 时，前后屏的两个视频平面 LUT 和两个显示输出 LUT 的内容哈希全程一致，取景 Gamma 只切换一次。D-Log → C-Log2、C-Log2 → D-Log M，以及关闭还原时 D-Log M 与 D-Log 双向切换也通过复测。两屏背光均为 96/255，修复后的 D-Log 试录以 3840×2160、`60000/1001` fps 的 HEVC Main10 完整解码 185 帧。本轮真机结果已获用户验收。

## 2026-12-06 实装结果

5600 K 双机色卡采集和离线拟合已完成。留出曝光的 10-bit YCbCr 绝对误差中位数为 2.72 码。该结果来自两机原片的离线对照，实装后另以固定曝光的场景做了原厂、候选、原厂三段对照。

真机在普通 Video Pro 的 4K59.94 档以原厂 D-Log M 为载体，在主录像 ISP 内应用校准曲线和色彩矩阵，原厂 HEVC Main10 接手编码。前后屏实测「预览还原」开关前后背光均为 96/255。本节记录的早期手动加载仅在当次开机有效。后来，全量部署已经验证工程态重启自动加载和恢复已选 D-Log，操作见[部署手册](../deployment/README.md#重启后验收)。

## 2026-12-05 历史基线与目标

- 当时部署的 D-Log 原型用 HLG 当载体，在原厂 Main10 编码之前取得未编码的线性存储 P010 帧，由 CPU 反解原厂 HLG 曲线、转换色域并应用 D-Log 曲线。该原型限定普通 Video Pro 的 1920×1080、`30000/1001` fps。实验片 `0040` 完整解码 37 帧，MP4 的 `nclx` 为 `2,2,1`、有限范围。原生色彩菜单及参数栏已能显示 `D-Log`。相关提交为 `1fcb7b6`、`126e0df`。原始证据见本机 `.agent-work/debug/action5-dlog-integration/`。
- 下一版以原厂 D-Log M 为底层载体。色域和曲线放在 ISP 参数阶段，帧沿原厂 10-bit UBWC 路径进入 Main10 编码器。屏幕采用原厂 D-Log M 显示路径，色彩菜单保留「预览还原」。
- 本轮已验证 **4K59.94 的原生 D-Log 候选曲线、原厂 Main10 编码和 D-Log M 的预览还原开关**。接入完整 D-Gamut、限定主录像节点、校正文件色彩标记以及部署新版仍待验证。

## 真机证据

从 CamX `HwInterface` 读到物理相机 0 的 `TuningDataManager`，再按 `ModeEntry` 层级和模块名定位已解析的调校数据。定位调校无需扫堆。在本固件中，传感器模式 12、录像用途 2、D-Log M 特征 13 选中 Gamma 行 4162，内含 9 个各 3,084 字节的独立解析叶。HLG 特征 17 对应行 4486，内含 1 个叶，其曲线与现版 CPU 路径使用的源表一致。

主录像使用 `DjiCommonOfflineEISVideo_IPE1` 的 `MainPass_Default` 和端口 9。实时预览 IPE0 使用行 3550。另一条 640×480 的 IPE19 辅助路径也引用行 4162，其后接 IMU、人脸检测等节点。生产接入需要按录像节点或请求区分调校对象。只按行选择仍有机会影响辅助图。

在相机空闲时短暂替换已解析的 Gamma 数据，使用原厂接口录制三段 3840×2160、`60000/1001` fps 的对照片。独立守卫负责限时停录和复原。最后的像素对照取消了录像中的堆扫描。

| 相机片号 | Gamma 设置 | 完整解码帧数 | 录像中可用内存 | 后屏背光 |
| --- | --- | ---: | ---: | ---: |
| `0062` | 原厂 D-Log M | 89 | 865196 KiB | 96/255 |
| `0063` | D-Log 候选曲线 | 89 | 877672 KiB | 96/255 |
| `0064` | 恢复原厂 D-Log M | 90 | 861864 KiB | 96/255 |

三段均由原厂 HEVC Main10 编码，有限范围及原厂 D-Log M 的 `bt709` 色彩标记随载体保留。稳定画面区域中，候选曲线改变了约 45 个 10-bit 亮度码值的中位数，原厂前后复拍的中位差为 1 码。约 3 万个接近中性的采样点中，标量预测的中位绝对误差约为 1.8 码，适用范围为本次机位与曝光假设。试验前后核对了主要服务 PID、调校叶原值及相机设置。试验中内存压力 `full avg10` 为 0，测试片保留在相机中。

原厂 D-Log M 色彩菜单内的「预览还原」已实测开、关并确认。前后屏各自通过 `display_controller_*_dlogm_control` 发出进入和退出请求。Wayland 扩展 `weston_qti_extn` 的 12/13 号请求分别设置和清除对应显示输出的色彩控制标记。操作过程中后屏背光读数为 96/255。这组早期证据覆盖原厂 D-Log M 显示开关，后续自定义档位实测见[双屏预览验收](#2026-12-06-双屏-log-预览与灰闪修复)。曾有一次测试确认操作消耗了当时的临时 `armed` 标记，试验结束时已恢复其原字节、原 HLG 1080p24 档位和「预览还原」关的状态。[DJI Action 5 Pro 用户手册](https://dl.djicdn.com/downloads/DJI_Osmo_Action_5_Pro/UM/20250606/DJI_Osmo_Action_5_Pro_User_Manual_v1.0_chs.pdf#page=21)

## 调校接口与已排除的捷径

- 正常 `IPEGamma151` 调校使用 257 个节点生成每通道 256 个硬件表项。按以 HLG 码值 `.75` 对应线性 `1` 的原示范锚点推算，中性轴范围约为 `0…4.227`。在均匀节点和线性插值模型中，拟合把最大误差从约 5.10 降到 3.42 个满范围 10-bit 码值，原厂打包器输出的 768 个机器字与参考逐字一致。这个模型使用示范曝光锚点。在假设输入范围为 `0…42` 的全白皮书轴上，直接均匀采样的最差误差约为 90.34 码。[DJI D-Log 与 D-Gamut 白皮书](https://dl.djicdn.com/downloads/zenmuse%20x7/20171010/D-Log_D-Gamut_Whitepaper.pdf)
- 手动 Gamma 路径 `IPEGamma151::InterpretGammaCurve` 按点序重采样，忽略自定义横坐标。`PackDMIData` 对常值 614 在末段写出 base 614、delta 410，向 1024 收尾。正常调校路径可指定自己的末端节点。独立的 Gamma161 打包器写出 64 项，已观测主路运行的是 Gamma151。
- Titan780 `IPECC141Titan780::ManualCCMUpdate` 已在隔离环境验证能表示现版 `BT.2020 → D-Gamut` 的有符号矩阵。Q10 最大单系数误差约 `0.000474`。录像主路实际输入原色、曝光尺度、CC141 的实际执行位置和裁切仍需确认，TDL/CV 等模块的影响也需测量。
- `TuningDataManager::LoadFile` 通过 `FRead` 读入整个调校文件。行 4162 的 9 个区域符号共享同一段 3,084 字节的序列化数据，另有 432 个区域符号和 48 条其它 IPE Gamma 调校行引用这段数据，其中包括 17 条预览调校行。按文件偏移替换会串档。解析后的对象与录像节点绑定才是可继续验证的边界。
- 正常曲线先经 `IQInterface::Gamma151CalculateSetting` 插值，再调 `Gamma151Setting::CalculateHWSetting`。原厂函数表的该项使用 `R_AARCH64_RELATIVE`，同名预加载函数无法抢占这个表项。独立的整张表符号有自己的 GOT 入口，该入口尚未验证为安全接入点。
- 原厂短片对照曾因完整 pass 名匹配错误、录制中堆扫描只读到部分节点、主动内存门槛被触发而提前结束。候选写入前守卫均已复原。最终在同一相机配置下用成片做 A/B/A，对曝光场景、读回和限时复原分别取证。

## 双机色卡采集方案

前一轮 16 色块配对档案提供了近似关系。将 D-Log M 与 HLG 的有限范围 YCbCr 按各自标记拆包后，逆各自原厂 Gamma。在容许每侧各 2 码误差时，无偏置矩阵的红轴必要条件未通过。放宽到 3 码或加入偏置后，这项检验仍容许矩阵存在。用 1/60 秒档拟合、以独立 1/30 秒档检查时，现有解的最大编码误差约 12 码。该结果只检验两档素材反解后的近似 RGB，D-Gamut 校准需要实拍标准目标。

用户有 Pocket 4P 和 24 色实体色卡。Pocket 4P 用广角镜头、普通录像和原生 `D-Log` 作为双机匹配参考。`D-Log 2` 在 Pocket 4P 是独立配置。保留原始 MP4，并核对拍摄时所选配置、视频范围和色彩标记。[DJI 支持的 Log 配置](https://support.dji.com/help/content?customId=01700007105&lang=en&paperDocType=ARTICLE&re=US&spaceId=17) [Pocket 4P 官方产品页](https://www.dji.com/uk/osmo-pocket-4p)

1. 将两台相机并排固定，对准同一张 24 色卡。卡占据画面中央足够大的区域，用单一、稳定、均匀的光照亮，避开反光和混合光源。普通室内可以进行首轮校准。上一次机位只拍到屏幕一角，因此需要摆正镜头。记录色卡型号及光源，有可用的色卡参考数值便一并保留。
2. Action 5 用已验证的 4K59.94 普通 D-Log M 作基线。两台锁定白平衡和 ISO，在每台内部按已知曝光步进各拍正常、低一档、高一档三段，尽量用固定光圈和 ISO、改动快门实施曝光步进。每档两三秒，记录实际设置并检查色块与灰阶的有效采样范围。
3. 先用灰阶和曝光步进对齐两机的曝光锚点。检查 Pocket 4P 的信号范围和曲线后，把对应线性 RGB 作为双机匹配参考，用彩色色块估计 Action 5 的 ISP 色域矩阵。按候选实现的实际模块顺序合成曲线和矩阵，再用原厂 Main10 成片复核。
4. 留出另一档曝光和部分色块做验收，记录灰阶误差、各色块误差、黑白点与裁切情况。一个光源下的 24 色对照支持该光源下的双机匹配。跨光源、宽色域或高光边界的结论需要相应的独立样本。
5. 发布前单独确认主录像图隔离、原厂 UBWC 到 Main10 的交接、MP4 和 HEVC 的色彩标记、可用内存及回退。现场验收还要分别开关「预览还原」，检查屏幕亮度和取景变化、录制像素的稳定性以及其它色彩档正常切换。

## 本机证据与工具

REA 7.0.0 已在 Codex 启用。通过安装版 MCP 配合 Ghidra 12.2 和 JDK 25 对同哈希 CamX 完成反编译。这个 ELF 的 Ghidra 加载基址相对原厂 RVA 偏移 `0x100000`。首次请求的坐标落在其它函数，后来用两个已知原厂符号核对映射，并逐一验证函数名和入口。ARM64 本机探针一度漏传 C++ 隐含 `this`，修正后通过正反对照。[REA 官方安装文档](https://github.com/morluto/rea/blob/main/docs/getting-started/installation.md)

| 本机私有证据位置 | 核验内容 |
| --- | --- |
| `.agent-work/debug/20261205-203232Z-action5-dlog-native-isp/evidence/` | REA 函数记录、Gamma 和 CCM 打包对照、调校区域重叠统计 |
| `.agent-work/debug/20261205-205738Z-action5-native-dlog-recording/evidence/` | `direct-tuning-initial.json`、`dlogm-curve-aba.jsonl`、`verified-dlogm-isp-clips.json`、`preview-recovery-system-events.txt`、`preview-settings-verified.jsonl`、`verified-dlogm-color-bridge.json` |
| `.agent-work/debug/log-preview-transition/` | `before-stock-to-dlog.jsonl`、`after-menu-stock-to-dlog.jsonl`、`stock-off.jsonl`、`stock-on.jsonl`、`record-final-dlog-decode.json` |
| `.agent-work/tmp/action5-dlog-route/` 与 `.agent-work/tmp/action5-dlog-direct-codec2-join/` | 原厂图节点、HAL 录像端口及 QMMF 与 Codec2 的同帧交接 |

原始固件、测试片、截图和调试脚本保存在本机私有工作区。设备操作、备份和回滚继续按[项目风险约定](../device/safety.md)与[操作手册](../deployment/README.md)执行。
