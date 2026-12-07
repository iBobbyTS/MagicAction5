# 固件参考文件

本机参考文件归档在 `.agent-work/action5-archive/reference/`，可在该目录内用 `shasum -a 256 -c SHA256SUMS` 检查。已用 Action 5 Pro（AC204）原厂系统分区镜像 `.agent-work/debug/poweroff-retention/system-b-stock.bin` 对照。

| 参考文件 | 来源 |
|---|---|
| `agent.json`、`capability.json`、`cst_cases.json`、`dji.json`、`dji_cs_fst.conf`、`dji_default_camera_ov50h40_us.json`、`plugins.conf` | 原厂镜像的 `/system/etc/`，逐字节一致。 |
| `disp0_plugins_config.factory.json` | 原厂镜像的 `/etc/disp0_plugins_config.json`，逐字节一致。前屏原件为 `/etc/disp1_plugins_config.json`。 |
| `ew-classes.txt` | 从原厂 `/usr/bin/dji_gui_on_disp0` 的 `__vmt_` 符号生成，排序去重，排除基类 `XObject`。历史清单含 1,275 项和开头的空行。 |
| `topmode-list.txt` | 从镜像的 `/usr/lib/` 选择用于早期拍摄模式调查的 8 个库，按下方名称排序。 |
| `disp0_plugins_config.current.json` | 早期后屏安装后的对照文件。用现行脚本和同一原件离线生成的输出与它只差末尾的换行。 |

## 离线提取

在项目根执行，设置镜像路径后把所需文件解到新的本地目录。以下示例提取前后屏原厂配置、主摄默认配置和后屏 GUI。

```bash
IMAGE="$PWD/.agent-work/debug/poweroff-retention/system-b-stock.bin"
OUT="$(mktemp -d "$PWD/.agent-work/action5-reference.XXXXXX")"
7zz x "$IMAGE" "-o$OUT" etc/disp0_plugins_config.json etc/disp1_plugins_config.json \
    system/etc/dji_default_camera_ov50h40_us.json usr/bin/dji_gui_on_disp0
```

其他原厂配置按表中路径提取。重建 `ew-classes.txt` 时，可使用刚提取的后屏 GUI。

```bash
python3 - "$OUT/usr/bin/dji_gui_on_disp0" "$OUT/ew-classes.txt" <<'PY'
from pathlib import Path
import re
import sys

data = Path(sys.argv[1]).read_bytes()
symbols = set(re.findall(rb'(?<=\x00)__vmt_([A-Za-z0-9_]+)(?=\x00)', data))
symbols.discard(b"XObject")
Path(sys.argv[2]).write_bytes(b"\n" + b"\n".join(sorted(symbols)) + b"\n")
PY
```

`topmode-list.txt` 记录这 8 个库名，每行一个。

```text
libMediaServerDussDds.so
libdcam_cs_duss_proxy.so
libdcam_cs_topmode_common_still.so
libdcam_cs_topmode_common_video.so
libdcam_cs_topmode_lapse_video.so
libdcam_cs_topmode_timelapse.so
libdcam_duss_protocol_util.so
libdcam_duss_rpc.so
```

## 安装与回退

[部署手册](../deployment/README.md)是操作入口。[gui-config.py](../../deploy/gui-config.py)维护双屏配置的变换规则。首次部署核对设备原件哈希并保存备份，再为每块屏替换原厂图像加载器及其参数。回退时从设备备份恢复原始字节。离线检查或复盘可以留一份生成结果在私有目录，对照文件无需随代码提交。
