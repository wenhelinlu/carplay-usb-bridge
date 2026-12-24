---
name: android-gki-usb-gadget-port
description: 在 Android GKI 内核（6.12 / SM8850）上编译并加载 USB Gadget 驱动（carplay_gadget.ko），处理 MODVERSIONS/kCFI CRC 校验、USB role 安全切换与 KernelSU 模块同步。触发词：GKI USB gadget 移植 / kCFI typeid mismatch / CRC probe / dwc3 panic / KernelSU module sync / MODVERSIONS / carplay_gadget.ko。
---

# Android GKI USB Gadget 移植

## 适用场景

- 在 Android GKI（6.12+，SM8850 等）设备上编译并加载 USB Gadget 驱动，例如 `carplay_gadget.ko`。
- 编译产物加载时报 `CRC mismatch`、`module_layout` 或 kCFI `typeid` 校验失败。
- 需要切换 USB role 或 UDC，并规避 `dwc3` panic、重启。
- 需要将驱动、脚本和二进制打包为 KernelSU 模块，并保证开机同步一致。
- 触发词：GKI USB gadget port、CRC probe、kCFI normalize integers、KernelSU module sync、dwc3 panic、`m4-stop.sh`、`m2-restore.sh`。

## 第1步：目标设备信息采集

基准设备：Redmi K90 Pro Max / myron / SM8850。

```sh
uname -a
# 期望: 6.12.69-android16-6-g43b5ab7e247d-abogki561813157-4k
getprop ro.board.platform          # sm8850
zcat /proc/config.gz | grep -E 'CONFIG_(MODVERSIONS|GENDWARFKSYMS|EXTENDED_MODVERSIONS|CFI_CLANG|CFI_ICALL_NORMALIZE_INTEGERS|RUST)='
cat /sys/class/usb_role/a600000.ssusb-role-switch/role
cat /sys/devices/platform/soc/a600000.ssusb/mode
ls /config/usb_gadget/g1/UDC
```

采集要点：
- 记录完整 `uname -r` 与 `abogki` 编号，CI 分支必须与 `android16-6.12-2026-03` 对齐。
- 确认设备是否开启 `CONFIG_CFI_ICALL_NORMALIZE_INTEGERS`：即使本地 `kout` 关闭了 `CONFIG_RUST`，该选项仍可能为 `y`，此时必须传对应的编译 flag。
- 记录当前 role（`device` 或 `host`）与 `g1` 的 UDC 绑定状态，作为回滚基线。

## 第2步：GKI 内核编译与 CRC/kCFI 校验

工具链：`clang-r536225` + `pahole v1.30`（修复 4096 per-CPU var BTF 上限）。

关键编译选项：
```
CONFIG_MODVERSIONS=y
CONFIG_GENDWARFKSYMS=y
CONFIG_EXTENDED_MODVERSIONS=y
CONFIG_CFI_CLANG=y
KBUILD_GENDWARFKSYMS_STABLE=1
```

必传 kCFI flag（`kout` 关闭 `CONFIG_RUST` 时仍需显式添加）：
```
-fsanitize-cfi-icall-experimental-normalize-integers
```

### 快速 CRC probe（单 TU）

先编译单 TU 探针目标，核对 6 个关键符号 CRC：
- `usb_ep_alloc_request`
- `usb_ep_free_request`
- `usb_ep_queue`
- `kmalloc_caches`
- `__kmalloc_cache_noprof`
- `module_layout`

任一项不匹配，说明内核配置、`pahole` 版本或 `KBUILD_GENDWARFKSYMS_STABLE` 存在偏差；应先修正配置并重新编译，不要继续耗时构建完整 `vmlinux`。

### 编译后核验

```sh
# 1) 导入符号 CRC 数量与值（基准 24 个关键导入符号）
readelf -x __versions carplay_gadget.ko

# 2) kCFI preamble：init_module / cleanup_module 各 4 字节 typeid
readelf -sW carplay_gadget.ko | grep -E 'init_module|cleanup_module'
```

- `__versions` 中的导入符号 CRC 必须与目标设备内核一致。
- `init_module` 和 `cleanup_module` 的 4 字节 kCFI preamble typeid 必须存在且与内核一致，否则加载会返回 `-ENOEXEC`。
- 校验不通过时不得推送设备。

## 第3步：USB 切换与安全红线

关键路径：
```
/sys/class/usb_role/a600000.ssusb-role-switch/role
/sys/devices/platform/soc/a600000.ssusb/mode
/config/usb_gadget/g1/UDC
```

### 安全红线（硬性）

1. **禁止**强行写 `power_role=source`。
2. 卸载顺序：`rmmod carplay_gadget` 必须重试（6 次 × 0.4s）并确认已卸载；仍未卸载则直接 `exit 1`。**严禁**写 `role=none` 或重绑 `g1`，否则触发 `dwc3` panic 并重启。
3. 停止脚本 `m4-stop.sh` 必须使用 `mkdir /data/local/tmp/m4_stop.lock` 互斥锁和 `trap` 清理，防止并发重入。
4. 脚本推送到设备前必须转为 LF 换行、`chmod 0755`、`sync`，并用 `sh -n` 校验语法。

参考卸载片段：
```sh
i=0
while lsmod | grep -q '^carplay_gadget ' && [ "$i" -lt 6 ]; do
  rmmod carplay_gadget 2>/dev/null || true
  if lsmod | grep -q '^carplay_gadget '; then
    i=$((i + 1))
    sleep 0.4
  fi
done
if lsmod | grep -q '^carplay_gadget '; then
  echo "[restore] ABORT: carplay_gadget still loaded — refusing to write role=none!" >&2
  exit 1
fi
```

## 第4步：KernelSU 模块打包与同步机制

- `service.sh`：开机将 `scripts/*.sh`、`bin/carplay-usbd`、`modules/carplay_gadget.ko` 同步到 `/data/local/tmp/`。
- `ksud sepolicy patch`：允许 `untrusted_app_34` 使用 `ksu` 的 `tcp`、`udp`、`unix_stream_socket`。
- `module.prop` 更新必须使用 POSIX 原子重写，禁止 `sed -i`（会破坏 emoji）：
  ```sh
  grep -v '^description=' "$PROP" > "$tmp" 2>/dev/null || true
  printf 'description=%s | %s\n' "$state_label" "$BASE_DESC" >> "$tmp"
  mv -f "$tmp" "$PROP" && chmod 0644 "$PROP"
  ```
- `action.sh` 用红绿灯显示自动拉起状态：
  - `🟢 自动拉起: 已开启`
  - `🔴 自动拉起: 已关闭`
  - `🟡 自动拉起: 异常 / 缺少脚本`
- **同步一致性**：每次更新 `tools/m2-restore.sh` 或 `tools/m4-stop.sh` 后，必须同步升级 KernelSU 模块，否则重启后旧版 `service.sh` 会覆盖新脚本。

## 第5步：上机验证清单

- [ ] `uname -r` 与编译基线一致（`6.12.69-android16-6-g43b5ab7e247d-abogki561813157-4k`）。
- [ ] `insmod carplay_gadget.ko` 成功，`dmesg` 无 CRC 或 kCFI typeid 报错。
- [ ] `lsmod` 中可见 `carplay_gadget`。
- [ ] role 与 `g1` UDC 状态符合预期，未出现 `dwc3` 异常日志。
- [ ] `m4-stop.sh` 可重复执行不冲突（锁文件正确创建与清理）。
- [ ] `sh -n` 校验通过，脚本权限 `0755`，换行为 LF。
- [ ] 重启后 `/data/local/tmp/` 下脚本、`carplay-usbd`、`.ko` 为最新版本。
- [ ] `action.sh` 状态灯显示正确。
- [ ] `untrusted_app_34` 网络域访问正常（sepolicy patch 生效）。

## 常见问题速查表

| 现象 | 可能原因 | 处理 |
| --- | --- | --- |
| `CRC mismatch` / `disagrees about version of symbol` | `__versions` 中导入符号 CRC 不匹配 | 用单 TU probe 核对 6 个符号；确认 `CONFIG_MODVERSIONS`、`GENDWARFKSYMS`、`KBUILD_GENDWARFKSYMS_STABLE=1` |
| 加载返回 `-ENOEXEC` | 缺少 kCFI typeid 或 normalize integers | 加 `-fsanitize-cfi-icall-experimental-normalize-integers`，核验 `init_module`/`cleanup_module` 4 字节 preamble |
| BTF 生成失败（per-CPU var 超限） | `pahole` 版本过旧 | 升级到 `pahole v1.30` |
| `rmmod` 卡住，随后 panic 或重启 | 未重试或误写 `role=none`、重绑 `g1` | 6×0.4s 重试，失败直接 `exit 1`，不触碰 role/UDC |
| 停止脚本并发执行，状态异常 | 缺少互斥锁 | `mkdir /data/local/tmp/m4_stop.lock` + `trap` 清理 |
| 脚本在设备上语法报错 | CRLF 换行或权限不对 | 转 LF、`chmod 0755`、`sync`、`sh -n` |
| `module.prop` emoji 变成乱码 | 使用 `sed -i` | 改用 `grep -v` + `printf` + `mv -f` 原子重写 |
| 重启后脚本回到旧版本 | 更新了 `tools/*.sh` 未同步升级模块 | 重新打包并安装 KernelSU 模块 |
| `untrusted_app_34` 无法使用网络 | sepolicy 未 patch | 执行 `ksud sepolicy patch` 放行 `ksu` 的 tcp/udp/unix_stream_socket |
| `action.sh` 显示 🟡 | 拉起逻辑异常或状态文件缺失 | 检查 `service.sh` 同步结果与进程状态 |
