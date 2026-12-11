# Action 5 Pro 部署手册

**部署与验收完成后默认保留工程 ADB。** 本手册适用于已通过[工程 ADB 身份与固件核对](../device/README.md#核对root模式和两项固件指纹)的 AC204。没有工程 ADB 时先看[工程模式与设备连接](../device/README.md)。

在项目根的 Bash 终端操作。已有有效的工程环境可沿用其中的 `ROOT`、`SER`、`ZIG` 和 `CASE`。已经能用工程 ADB、但没有这套环境文件时，在项目根设置：

```bash
umask 077
export ROOT="$(git rev-parse --show-toplevel)"
export SER=123456789ABCDEF
mkdir -p "$ROOT/.agent-work"
CASE="$(mktemp -d "$ROOT/.agent-work/action5-deploy.XXXXXX")"
export CASE
```

构建需要 Zig 0.16.0。若现有 Zig 位于构建脚本默认目录之外，把 `ZIG` 设为其可执行文件的绝对路径。版本与归档校验见[工具来源与版本](../device/README.md#工具来源与版本)。本页的部署日志目录与工程模式备份之间无需共享。

## 部署方式

| 路径 | 使用场景 | 部署后的访问 |
|---|---|---|
| [开发调试](#开发调试) | 已全量部署，只测试后屏插件 | 保留工程 ADB |
| [全量部署](#全量部署) | 首次安装，或更新前后屏、后台、Log 运行库 | 保留工程 ADB |
| [切回日常模式](../device/recovery.md#切回日常模式) | 所有者明确要求恢复原厂引导，保留功能 | 进入 `production`，常规 USB ADB 通常不可用 |
| [应用层回退](#应用层回退) | 停用功能并恢复原厂前后屏插件 | 保留引导和锁状态 |
| [恢复原始锁状态](../device/recovery.md#恢复原始锁状态) | 应用回退后，完整恢复本机原始引导和锁状态 | 恢复本机原始访问状态 |

仓库没有已验证的 SD 卡、普通 USB 文件传输或 OTA 功能更新入口。USB 文件传输可取回照片、录像与启动取证。已在日常模式且无 ADB 时，先[重新取得工程访问](../device/README.md#从日常模式重新取得工程访问)。

### 开发调试

只在主机构建见[开发指南](../development/README.md#主机构建与测试)。只改后屏时，相机空闲且已全量部署当前后台后，从项目根执行：

```bash
bash deploy/deploy.sh "$SER" --rear-gui-only
```

这一分支只写入后屏插件并尝试重载后屏，写入的插件会保留在设备上。若相机是在充电引导后熄屏，脚本仅写入插件，在下次后屏 GUI 启动时加载。前屏、后台、Log 录像或双屏取景有改动时用全量部署。

拍照运行组件可用 `bash deploy/deploy.sh "$SER" --photo-runtime-only` 单独更新。此入口要求已完成全量部署。

部件级调试还有两个入口。[录像 Log 运行时脚本](../../deploy/video-log-runtime.sh)负责加载和重载已安装的相机运行时，`refresh` 会检查相机空闲，必要时重启相机服务。[RAW 预览压缩脚本](../../deploy/preview-compaction.sh)支持单独检查、首次安装和启停预览压缩服务。两者平时随全量部署处理。

### 全量部署

工程 ADB 的设备身份、root 和固件指纹已核对即可进入本节。相机应空闲，后屏处于亮屏取景。若这次要替换 Log 运行库，先从相机菜单选回一个原厂色彩档。

从使用旧运行路径或命令协议的版本切换时，先用设备上已安装的版本所对应的 `deploy/rollback.sh` 恢复原厂前后屏配置，再对当前版本做全量部署。首次启动后在色彩菜单里重新选定所需的 Log。仅更新后屏或照片组件要求相机已全量部署当前命令接口。

部署脚本初始化所需目录。它核对前后屏原厂插件配置的 SHA-256，首次安装自动保存本机原件，然后只替换两份配置各自的 `gui_image_loader_create` 项。更新时复用已验证的原厂备份，遇到未知配置会退出。已有安装可在更新前保存现有用户配置和前后屏配置供对照，并记录间隔开关与秒数、仅 RAW 和录像色彩的选中状态。

前后屏的目标配置由 [gui-config.py](../../deploy/gui-config.py) 从核验通过的设备原件生成。原厂镜像中的文件路径、离线提取方式和旧快照的来源见[固件参考文件](../findings/firmware-reference.md)。

在项目根运行以下命令，沿用本页开头设置的环境变量。脚本会核对固件、相机空闲、可用内存和温度，部署双屏插件和相机功能组件，并在需要时清除禁止待机调试位 `0x40000`。该位曾导致待机请求约十秒后超时重启，调试时也应保持该位为 0。

```bash
cd "$ROOT"
mkdir -p "$CASE/logs"
export ZIG_GLOBAL_CACHE_DIR="$CASE/cache/zig-global"
export ZIG_LOCAL_CACHE_DIR="$CASE/cache/zig-local"
if bash deploy/deploy.sh "$SER" > "$CASE/logs/deploy.log" 2>&1; then
    printf '0\n' > "$CASE/logs/deploy.exitcode"
else
    rc=$?; printf '%s\n' "$rc" > "$CASE/logs/deploy.exitcode"
    cat "$CASE/logs/deploy.log"; exit "$rc"
fi
cat "$CASE/logs/deploy.log"
```

构建脚本生成 GUI 插件及各相机功能的运行组件。保留部署日志并核对已装文件的哈希。两份屏幕插件应匹配同一份主机 GUI 产物。[构建脚本](../../gui/build.sh)

```bash
python3 - <<'PY'
from pathlib import Path
import os,hashlib
root=Path(os.environ['ROOT'])
for rel in ['gui/libmagicaction5_gui.so', 'daemon/libmagicaction5_video_log_native.so',
            'daemon/magicaction5.py', 'daemon/camera_control.py', 'daemon/control_socket.py',
            'daemon/video/color/video_color.py', 'daemon/photo/raw/preview_compactor.py']:
    p=root/rel; print(hashlib.sha256(p.read_bytes()).hexdigest(),rel)
PY
adb -s "$SER" shell 'cd /data/magicaction5 && sha256sum libmagicaction5_gui.so libmagicaction5_gui_front.so libmagicaction5_video_log_native.so magicaction5.py camera_control.py control_socket.py video/color/video_color.py preview_compactor.py'
adb -s "$SER" shell 'for status in /run/magicaction5-gui/status.json /run/magicaction5-gui-front/status.json /run/magicaction5/status.json; do cat "$status" && echo; done'
```

预期：GUI `attached=1,error=0`，daemon运行但未主动拍摄。**GUI的`shutter`是钩子安装布尔值，不是按键次数**；物理按键路径看daemon的KEY_RECORD启停日志。面板关闭时 `param/photo=0` 正常。

`/etc`为automount overlay，不能只看`enable`就断言冷启动可靠。现有插件worker会幂等start daemon，不要另造启动框架。

### 重启后验收

先确认无拍摄、媒体保存完成；Mac挂着相机盘时先安全弹出。重启只发一次，ADB断线期间读取失败不意味着重启失败，不反复重启去迎合脚本。

```bash
adb -s "$SER" shell cat /proc/sys/kernel/random/boot_id
adb -s "$SER" shell 'set -e; sync; reboot'
# 等相机正常启动、目标ADB重新在线；不要手动systemctl start来“验证自启”。
adb -s "$SER" shell cat /proc/sys/kernel/random/boot_id
adb -s "$SER" shell getprop persist.dji.gst_frwk.debug
adb -s "$SER" shell 'for status in /run/magicaction5-gui/status.json /run/magicaction5-gui-front/status.json /run/magicaction5/status.json; do cat "$status" && echo; done'
```

核对工程 ADB 恢复、新 `boot_id` 不同、禁止待机位仍为 0（或本来未配置），以及前后屏插件和后台自行恢复。先核对已保存的开关、间隔及色彩选择，再手动切换做功能测试。

实拍前先确认内部媒体已挂载且可用空间至少1GB；不足先由用户备份/整理，不为测试自动删照片：

```bash
adb -s "$SER" shell df -k /mnt/media_rw/emulated
```

- **间隔拍摄**。在普通拍照参数面板检查前后屏入口和设置，按实体快门启停，检查连续照片的稳态间隔。首拍由原生完成，停拍可能多一张原生照片。间隔开关打开时，再确认视频档实体快门仍正常启停录像。
- **仅 RAW**。用两块屏的原生格式菜单验证选择及持久化。单拍和间隔拍摄应只生成 DNG，并在其中嵌入小 JPEG 预览。
- **照片暂存**。在仅 RAW 单拍、间隔拍摄和待机时确认 `.magicaction5-photo-spool/frame.nv12` 不存在。拍摄 HEIC 或 HEIC+RAW 后确认回到待机时已清理全尺寸暂存。 [照片磁盘暂存](../development/README.md#照片磁盘暂存)
- **HEIC 连拍**。在普通拍照选择 HEIC 或 HEIC+RAW，用原厂定时连拍档位拍一组，等写完后核对张数。HEIC+RAW 的每次曝光应生成一对 HEIC 和 DNG。最长一组实测约 26 秒恢复空闲。[真机测试矩阵](../findings/heic-burst.md#heicraw-长连拍)
- **Live Photo 与计算摄影**。分别在单拍设为开启，再选任一连拍档位。前后屏参数面板应显示「不可用」，点按不改变原开关，快门仍走当前原厂连拍档位。切回单拍应恢复原来的开关状态。原来关着的选项也应保持关闭。[实测范围](../findings/heic-burst.md#live-photo-与计算摄影)
- **录像色彩与双屏取景**。在普通 Video Pro 的 4K59.94 档，用前后屏原生色彩菜单检查 D-Log M、D-Log 和 C-Log2。关闭「预览还原」时，D-Log 和 C-Log2 应显示各自的平坦取景。打开后，双屏保持 SDR，尤其检查从 D-Log M 切到 D-Log 时画面是否一次过渡。两个自定义档位还原后的中灰接近，可用亮部观察曲线差异。录制短片并核对 HEVC Main10 和完整解码。[真机验证记录](../findings/dlog.md#2026-12-06-双屏-log-预览与灰闪修复)

验收完成后保持工程 ADB 在线。若只是部署或继续开发，到这里结束。

## 应用层回退

这是应用层动作，需要 root ADB。处于 `production` 且无 ADB 时，先[重新取得工程访问](../device/README.md#从日常模式重新取得工程访问)。

脚本核对前后屏原厂配置和相机空闲状态。相机空闲并获批准后执行，随后核对两块屏的插件配置均为原厂，且两项附加服务均处于停止状态。

```bash
cd "$ROOT"
bash deploy/rollback.sh "$SER"
adb -s "$SER" shell sha256sum /etc/disp0_plugins_config.json /etc/disp1_plugins_config.json
adb -s "$SER" shell systemctl show magicaction5.service magicaction5-preview.service -p Id -p LoadState -p ActiveState
```

确认两个哈希与本机原厂备份一致、服务 `ActiveState=inactive`，且界面上的 MagicAction5 入口已消失。应用层回退到此结束，保留现有引导、锁状态、调试属性、照片和程序文件。
