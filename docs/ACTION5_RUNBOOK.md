# Action 5 Pro 开发、部署与恢复手册

这是**唯一的现行执行入口**。研究历史见 [跟踪记录](./ACTION5_TRACK.md)，旧实现过程见 [历史复现记录](./ACTION5_REPRODUCTION.md)。不要把历史 A 槽模板、旧设置列表入口或截图调试命令拼进下面流程。

## 范围、终点与执行纪律

- 已实测：DJI Osmo Action 5 Pro / AC204，固件 **10.00.16.13**，macOS / Apple Silicon；本机活动槽 **B**、UFS 扇区4096字节。其他固件、A槽或不同布局不在本手册自动适配范围，发现不符即停止。
- 使用同一版本的源码、部署脚本和本手册。**首次安装和更新均以完成验证并保留工程 ADB 为默认终点。** 只有设备所有者明确要求「切回日常模式」，才单独恢复原厂 ABL，保留已装功能与现有 devinfo 锁状态。
- 所有设备写入、持久服务/GUI配置修改和重启测试须先获设备拥有者批准。EDL每笔写入单独确认；本手册不构成对代理的写入授权。不要一次性粘贴整篇，不做自动串行刷写。
- 版本冻结，不 OTA、不切槽、不写 GPT/XBL/DSP/校准/身份分区，不刷他人 userdata/devinfo，不为绕过不匹配修改指纹闸。所有恢复都用**本机原件**。本机实测未清空用户数据，但解锁/错误loader仍存在资料损失风险，照片也应事先另行备份，不能把“本路径不写媒体”当零风险保证。
- 物理操作前先停止拍摄；写入时电池装回且电量>50%，工程线直插Mac。任何异常发热、供电不稳、尺寸/哈希/回读不符，立即停止，不靠重试别的地址解决。

| 你现在的状态 | 使用路径 |
|---|---|
| 全原厂，devinfo 原始 0/0，尚未安装 | 从[准备主机](#准备主机和独立工作目录)开始，备份并取得工程访问，然后[全量部署](#全量部署) |
| 工程 ADB 在线 | 核对相机身份和指纹后，按[部署方式](#部署方式)选择入口 |
| 处于 `production` 且无 ADB，需要更新或回退 | [从日常模式重新取得工程访问](#从日常模式重新取得工程访问)，继续使用最初原始备份 |
| 所有者明确要求切回日常模式 | [单独恢复原厂引导](#切回日常模式)，保留已装功能 |
| 锁状态、活动槽或原始备份来源不清楚 | 停止写入，先做只读调查；不把当前读回伪称原始备份 |

## 准备主机和独立工作目录

先满足主机基础条件，再运行下面的工作目录块：
- Apple Silicon，`uname -m`应为`arm64`；x86包及其他平台不在本机实测范围。
- 已安装Apple Command Line Tools（可用`xcode-select -p`确认；缺少时由用户执行`xcode-select --install`并完成系统提示）。
- 已按 [Homebrew官网](https://brew.sh/) 的来源说明准备brew；人工批准主机安装后执行`brew install git libusb`。
- 准备Python3，本机实测为Anaconda发行的3.13.2；也可从 [Python官方版本页](https://www.python.org/downloads/release/python-3132/) 获取相应发行包再验证。**本手册主机脚本需Python>=3.11**（使用hashlib.file_digest），不能把EDL自身的>=3.10要求当成本手册全部脚本的下限。
- 在当前终端确认`git --version`、`python3 --version`及`python3 -c 'import sys; assert sys.version_info >= (3,11)'`通过；不要替换系统Python来凑版本。不同发行/新依赖环境仍须先通过只读GPT预检，未在本轮重装保证。

先取得包含本手册和配套文件的本项目Git工作树，在项目目录打开终端；不是用户HOME、工具仓库或只剩旧提交的源码包。以下命令均在 **Bash** 中逐块执行，不在相机终端执行。macOS默认zsh用户先输入 `bash`。同一会话保留变量；新终端在项目根 `source .agent-work/tmp/action5-reproduce/env.sh` 恢复路径，但**每次进EDL仍须重新核对身份/GPT**，不继承旧写入许可。

```bash
set -euo pipefail
umask 077
export ROOT="$(git rev-parse --show-toplevel)"
cd "$ROOT"
# EDL用英文逗号分隔多分区输出，本文不支持目录路径含逗号/换行；不自动迁移已有项目。
python3 -c 'import os; assert not any(ord(c) in (44,10,13) for c in os.environ["ROOT"]), "项目路径含EDL分隔符，停止"'
test -f gui/build.sh && test -f daemon/magiclapse.service
test -f deploy/boot-evidence.sh && test -f deploy/boot-evidence.conf
export CASE="$ROOT/.agent-work/tmp/action5-reproduce"
test ! -e "$CASE"   # 已有目录就停；维护时加载原env，不覆盖旧备份
mkdir -p "$CASE"/tools "$CASE"/incoming "$CASE"/reads "$CASE"/logs
chmod 700 "$CASE"
export TOOLS="$CASE/tools"
export EDL_REPO="$TOOLS/edl-tool"
export EDL_PY="$TOOLS/edl-venv/bin/python"
export LOADER="$TOOLS/loader/RedMagicCommon_8Gen2_devprg"
export FACTORY_ABL="$TOOLS/img-unlock/abl-factory.img"
export BACKUP="$CASE/backup-action5pro"
export SER=123456789ABCDEF
export ZIG="$TOOLS/zig-aarch64-macos-0.16.0/zig"
{
    printf 'set -euo pipefail\numask 077\n'
    for key in ROOT CASE TOOLS EDL_REPO EDL_PY LOADER FACTORY_ABL BACKUP SER ZIG; do
        printf 'export %s=%q\n' "$key" "${!key}"
    done
} > "$CASE/env.sh"
printf '保存的环境文件：%s\n' "$CASE/env.sh"
```

**预期**：新工作目录为空，源代码和两份诊断文件在项目中。后续日志/镜像只放此目录，不用系统临时目录，也不提交原始设备数据。

### 工具来源与版本

| 工具/文件 | 实测版本或硬性校验 |
|---|---|
| Python | 主机/EDL venv实测3.13.2；本手册主机段需>=3.11，EDL项目自身声明>=3.10 |
| EDL | [bkerler/edl](https://github.com/bkerler/edl)，提交 `2f8e89a848afaaef68997fcbcb5b178d958d497b`，客户端3.62 |
| USB依赖 | libusb实测1.0.30、pyusb1.3.1；venv中pycryptodome实测4.4.0 |
| Zig | 0.16.0，macOS arm64归档内目录 `zig-aarch64-macos-0.16.0` |
| Zig归档SHA256 | `b23d70deaa879b5c2d486ed3316f7eaa53e84acf6fc9cc747de152450d401489`，已核对归档内zig与实机所用二进制相同 |
| Firehose | 1768340 bytes，SHA256 `b85fb0e651f88f12e3c9b7b56c0f7229449c410f87fc20c6bc35698516383297` |
| 工程ABL | 1048576 bytes，SHA256 `658af73f3319af4c07c733fe6ad184f68c299b678819815bbdacbaaff3b12466` |

新机安装模板如下；安装会联网/执行包构建，人工确认来源后再运行。本次补文档**没有重装依赖**，不是对任意新环境的安装保证。优先使用已核验的同版本工具副本。

```bash
brew list --versions libusb git
python3 --version
git clone --recursive https://github.com/bkerler/edl.git "$EDL_REPO"
git -C "$EDL_REPO" checkout 2f8e89a848afaaef68997fcbcb5b178d958d497b
git -C "$EDL_REPO" submodule update --init --recursive
python3 -m venv "$TOOLS/edl-venv"
"$EDL_PY" -m pip install "$EDL_REPO"
git -C "$EDL_REPO" rev-parse HEAD
```

Capstone/Keystone缺失曾显示为可选警告，本路径不用反汇编插件；USB后端/依赖导入失败则停，不对设备试写排查。

从 [Zig官网](https://ziglang.org/download/) 获取0.16.0的macOS arm64归档，保存为 `$CASE/incoming/zig.tar.xz`。只在哈希相符后解压：

```bash
python3 - "$CASE/incoming/zig.tar.xz" <<'PY'
from pathlib import Path
import hashlib, sys
assert hashlib.sha256(Path(sys.argv[1]).read_bytes()).hexdigest() == 'b23d70deaa879b5c2d486ed3316f7eaa53e84acf6fc9cc747de152450d401489'
PY
tar -xJf "$CASE/incoming/zig.tar.xz" -C "$TOOLS"
"$ZIG" version  # 预期0.16.0；不同就停
```

### 取得已验证loader和工程ABL

来源为 [Alliot的本机同版本解锁教程](https://blog.alliot.tech/post/osmo-action5pro-unlock-bootloader-adbd) 附件，或此前已核验的合法离线副本。本仓库不分发第三方固件；**同SoC不保证任意loader安全**。

将附件存成 `$CASE/incoming/action5pro-unlock-files.zip`。附件仅需这两项，不导入任何人的userdata/devinfo：

```bash
unzip "$CASE/incoming/action5pro-unlock-files.zip" \
    'loader/RedMagicCommon_8Gen2_devprg' 'img-unlock/abl-factory.img' -d "$TOOLS"
```

### 工具与镜像只读复核（可重复使用）

首次取得后、每次工程ABL写前、维护复用旧工具时，都可直接运行此完整块；不重装、不解压、不接触设备。原始工具有本地源码补丁时先停，不把锁定提交号当作包含补丁的完整说明。

```bash
test "$(git -C "$EDL_REPO" rev-parse HEAD)" = 2f8e89a848afaaef68997fcbcb5b178d958d497b
git -C "$EDL_REPO" diff --quiet
git -C "$EDL_REPO" diff --cached --quiet
"$EDL_PY" --version
test "$("$ZIG" version)" = 0.16.0
python3 - <<'PY'
from pathlib import Path
import os, hashlib
for key, size, digest in [
    ('LOADER', 1768340, 'b85fb0e651f88f12e3c9b7b56c0f7229449c410f87fc20c6bc35698516383297'),
    ('FACTORY_ABL', 1048576, '658af73f3319af4c07c733fe6ad184f68c299b678819815bbdacbaaff3b12466'),
]:
    p = Path(os.environ[key]); data = p.read_bytes()
    assert len(data) == size and hashlib.sha256(data).hexdigest() == digest, key
    print(key, len(data), digest)
PY
```

**停止条件**：获取来源不明、归档已有文件导致覆盖提示、长度/哈希不符。不要继续，也不找“差不多”的替代镜像。

## 进入EDL，绑定正确设备和当前B槽

这一步需要人工：正常停止拍摄并关机，屏幕完全黑后取下电池；工程线USB-A直插Mac，按住线上按钮插入相机Type-C；确认9008黑屏后松按钮、装回电池。若Mac原来挂载相机卷，先安全弹出再拔线。

```bash
# 每次重新进入EDL都执行本块；EDL缓存/日志也只能生成在工作区。
cd "$CASE"
# 清掉旧扇区变量，防止误用上次会话。
unset LUN ABL_START ABL_SECTORS DEVINFO_START DEVINFO_SECTORS USERDATA_BYTES
export READS="${CASE:?}/reads/edl-$(date -u +%Y%m%dT%H%M%SZ)"
test ! -e "$READS"
mkdir -p "$READS"
ioreg -p IOUSB -l -w 0 | grep -i QUSB_BULK
"$EDL_PY" "$EDL_REPO/edl.py" printgpt --memory=ufs --loader="$LOADER" \
    > "$READS/current-gpt.log" 2>&1
cat "$READS/current-gpt.log"
```

此处读日志是操作者步骤，不是仅凭进程退出码判断。只允许一台目标9008设备；Pocket或其他ADB设备可以存在，但绝不对它们发命令。核对USB产品名与Sahara chip serial对应同一台相机；本机例为 `QUSB_BULK_CID:<CID>_SN:<CHIP_SERIAL>` / `<SAHARA_SERIAL>`。重新插线/重进EDL必须重新核对。

**只在当前输出满足下表时，才采用紧随其后的本机B槽变量**。Offset/Length是字节，除以4096才是扇区；不要把字节地址传给`ws`。

| 项 | 本机已测值 |
|---|---|
| 存储 | UFS，block_size=4096，6个物理LUN |
| abl_b | LUN4，Active True，Offset `0x2e747000`，Length `0x100000` |
| devinfo | LUN4，Offset `0x3a888000`，Length `0x1000` |
| userdata | LUN0，Offset `0xe8287b000`，Length `0x6380000` |

```bash
export LUN=4 ABL_START=190279 ABL_SECTORS=256
export DEVINFO_START=239752 DEVINFO_SECTORS=1
export USERDATA_BYTES=104333312
```

**Active A、布局不同、型号/固件不符、身份不明确均停止。** 不切到A凑模板，不写非活动槽，不用本机数值自动适配其他设备。重进EDL后重读GPT、重新人工确认这些变量；路径环境文件刻意不保存它们。

## 备份本机原件，建立独立外置副本

这是**关键分区与userdata备份，不是整机全量镜像**。下列大分区被跳过；其中照片所在emulated须另行文件备份。本路径不修改它们，也不承诺这些分区损坏时能靠小分区备份救回。

```bash
test ! -e "$BACKUP"
mkdir -p "$BACKUP"
"$EDL_PY" "$EDL_REPO/edl.py" rl "$BACKUP" --memory=ufs --loader="$LOADER" \
    --skip=system_a,system_b,emulated,userdata,blackbox,blackbox_upgrade,rawdump \
    > "$CASE/logs/backup-read.log" 2>&1
mkdir -p "$BACKUP/lun0"
"$EDL_PY" "$EDL_REPO/edl.py" r userdata "$BACKUP/lun0/userdata.bin" \
    --memory=ufs --lun=0 --loader="$LOADER" > "$CASE/logs/userdata-read.log" 2>&1
python3 - <<'PY'
from pathlib import Path
import os, hashlib
root = Path(os.environ['BACKUP'])
for rel, size in [('lun4/abl_b.bin',1048576), ('lun4/devinfo.bin',4096), ('lun0/userdata.bin',104333312)]:
    assert (root/rel).stat().st_size == size, rel
assert hashlib.sha256((root/'lun4/abl_b.bin').read_bytes()).hexdigest() == 'c7e1b5c33a4ef860e5f8085cba5340694c93f1a56b79b25a667a5a1a296cb469', '原始ABL不属于已测基线，停止，不能换成别人备份继续'
entries = []
for p in sorted(root.rglob('*')):
    assert not p.is_symlink(), p
    if p.is_file() and p.name != 'SHA256SUMS':
        with p.open('rb') as f: digest = hashlib.file_digest(f, 'sha256').hexdigest()
        entries.append(digest + '  ' + p.relative_to(root).as_posix())
(root/'SHA256SUMS').write_text('\n'.join(entries)+'\n')
print('原始文件数:', len(entries))
PY
```

人工检查两份read日志有完整Dumped记录、无失败，关键文件长度正确。原始备份目录此后只读使用，解锁副本/临时读回放CASE其他目录，不混进原始备份。

指定**真实已挂载的独立外置物理盘**。下面示例路径须替换，不允许在不存在的`/Volumes/YourDisk`上自动创建假外置备份：

```bash
export EXTERNAL_BACKUP='/Volumes/YourDisk/action5-original-backup'  # 先替换真实路径
# 用diskutil信息人工确认该父目录确属独立外置介质，不是内置盘的另一目录/卷。
diskutil info "$(dirname "$EXTERNAL_BACKUP")"
test -d "$(dirname "$EXTERNAL_BACKUP")"
test ! -e "$EXTERNAL_BACKUP"
cp -R "$BACKUP" "$EXTERNAL_BACKUP"
for VERIFY_BACKUP in "$BACKUP" "$EXTERNAL_BACKUP"; do
    VERIFY_BACKUP="$VERIFY_BACKUP" python3 - <<'PY'
from pathlib import Path
import os, hashlib
root = Path(os.environ['VERIFY_BACKUP'])
for line in (root/'SHA256SUMS').read_text().splitlines():
    digest, rel = line.split('  ', 1)
    path = root/rel
    assert not path.is_symlink() and path.is_file(), rel
    with path.open('rb') as f: actual = hashlib.file_digest(f,'sha256').hexdigest()
    assert actual == digest, rel
print('全部通过:', root)
PY
done
printf 'export EXTERNAL_BACKUP=%q\n' "$EXTERNAL_BACKUP" >> "$CASE/env.sh"
```

清单路径相对**各自备份目录**，与当前shell工作目录无关。副本未核验、原件不明、仅有别人备份，均不写入。记录本机原始ABL/devinfo的完整哈希；上述完整`c7e1b5c3…b469`用于识别本机已测B槽基线，不是跨设备可刷的“通用官方备份”。不匹配就停止适配评估，绝不能拿别人的匹配文件盖上来继续。外置副本须离线或加密保管；exFAT不提供可靠的POSIX权限，不能仅靠chmod保护其中身份/密钥数据。

### 每笔写入前复查原件（仅主机读取）

后续每笔EDL写入前先完成本块，再核对该次fresh GPT和分区写前回读；新终端的env应已有真实外置路径。外盘未挂载、原件不匹配或两个副本哈希不同就停，不重生成清单来“修复”错误。

```bash
python3 - <<'PY'
from pathlib import Path
import os,hashlib
roots=[Path(os.environ['BACKUP']),Path(os.environ['EXTERNAL_BACKUP'])]
known=[]
for root in roots:
    manifest={}
    for line in (root/'SHA256SUMS').read_text().splitlines():
        digest,rel=line.split('  ',1)
        # 新清单相对备份根；本机旧清单相对其父目录，带固定backup-action5pro/前缀。
        if rel.startswith('backup-action5pro/'):
            rel=rel[len('backup-action5pro/'):]
        if rel in ('lun4/abl_b.bin','lun4/devinfo.bin'):
            assert rel not in manifest,'重复原件条目，停止'
            manifest[rel]=digest
    values={}
    for rel,size in [('lun4/abl_b.bin',1048576),('lun4/devinfo.bin',4096)]:
        # 只读取这两个固定原件，不按清单中的任意路径遍历或越界。
        p=root/rel; assert not p.is_symlink() and p.stat().st_size==size,rel
        actual=hashlib.sha256(p.read_bytes()).hexdigest()
        assert actual==manifest[rel],rel
        values[rel]=actual
    known.append(values)
assert known[0]==known[1]
print('本机/外置原件一致:',known[0])
PY
```

## 从本机原件生成两字节解锁副本

全原厂入口应是原始0/0；不符合就停，改用“维护访问”而不是覆盖原件。

```bash
python3 - <<'PY'
from pathlib import Path
import os, hashlib
src=Path(os.environ['BACKUP'])/'lun4/devinfo.bin'
out=Path(os.environ['CASE'])/'devinfo-unlocked.bin'
data=src.read_bytes()
assert len(data)==4096 and data.startswith(b'ANDROID-BOOT!')
assert data[0x10]==data[0x18]==0 and not out.exists()
patched=bytearray(data); patched[0x10]=patched[0x18]=1
assert [i for i,(a,b) in enumerate(zip(data,patched)) if a!=b]==[0x10,0x18]
out.write_bytes(patched)
print('原件:',hashlib.sha256(data).hexdigest())
print('副本:',hashlib.sha256(patched).hexdigest())
PY
```

## 临时工程访问：两笔独立写入

每笔下方的写入命令都属于H3，**先人工核准目标/源/大小/当前状态，再逐笔执行**。每次重新进入EDL，都回到“绑定设备和当前B槽”重读GPT。没有对下一笔的默许。

### 写devinfo，仅修改本机两个解锁标志

```bash
"$EDL_PY" "$EDL_REPO/edl.py" r devinfo "$READS/devinfo-before-unlock.bin" \
    --memory=ufs --lun="$LUN" --loader="$LOADER"
cmp "$READS/devinfo-before-unlock.bin" "$BACKUP/lun4/devinfo.bin"
# 人工批准这一笔后，才执行下一条ws。
"$EDL_PY" "$EDL_REPO/edl.py" ws "$DEVINFO_START" "$CASE/devinfo-unlocked.bin" \
    --memory=ufs --lun="$LUN" --loader="$LOADER"
"$EDL_PY" "$EDL_REPO/edl.py" r devinfo "$READS/devinfo-after-unlock.bin" \
    --memory=ufs --lun="$LUN" --loader="$LOADER"
cmp "$READS/devinfo-after-unlock.bin" "$CASE/devinfo-unlocked.bin"
```

`cmp`必须0，4096字节且只有0x10/0x18与原件不同。任何不符保持现场，不接着写ABL或重启。若此时暂停，明确设备已经解锁，不再称全原厂。

### 写工程ABL到当前活动B槽

```bash
"$EDL_PY" "$EDL_REPO/edl.py" r abl_b "$READS/abl-before-engineering.bin" \
    --memory=ufs --lun="$LUN" --loader="$LOADER"
cmp "$READS/abl-before-engineering.bin" "$BACKUP/lun4/abl_b.bin"
# 重做“取得loader和工程ABL”中的长度/哈希核验，人工另行批准这一笔。
"$EDL_PY" "$EDL_REPO/edl.py" ws "$ABL_START" "$FACTORY_ABL" \
    --memory=ufs --lun="$LUN" --loader="$LOADER"
"$EDL_PY" "$EDL_REPO/edl.py" r abl_b,devinfo \
    "$READS/engineering-abl.bin,$READS/engineering-devinfo.bin" \
    --memory=ufs --lun="$LUN" --loader="$LOADER"
cmp "$READS/engineering-abl.bin" "$FACTORY_ABL"
cmp "$READS/engineering-devinfo.bin" "$CASE/devinfo-unlocked.bin"
"$EDL_PY" "$EDL_REPO/edl.py" reset --resetmode=reset --loader="$LOADER"
```

**预期**：相机正常启动。reset可能在USB断连时打印USBError；不能因此盲目重发。若前台客户端不退出，先在相机屏幕/另一个终端的只读USB枚举中确认设备已离开9008并正常启动，再在原终端按一次Ctrl+C停止**这个前台客户端**；不使用killall或杀全局ADB server。若严格错误处理让Bash退出，重新进入Bash并source保存的env即可，**不是再发一次reset**。未确认目标状态则保留日志、停止人工判断。不要遗留会在后续EDL会话继续操作的旧客户端；后文所有reset都适用此规则。

## 核对root、模式和两项固件指纹

相机正常进入界面后检查。始终指定SER，不杀全局ADB server，不对另一台Pocket发命令。

```bash
adb devices -l
adb -s "$SER" shell id
adb -s "$SER" shell cat /proc/cmdline
adb -s "$SER" shell sha256sum /usr/bin/dji_gui_on_disp0 /usr/lib/libdcam_camera_service_client.so
```

必须同时满足：只有一台本次操作的同SER目标、设备product为`qcs8550_ac204`、UID0、`mp_state=engineering`、`secure_debug=1`，以及下表。若多个同SER的Action 5同时在线，先由用户断开不参与者，不用裸ADB或试别的设备代替：

| 文件 | 实测SHA256，必须匹配 |
|---|---|
| 后屏GUI | `30eb933b1c2315984e150885124d277c13c1cef3194ba6c08cb3d4d1f6656db1` |
| camera client库 | `98731a8252ee1d1e557af05e3369d33192b9c25142e97513c774f47c16bf27fa` |

无ADB先检查当前枚举/启动状态，不刷userdata“开ADB”；指纹不匹配停止，不改闸绕过。

## 部署方式

| 路径 | 使用场景 | 部署后的访问 |
|---|---|---|
| [开发调试](#开发调试) | 已全量部署，只测试后屏插件 | 保留工程 ADB |
| [全量部署](#全量部署) | 首次安装，或更新前后屏、后台、D-Log 库 | 保留工程 ADB |
| [切回日常模式](#切回日常模式) | 所有者明确要求恢复原厂引导，保留功能 | 进入 `production`，常规 USB ADB 通常不可用 |
| [应用层回退](#应用层回退) | 停用功能并恢复原厂前后屏插件 | 保留引导和锁状态 |
| [恢复原始锁状态](#恢复原始锁状态) | 应用回退后，完整恢复本机原始引导和锁状态 | 恢复本机原始访问状态 |

仓库没有已验证的 SD 卡、普通 USB 文件传输或 OTA 功能更新入口。USB 文件传输可取回照片、录像与启动取证。已在日常模式且无 ADB 时，先[重新取得工程访问](#从日常模式重新取得工程访问)。

### 开发调试

只在主机构建可运行 `bash gui/build.sh`，产出 GUI 与 D-Log 库。只改后屏时，相机空闲且已全量部署当前后台后，从项目根执行：

```bash
bash deploy/deploy.sh "$SER" --rear-gui-only
```

这一分支只写入后屏插件并尝试重载后屏，写入的插件会保留在设备上。若相机是在充电引导后熄屏，脚本仅写入插件，在下次后屏 GUI 启动时加载。前屏、后台或 D-Log 库有改动时用全量部署。

部件级调试还有两个入口。[D-Log 运行时脚本](../deploy/dlog-runtime.sh)负责加载和重载已安装的相机运行时，`refresh` 会检查相机空闲，必要时重启相机服务。[RAW 预览压缩脚本](../deploy/preview-compaction.sh)支持单独检查、首次安装和启停预览压缩服务。两者平时随全量部署处理。

### 全量部署

工程 ADB 的设备身份、root 和固件指纹已核对即可进入本节。相机应空闲，后屏处于亮屏取景。若这次要替换正在使用的 D-Log 库，先从相机菜单选回一个原厂色彩档。

部署脚本初始化所需目录。它核对前后屏原厂插件配置的 SHA-256，首次安装自动保存本机原件，然后只替换两份配置各自的 `gui_image_loader_create` 项。更新时复用已验证的原厂备份，遇到未知配置会退出。已有安装可在更新前保存现有用户配置和前后屏配置供对照，并记录间隔开关与秒数、仅 RAW 和 D-Log 的选中状态。

在项目根运行以下命令。沿用准备阶段的 `SER`、`ZIG` 和工作目录 `CASE`。脚本会核对固件、相机空闲、可用内存和温度，部署双屏与三个功能，并在需要时只清除禁止待机调试位 `0x40000`。该位曾导致待机请求约十秒后超时重启；做调试时也应保持该位为 0。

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

[构建脚本](../gui/build.sh) 生成 GUI 和 D-Log 两个库。保留部署日志并核对已装文件的哈希。两份屏幕插件应匹配同一份主机 GUI 产物。

```bash
python3 - <<'PY'
from pathlib import Path
import os,hashlib
root=Path(os.environ['ROOT'])
for rel in ['gui/libmagiclapse_gui.so', 'daemon/libmagiclapse_dlog.so',
            'daemon/magiclapse.py', 'daemon/camera_control.py', 'daemon/control_socket.py',
            'daemon/video_color.py', 'daemon/preview_compactor.py']:
    p=root/rel; print(hashlib.sha256(p.read_bytes()).hexdigest(),rel)
PY
adb -s "$SER" shell 'cd /data/magiclapse && sha256sum libmagiclapse_gui.so libmagiclapse_gui_front.so libmagiclapse_dlog.so magiclapse.py camera_control.py control_socket.py video_color.py preview_compactor.py'
adb -s "$SER" shell 'for status in /run/magiclapse-gui/status.json /run/magiclapse-gui-front/status.json /run/magiclapse/status.json; do cat "$status" && echo; done'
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
adb -s "$SER" shell 'for status in /run/magiclapse-gui/status.json /run/magiclapse-gui-front/status.json /run/magiclapse/status.json; do cat "$status" && echo; done'
```

核对工程 ADB 恢复、新 `boot_id` 不同、禁止待机位仍为 0（或本来未配置），以及前后屏插件和后台自行恢复。先核对已保存的开关、间隔及色彩选择，再手动切换做功能测试。

实拍前先确认内部媒体已挂载且可用空间至少1GB；不足先由用户备份/整理，不为测试自动删照片：

```bash
adb -s "$SER" shell df -k /mnt/media_rw/emulated
```

- **间隔拍摄**。在普通拍照参数面板检查前后屏入口和设置，按实体快门启停，检查连续照片的稳态间隔。首拍由原生完成，停拍可能多一张原生照片。间隔开关打开时，再确认视频档实体快门仍正常启停录像。
- **仅 RAW**。用两块屏的原生格式菜单验证选择及持久化。实拍应保留约 80 MB 的 DNG 和机内预览 JPEG。
- **D-Log**。在已验证的普通 Video Pro 4K59.94 档检查前后屏原生色彩菜单和「预览还原」开关。录制短片核对 HEVC Main10 和完整解码。

验收完成后保持工程 ADB 在线。若只是部署或继续开发，到这里结束。

## 切回日常模式

**只有设备所有者明确要求切回日常模式并单独批准引导写入时，才执行本节。** 正常开发与部署在工程 ADB 下完成验证后结束。

### 一次性启动取证

若计划切回日常模式，在工程 ADB 在线时安装 [boot-evidence.sh](../deploy/boot-evidence.sh) 和 [drop-in](../deploy/boot-evidence.conf)，用于核对切换后的启动模式和属性。它们读事实后退出，不连接camera API，不常驻、不从媒体读指令；取证失败不能阻止daemon启动。

```bash
adb -s "$SER" shell 'set -e; mkdir -p /etc/systemd/system/magiclapse.service.d /data/magiclapse/boot-evidence; chmod 700 /data/magiclapse/boot-evidence'
adb -s "$SER" push "$ROOT/deploy/boot-evidence.sh" /data/magiclapse/boot-evidence.sh
adb -s "$SER" push "$ROOT/deploy/boot-evidence.conf" /etc/systemd/system/magiclapse.service.d/boot-evidence.conf
adb -s "$SER" shell 'set -e; chmod 644 /data/magiclapse/boot-evidence.sh /etc/systemd/system/magiclapse.service.d/boot-evidence.conf; /bin/sh -n /data/magiclapse/boot-evidence.sh'
```

它按boot_id保存 `/data/magiclapse/boot-evidence/boot-UUID.txt`，内部媒体已挂载时复制到 `DCIM/MAGICLAPSE_BOOT_UUID.txt`。**完整性标记只是写到末尾，不代表每个读数有效**，必须检查实际字段。记录含机身身份，勿随照片公开分享；本机已验终态保留这两项诊断。可选不安装，但此时不能宣称用本文方法证明了无ADB的production/属性状态。

### 在工程态验证启动记录导出

启动记录私有原件可先用ADB读取。媒体可用后手动再运行同一只读脚本可补导出已存在的原件；**它不重采集同boot_id，改属性后必须新boot验证，不能拿旧原件当新值**。

```bash
adb -s "$SER" shell 'set -e; /bin/sh /data/magiclapse/boot-evidence.sh; sync'
```

人工选USB“文件传输”，从Mac实际相机卷的DCIM读取 `MAGICLAPSE_BOOT_当前UUID.txt`，保存到CASE；核对boot_id、工程模式和属性禁待机位为0，以及与私有原件一致。Mac不一定已经挂载，USB识别到相机/进入选择框不算文件传输成功；不要猜固定卷名或用文件修改时间代替boot_id。

无新记录、媒体未挂载、字段失败，就先停在工程态排查。不要恢复原厂ABL后才发现没有取证路径，也不要为抓屏再次打开禁止待机位。

### 仅恢复原厂 ABL

这一步保留已装功能、用户配置和 devinfo 锁状态。Mac 先安全弹出相机盘。工程ADB在线时可单次尝试 `adb -s "$SER" reboot edl`（本机已验证），必须实际看到9008并核对身份；不支持就停止该尝试，改人工工程线，不把ADB消失当进入EDL。

重进EDL后：重读GPT并确认活动B/布局；本机原始备份清单仍匹配、双份可用。当前ABL必须匹配工程镜像，devinfo匹配本机unlocked副本；每个临时读回使用未存在的新文件名，不覆盖前次证据。

```bash
"$EDL_PY" "$EDL_REPO/edl.py" r abl_b,devinfo \
    "$READS/before-stock-abl.bin,$READS/before-stock-devinfo.bin" \
    --memory=ufs --lun="$LUN" --loader="$LOADER"
cmp "$READS/before-stock-abl.bin" "$FACTORY_ABL"
cmp "$READS/before-stock-devinfo.bin" "$CASE/devinfo-unlocked.bin"
# 人工单独批准：仅写回本机最初的活动B槽ABL，不写devinfo。
"$EDL_PY" "$EDL_REPO/edl.py" ws "$ABL_START" "$BACKUP/lun4/abl_b.bin" \
    --memory=ufs --lun="$LUN" --loader="$LOADER"
"$EDL_PY" "$EDL_REPO/edl.py" r abl_b,devinfo \
    "$READS/stock-abl.bin,$READS/stock-devinfo.bin" \
    --memory=ufs --lun="$LUN" --loader="$LOADER"
cmp "$READS/stock-abl.bin" "$BACKUP/lun4/abl_b.bin"
cmp "$READS/stock-devinfo.bin" "$READS/before-stock-devinfo.bin"
"$EDL_PY" "$EDL_REPO/edl.py" reset --resetmode=reset --loader="$LOADER"
```

两项都逐字节匹配才启动。**不执行恢复锁定/fastboot lock，不停用MagicLapse，不还原用户配置，不把属性设回0x40000**。常规USB ADB此后可能不枚举，这不是失败，也不是production证明。

### 日常模式验收

先正常启动，不拍摄；USB文件传输取回**新boot_id**的文本。必须实际看到：
- `mp_state=production`、`androidboot.secure_debug=0`；
- 禁止待机属性位为0；若空且已确认是原厂未设置默认，按未设置记录，不伪填0；
- 开机取证在新启动自动产生、界面入口/“开 / 20秒”自己保留。不能手动补开启后再说配置持久。

本机已验新记录：冷开机的production/debug0/vbat_mode、属性0；当前devinfo仍1/1。`secure_debug=0`不等于全机无root进程，原厂GUI/unit本来以root运行。

最终依次进行下列人工验收，并把观察与照片分开保存：
1. Mac安全弹出相机盘，再拔插USB选择**仅充电**；确保没有挂载的数据盘。普通拍照参数面板确认原配置保留，按快门做至少3次的20秒间隔拍摄，再按一次停止，等5秒保存。
2. USB仍接着且仅充电，从唤醒拍摄页长按电源关机，至少60秒不按键。只显示充电图标/动画可以；不得完整重启或自动回拍摄页。
3. 正常开机/唤醒回拍摄页，再拔USB；保持电池装着，长按关机观察至少60秒。**保持期不能取电池，否则会掩盖自启。**
4. 只有纯电池保持通过，才取下电池5秒、装回并正常开机；检查入口/开关/间隔自动保留。
5. 最后普通文件传输取回新启动文本及照片，确认实际模式/属性和JPG尺寸、配对DNG、稳态时间差。若走原厂休眠恢复而boot_id未变，不能冒充又一次新的Linux初始化。

短按电源是待机；待机黑屏先唤醒，不能直接长按后把黑屏当关机。**ADB断开、屏幕黑或充电图标均不是单独的断电证据**。任一项失败就保留现场，不重复随机按键、刷写或relock。

日常正常开机后从上述参数面板使用MagicLapse，无需电脑常驻。已验范围为停止拍摄后的关机；拍摄中关机、长期耐久/功耗、其他固件、relock后保留应用均未验证。

## 从日常模式重新取得工程访问

当前production没有ADB时，先保存现有照片/日志与最初原件。**下面第一块仅适用于曾按本手册创建过env的安装。** 不要重跑“创建初装目录/读取原始备份”，而是在项目根加载最初env，再建立新的维护工作区；沿用经过校验的工具和**最初BACKUP**。若没有这个env，使用紧随其后的“已有旧档案”分支，两个分支只选一个：

```bash
source .agent-work/tmp/action5-reproduce/env.sh
export CASE="$ROOT/.agent-work/tmp/action5-maintenance-$(date -u +%Y%m%dT%H%M%SZ)"
test ! -e "$CASE"
mkdir -p "$CASE"/reads "$CASE"/logs "$CASE"/before-update
chmod 700 "$CASE"
{
    printf 'set -euo pipefail\numask 077\n'
    for key in ROOT CASE TOOLS EDL_REPO EDL_PY LOADER FACTORY_ABL BACKUP SER ZIG; do
        printf 'export %s=%q\n' "$key" "${!key}"
    done
} > "$CASE/env.sh"
printf 'export EXTERNAL_BACKUP=%q\n' "${EXTERNAL_BACKUP:?}" >> "$CASE/env.sh"
```

**已有旧档案但没有上述env（例如本机早期安装）**：先满足主机基础条件，在项目Git工作树的Bash终端执行下面这个替代分支。逐项输入自己保存的真实绝对路径，不需要聊天中的个人路径；本机私有档案另有工件索引，原始备份不能用当前1/1读回替代。

```bash
set -euo pipefail
umask 077
export ROOT="$(git rev-parse --show-toplevel)"
export CASE="$ROOT/.agent-work/tmp/action5-maintenance-$(date -u +%Y%m%dT%H%M%SZ)"
test ! -e "$CASE"
read -r -p '已核验EDL源码目录绝对路径: ' EDL_REPO
read -r -p 'EDL venv的python绝对路径: ' EDL_PY
read -r -p '已核验loader绝对路径: ' LOADER
read -r -p '已核验工程ABL绝对路径: ' FACTORY_ABL
read -r -p '最初原始备份目录绝对路径: ' BACKUP
read -r -p '独立外置原始备份目录绝对路径: ' EXTERNAL_BACKUP
read -r -p 'Zig0.16.0可执行文件绝对路径: ' ZIG
export EDL_REPO EDL_PY LOADER FACTORY_ABL BACKUP EXTERNAL_BACKUP ZIG
export TOOLS="$(dirname "$EDL_REPO")" SER=123456789ABCDEF
python3 - <<'PY'
from pathlib import Path
import os
for key in ['ROOT','EDL_REPO','EDL_PY','LOADER','FACTORY_ABL','BACKUP','EXTERNAL_BACKUP','ZIG']:
    assert Path(os.environ[key]).is_absolute(),key
assert not any(ord(c) in (44,10,13) for c in os.environ['ROOT'])
PY
test -f "$EDL_REPO/edl.py" && test -x "$EDL_PY" && test -x "$ZIG"
test -f "$LOADER" && test -f "$FACTORY_ABL"
test -f "$BACKUP/lun4/devinfo.bin" && test -f "$EXTERNAL_BACKUP/lun4/devinfo.bin"
mkdir -p "$CASE"/reads "$CASE"/logs "$CASE"/before-update
chmod 700 "$CASE"
{
    printf 'set -euo pipefail\numask 077\n'
    for key in ROOT CASE TOOLS EDL_REPO EDL_PY LOADER FACTORY_ABL BACKUP EXTERNAL_BACKUP SER ZIG; do
        printf 'export %s=%q\n' "$key" "${!key}"
    done
} > "$CASE/env.sh"
```

两个分支之后都只做前文的工具版本/镜像哈希核验和“每笔写入前复查原件”块，不重跑克隆、安装或解压。关键原件核验兼容本机早期清单的`backup-action5pro/`前缀，不重写旧清单；未知格式、条目缺失或哈希不同先停。

若项目/工具已搬到新机器，旧env中的绝对路径不能照用；同样用此替代分支重新指定实际位置。维护不创建新的“原始备份”覆盖旧件。

按“生成两字节解锁副本”代码从最初0/0原件在新CASE重建供比较的1/1文件，**不执行写devinfo小节**。人工进入EDL，执行“绑定正确设备和当前B槽”的整块命令，清旧变量、建新READS、重读GPT。当前ABL应等于本机原始B备份，devinfo应等于刚生成的unlocked副本；另行批准后仅按“写工程ABL”方法临时取得ADB。

工程 ADB 恢复后，[核对设备身份、root、模式和固件指纹](#核对root模式和两项固件指纹)，再按目的选择[全量部署](#全量部署)或[应用层回退](#应用层回退)。默认保留新取得的工程 ADB。

## 应用层回退

这是应用层动作，需要 root ADB。处于 `production` 且无 ADB 时，先[重新取得工程访问](#从日常模式重新取得工程访问)。

脚本核对前后屏原厂配置和相机空闲状态。相机空闲并获批准后执行，随后核对两块屏的插件配置均为原厂，且两项附加服务均处于停止状态。

```bash
cd "$ROOT"
bash deploy/rollback.sh "$SER"
adb -s "$SER" shell sha256sum /etc/disp0_plugins_config.json /etc/disp1_plugins_config.json
adb -s "$SER" shell systemctl show magiclapse.service magiclapse-preview.service -p Id -p LoadState -p ActiveState
```

确认两个哈希与本机原厂备份一致、服务 `ActiveState=inactive`，且界面上的 MagicLapse 入口已消失。应用层回退到此结束，保留现有引导、锁状态、调试属性、照片和程序文件。

## 恢复原始锁状态

仅在所有者明确要求完整恢复时执行。先在工程态完成[应用层回退](#应用层回退)，确认备份可用。

进入EDL后重新核对身份/GPT、建立新READS目录并确认原始备份清单。先单独批准原厂ABL这一笔，执行下列完整块；它**不含reset**，避免在两笔之间意外离开EDL：

```bash
"$EDL_PY" "$EDL_REPO/edl.py" r abl_b "$READS/before-original-runtime-abl.bin" \
    --memory=ufs --lun="$LUN" --loader="$LOADER"
cmp "$READS/before-original-runtime-abl.bin" "$FACTORY_ABL"
"$EDL_PY" "$EDL_REPO/edl.py" ws "$ABL_START" "$BACKUP/lun4/abl_b.bin" \
    --memory=ufs --lun="$LUN" --loader="$LOADER"
"$EDL_PY" "$EDL_REPO/edl.py" r abl_b "$READS/original-runtime-abl-before-lock.bin" \
    --memory=ufs --lun="$LUN" --loader="$LOADER"
cmp "$READS/original-runtime-abl-before-lock.bin" "$BACKUP/lun4/abl_b.bin"
```

匹配后，保持EDL，**另行批准原始devinfo这一笔**，再执行：

```bash
"$EDL_PY" "$EDL_REPO/edl.py" r devinfo "$READS/before-original-lock.bin" \
    --memory=ufs --lun="$LUN" --loader="$LOADER"
cmp "$READS/before-original-lock.bin" "$CASE/devinfo-unlocked.bin"
# 仅恢复本机最初0/0原件；不是手工造一份“清0”的文件。
"$EDL_PY" "$EDL_REPO/edl.py" ws "$DEVINFO_START" "$BACKUP/lun4/devinfo.bin" \
    --memory=ufs --lun="$LUN" --loader="$LOADER"
"$EDL_PY" "$EDL_REPO/edl.py" r abl_b,devinfo \
    "$READS/original-runtime-abl.bin,$READS/original-runtime-devinfo.bin" \
    --memory=ufs --lun="$LUN" --loader="$LOADER"
cmp "$READS/original-runtime-abl.bin" "$BACKUP/lun4/abl_b.bin"
cmp "$READS/original-runtime-devinfo.bin" "$BACKUP/lun4/devinfo.bin"
"$EDL_PY" "$EDL_REPO/edl.py" reset --resetmode=reset --loader="$LOADER"
```

原厂GUI、daemon停用、原始ABL与原始0/0均确认后，观察正常启动/关机。自有文件/照片仍可能留在userdata/媒体，**不是全盘擦除或逐字节出厂镜像**。不以`fastboot flashing lock`替代上述已验证同机原件回退，不刷userdata或系统分区“清理”。

若只有EDL可用且无法取得合法root修正用户态配置，或回读/引导仍异常：保留所有原件与现场，停止扩大写入；本手册不承诺任意砖机/GPT/系统分区救援。

## 版本和证据边界

当前整套应用已在工程态验证部署、重启恢复、前后屏操作与实拍。原厂 ABL 下保留应用、清除 `0x40000` 后双供电关机保持 60 秒和断电重开，已有早期 MagicLapse 间隔拍摄版本的实测记录。当前整套版本的 `production` 冷启动和实拍待复验。见[历史验收记录](./ACTION5_TRACK.md)。

两份公开诊断文件来自已实机版本，脚本SHA256为 `9d8462bcd67500f8fd5c7212d7a1282e79f4e79c21347deb1568e4011acb52e5`，drop-in为 `3b9fd0c01352d37e2696ad4ec04380f29bef86ef726ad036cc214c82e360b56f`。它们不是功能依赖或新的root控制通道。

敏感原始备份、日志和运行证据保存在本机或外置盘。正式源码、操作说明和只读诊断随同一版本保存。
