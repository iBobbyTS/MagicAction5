# 切回日常模式与完整恢复

沿用[工程模式手册](README.md)的设备身份、环境变量和本机原始备份。每次重进 EDL 都要重新[绑定设备与活动槽](README.md#进入edl绑定正确设备和当前b槽)，并[复查原件](README.md#每笔写入前复查原件仅主机读取)。

## 切回日常模式

**只有设备所有者明确要求切回日常模式并单独批准引导写入时，才执行本节。** 正常开发与部署在工程 ADB 下完成验证后结束。

### 一次性启动取证

若计划切回日常模式，在工程 ADB 在线时安装 [boot-evidence.sh](../../deploy/boot-evidence.sh) 和 [drop-in](../../deploy/boot-evidence.conf)，用于核对切换后的启动模式和属性。它们读事实后退出，不连接camera API，不常驻、不从媒体读指令；取证失败不能阻止daemon启动。

```bash
adb -s "$SER" shell 'set -e; mkdir -p /etc/systemd/system/magicaction5.service.d /data/magicaction5/boot-evidence; chmod 700 /data/magicaction5/boot-evidence'
adb -s "$SER" push "$ROOT/deploy/boot-evidence.sh" /data/magicaction5/boot-evidence.sh
adb -s "$SER" push "$ROOT/deploy/boot-evidence.conf" /etc/systemd/system/magicaction5.service.d/boot-evidence.conf
adb -s "$SER" shell 'set -e; chmod 644 /data/magicaction5/boot-evidence.sh /etc/systemd/system/magicaction5.service.d/boot-evidence.conf; /bin/sh -n /data/magicaction5/boot-evidence.sh'
```

它按boot_id保存 `/data/magicaction5/boot-evidence/boot-UUID.txt`，内部媒体已挂载时复制到 `DCIM/MAGICACTION5_BOOT_UUID.txt`。**完整性标记只是写到末尾，不代表每个读数有效**，必须检查实际字段。记录含机身身份，勿随照片公开分享；本机已验终态保留这两项诊断。可选不安装，但此时不能宣称用本文方法证明了无ADB的production/属性状态。

### 在工程态验证启动记录导出

启动记录私有原件可先用ADB读取。媒体可用后手动再运行同一只读脚本可补导出已存在的原件；**它不重采集同boot_id，改属性后必须新boot验证，不能拿旧原件当新值**。

```bash
adb -s "$SER" shell 'set -e; /bin/sh /data/magicaction5/boot-evidence.sh; sync'
```

人工选USB“文件传输”，从Mac实际相机卷的DCIM读取 `MAGICACTION5_BOOT_当前UUID.txt`，保存到CASE；核对boot_id、工程模式和属性禁待机位为0，以及与私有原件一致。Mac不一定已经挂载，USB识别到相机/进入选择框不算文件传输成功；不要猜固定卷名或用文件修改时间代替boot_id。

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

两项都逐字节匹配才启动。**不执行恢复锁定/fastboot lock，不停用MagicAction5，不还原用户配置，不把属性设回0x40000**。常规USB ADB此后可能不枚举，这不是失败，也不是production证明。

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

日常正常开机后从上述参数面板使用MagicAction5，无需电脑常驻。已验范围为停止拍摄后的关机；拍摄中关机、长期耐久/功耗、其他固件、relock后保留应用均未验证。

## 恢复原始锁状态

仅在所有者明确要求完整恢复时执行。先在工程态完成[应用层回退](../deployment/README.md#应用层回退)，确认备份可用。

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

当前整套应用已在工程态验证部署、重启恢复、前后屏操作与实拍。原厂 ABL 下保留应用、清除 `0x40000` 后双供电关机保持 60 秒和断电重开，已有早期 MagicAction5 间隔拍摄版本的实测记录。当前整套版本的 `production` 冷启动和实拍待复验。见[历史验收记录](../findings/history/experiments.md#持久调试位清理与原厂引导保留-magicaction52026-11-15用户验收通过)。

两份公开诊断文件来自已实机版本，脚本SHA256为 `9d8462bcd67500f8fd5c7212d7a1282e79f4e79c21347deb1568e4011acb52e5`，drop-in为 `3b9fd0c01352d37e2696ad4ec04380f29bef86ef726ad036cc214c82e360b56f`。它们不是功能依赖或新的root控制通道。

敏感原始备份、日志和运行证据保存在本机或外置盘。正式源码、操作说明和只读诊断随同一版本保存。
