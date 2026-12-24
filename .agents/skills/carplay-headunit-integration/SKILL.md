---
name: carplay-headunit-integration
description: 车机有线 CarPlay（USB/iAP2 + CDC NCM + AirPlay/RTSP）接入、分层排障、车机 Profile 适配与发版回归。触发词：CarPlay、有线 CarPlay、车机、head unit、iAP2、CDC NCM、AirPlay、modes.rs、RCC、标致 308、HyperCarWired、MODE=carwith、REMOTE_SUBMIX、R8、ProGuard、回归验收。
---

# 车机有线 CarPlay 接入与排障

## 适用场景

- 有线 CarPlay 在目标车机上出现**无设备识别 / 无网络 / 灰黑屏 / 只有顶部空调条 / 双音频失真 / 原生闪退**等问题。
- 需要为新车型/新车机新增 Profile 适配（分辨率、蓝牙名、AirPlay 版本、厂商状态机差异）。
- 发版前做 R8 混淆核查与真车三模式回归。

### 基准目标车机（2016 标致 308 Continental RCC）

| 项 | 值 |
|---|---|
| hw | `RCC CN A4surround - 3` |
| fw | `5.15.41.22-r0` |
| AirPlay | `AirTunes/210.81` |
| 分辨率 | `800x455@60` |
| 蓝牙 | `BT_PEUGEOT` |
| 物理链路 | USB-A 转 USB-C |

### 诊断工具（设备端）

| 路径 | 用途 |
|---|---|
| `/data/local/tmp/m4-diag.sh` | 一键快照（日志 + 状态 + 网络） |
| `/data/local/tmp/m4_daemon.log` | USB 枚举、iAP2 状态机、CDC NCM、`waiting NCM IPv6 peer` |
| `/data/local/tmp/m4_app.log` | 由 `m4-start.sh` 持久化 `HyperCarWired` / `HyperCarWiredUI` / `HyperCarWiredShell` |
| `/data/local/tmp/m4_audio.log` | `REMOTE_SUBMIX` warmup、capture active、first chunk streamed、首帧延迟 |

---

## 日志采集与分层排查流程

**总原则：按 4 层自下而上逐层确认，前一层未通不看后一层日志。**

### 0. 采集快照

```bash
adb shell sh /data/local/tmp/m4-diag.sh
adb pull /data/local/tmp/m4_daemon.log
adb pull /data/local/tmp/m4_app.log
adb pull /data/local/tmp/m4_audio.log
```

> PowerShell 注意：不要在 `adb shell "..."` 里写未转义的 `|`，改在本地用 `Select-String` 过滤。
> 例：`adb shell cat /data/local/tmp/m4_app.log | Select-String "video_allowed|modes"`

### 1. USB / iAP2 层

- **插线顺序**：先在 App 点「一键启动有线 CarPlay」，**再**插手机 Type-C 线。
- 检查 `m4_daemon.log` 中 USB 枚举与 iAP2 状态机是否推进（设备 attach → iAP2 会话建立）。
- `wired-auto-watch.sh` 依赖 `saw_usb_online` 标记，防止**未插线 4s 自动停止**误触发；若日志显示未插线即停，确认该标记是否被置位。
- 本层未通 → 换线/换口（USB-A 转 USB-C 接触不良高发），不要继续查网络层。

### 2. CDC NCM 网络层

- 卡在 `waiting NCM IPv6 peer` 是典型症状。
- 检查项：
  - `usb0` 是否已获得 IPv6 链路本地地址（`ip -6 addr show usb0`）。
  - 邻居表：`ip -6 neigh`。
  - 触发对端发现：`ping6 -c 1 -W 1 ff02::1%usb0`（自动或手动）。
- 对端未出现在 neigh → 车机侧 NCM 未就绪或 USB 复合设备枚举不完整，回到第 1 层。

### 3. AirPlay / RTSP / `/info.modes` 状态机层

- 症状：灰黑屏、只有顶部空调条、画面卡死。
- 在 `m4_app.log` 查 `video_allowed=Some(false)` 与丢帧计数。
- **`peugeot_rcc` 案例**：`modes.rs` 原先要求 `before_screen.take == NEVER`，而 `/info.modes` 已带 `take=500` 时判定失败 → 无法抢占屏幕。
  - 修复策略：允许 `current == 2 && take <= USER_INITIATED(500)` 时抢占屏幕。
- **禁止盲目自动发 `requestHostUi()`**：会把标致 308 踢回原厂界面，导致反复抢占/闪屏。
- 确认 `modes.rs` 中 `take` 语义与厂商实现一致，新增 Profile 时优先复现 `/info.modes` 原始报文再定条件。

### 4. 音视频与控制层

- **音频**：`MODE=carwith` 时**跳过 `REMOTE_SUBMIX` 采集**，防止抖音/优酷等 App 双音频失真（本地播放 + 采集回灌叠加）。
- **方控与静音恢复**：确认方控事件送达与静音状态可恢复，无残留静音。
- **原生闪退**：`WiredTestPatternEncoder.stop()` 必须**先 `join(500L)`** 等待渲染/编码线程退出，再释放 `MediaCodec` / `Surface`，否则原生 use-after-free 崩溃。
- 首帧延迟与 `m4_audio.log` 中 `capture active` / `first chunk streamed` 时间戳对齐，用于定位卡顿归因。

---

## 新增车机 Profile 适配指南

1. **采集原始信息**：hw / fw / AirPlay 版本 / 分辨率@刷新率 / 蓝牙名 / 物理链路，填入 Profile。
2. **抓 `/info.modes` 原始报文**：记录 `current`、`take` 取值分布，据此写抢占条件，不要照抄 `NEVER` 硬编码。
3. **分辨率与 DPI**：按车机实际分辨率配置编码参数，避免缩放导致的画面偏移或黑边。
4. **蓝牙名**：匹配车机广播名（如 `BT_PEUGEOT`），保证免提/媒体通道可识别。
5. **厂商状态机差异**：标注是否需要抢占屏幕、是否允许 `requestHostUi()`（默认**不自动发**）。
6. **Profile 落库后**：在 `MODE=test` 用测试卡先验证分辨率与首帧，再进真车。
7. **记录回归基线**：把该车机的关键日志片段纳入验收记录。

---

## Release R8 与发版注意事项

- `app/proguard-rules.pro` **必须**包含：

```proguard
-keep class io.github.hypercar.wired.** { *; }
```

- 否则 `WiredAudioHelper` 被混淆，表现为：
  - `m4_audio.log` 为 **0 字节**；
  - RootShell 未挂载；
  - `ping6` 不执行（NCM 对端发现失效）。
- 发版前核查：
  - `m4_audio.log` 非空且含 `capture active` / `first chunk streamed`。
  - RootShell 已挂载（`su` 可用）。
  - `ping6` 可执行。
- Release 包必须重新验证上述三项，**不可用 Debug 包结论代替**。

---

## 真车三模式回归验收清单

- [ ] `MODE=ui`（自绘）画面正常、无灰黑屏、无空调条卡死。
- [ ] `MODE=carwith` 音视频正常，无抖音/优酷双音频失真（已跳过 `REMOTE_SUBMIX` 采集）。
- [ ] `MODE=test`（测试卡）分辨率正确（如 `800x455@60`），首帧延迟在预期内。
- [ ] 点击「安全停止有线 CarPlay」：**无闪退、无重启**。
- [ ] 手机方向锁恢复（`m4_saved_rot` 生效）。
- [ ] 方控可用，静音状态可恢复。
- [ ] 反复插拔 3 次，`saw_usb_online` 逻辑不误停。
- [ ] `m4_app.log` 无 `video_allowed=Some(false)` 导致的持续丢帧。
- [ ] `m4_audio.log` 非空且时间戳正常。

---

## 典型故障速查表

| 症状 | 最可能层级 | 关键证据 | 处理 |
|---|---|---|---|
| 未插线 4s 自动停止 | USB/iAP2 | `m4_daemon.log` 无 `saw_usb_online` | 先点一键启动再插线；检查 `wired-auto-watch.sh` 标记 |
| 卡 `waiting NCM IPv6 peer` | CDC NCM | `ip -6 addr/neigh` 无对端 | 触发 `ping6 -c 1 -W 1 ff02::1%usb0`；查 `usb0` 链路地址 |
| 灰黑屏 / 只有顶部空调条 | AirPlay/modes.rs | `m4_app.log` `video_allowed=Some(false)` | 修 `modes.rs` 抢占条件：`current==2 && take<=500` |
| 被踢回原厂界面、闪屏 | modes.rs | 存在自动 `requestHostUi()` 调用 | 移除自动调用，改为用户触发 |
| 抖音/优酷双音频失真 | 音视频 | `MODE=carwith` 下仍采集 `REMOTE_SUBMIX` | `MODE=carwith` 跳过采集 |
| 退出时原生闪退 | 音视频 | native use-after-free | `WiredTestPatternEncoder.stop()` 先 `join(500L)` 再释放 `MediaCodec`/`Surface` |
| `m4_audio.log` 0 字节 | 发版/R8 | Release 包日志为空 | 加 `-keep class io.github.hypercar.wired.** { *; }` |
| RootShell 未挂载 / `ping6` 不执行 | 发版/R8 | `WiredAudioHelper` 被混淆 | 同上 keep 规则，重打 Release 验证 |
| 停止后手机方向锁未恢复 | 控制层 | `m4_saved_rot` 未回写 | 检查停止流程中的旋转恢复逻辑 |
