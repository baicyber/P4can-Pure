# P4can-Pure 更新记录

基线版本：`v3.29.3-alight-shift-gpio-rebootfix`（功能少、稳定）。
功能来源：`P4can-No-Reboot v3.29.3-exp5`（当前最新）。
本分支定位：**稳定不重启优先（重点加强）**。

## v3.29.3-P4can-Pure1

首个 Pure 版本。以 tag `v3.29.3-alight-shift-gpio-rebootfix` 为基线建仓，
把需要的功能从 exp5 完整移植进来，并在此基础上加强稳定性。针脚配置沿用
基线（`pin_config.h` 与 tag 完全一致：BODY 20/21、CHASSIS 22/23、PARTY 26/27）。

### 功能移植（来源 exp5）

- **灯光**：完全移除基线老的 `feifan_lighting.h` / `feifan_strobe.h`，换成 exp5 的
  `lighting/` 模块（AP 远光、爆闪/频闪、后雾灯、动态刹车灯），包含修复后的
  AP 手动远光控制逻辑与取消手势。
- **自动换挡**：完全移除基线换挡逻辑，换成 exp5 最新版 `automatic_shift/`
  （含 v12 live decision、gear hint 显示）。
- **UI**：换成 exp5 的整套面板（`dashboard_source.html` / `index_html.h`），
  含云哨兵风格首页、控制页重组、右上角外观切换。
- **蓝牙 / iOS APP**：默认蓝牙打开，移植 exp5 的 BLE 控制通道（`ble_link.h` 等）
  及 iOS APP  support 所需的加密与密码逻辑
  （`p4_ble_crypto.h` / `p4_ble_security.h` / `p4_connection_password.h` /
  `p4_connection_token.h`）。BLE 默认 `bleLinkEnabled = true`。
- **Wi-Fi**：移植 exp5 全部 Wi-Fi 功能（AP / STA 中继、开 NAFT、配置入口），
  供 APP 侧控制。
- **无限距离召唤**：移植 `summon_range_unlock.h`（0x309 车坐标 → 0x3DB 手机坐标改写）
  及 10 Hz 心跳任务。
- **被封车辆 + TLSSC 恢复合二为一**：UI 已合并为单一开关 `tlsscRestoreToggle`，
  通过 `setLinkedRestore()` 同时置位/清除 `banned` 与 `tlsscRestore`，不再需要两个开关。
- **右上角温度**：套用 exp5 的板温显示（`/api/system/chip-temp`，ESP32-P4 die 温度），
  不再显示电池包温度。

### 稳定不重启 —— 重点加强

完整继承 exp5 已有的免重启机制，并保持其代码原样不动：

- CAN bring-up 失败预算 + 就地重装重试（P 档瞬时 BUS-OFF/RECOVERING 不再整机重启）；
- CAN 起不来时进降级模式（CAN 关、Web/OTA/配置入口保留），不再反复重启；
- TWDT 任务优先级压制（灯光保持优先级 1，避免 IDLE0 喂不上狗导致热重启）；
- Task 绑核分离（Web 在 core1 优先级 3，CAN 高优先级事件驱动，互不抢核）；
- BLE 自愈看门狗、CAN BusOff 持久化恢复、复位原因/运行时长环形缓冲。

新增（Pure 专属）：

- **快速连续重启熔断器**：用 RTC 计数器记录「连续短命启动」。若连续 4 次启动
  都没能稳定运行到 20 秒，本轮直接熔断、跳过 CAN bring-up，仅保留 Web/OTA/配置
  入口，切断「启动几秒崩溃 → 重启 → 再崩」的死循环，让用户能连上页面排查或刷机。
  只要有一轮稳定运行超过 20 秒，熔断与计数自动清零，正常运行完全不受影响。
  实现见 `p4can_core_state.h`（`p4PureBootGuardBegin` / `p4PureBootGuardStable`）
  与 `P4can-unlock-more.ino` 的 setup/loop。

### 版本号

从 `v3.29.3-P4can-Pure1` 开始（`FW_VERSION` 与 Release 产物名一致）。

## v3.29.3-Pure6.6（源码开源）

- **开源完整源码**：Pure6.6 全部源码、构建脚本（`tools/more/`）、数据、文档与模拟器放入 [`source/`](source/)，与 [P4can-No-Reboot](https://github.com/baicyber/P4can-No-Reboot) 的开源目录布局一致；编译中间产物（`build/`、`dist/`）不入库，固件 bin 继续在 Releases 发布。
- **稳定性修复**：OTA 镜像确认前移到 `setup()` 末尾立即执行（对齐 No-Reboot），修复关 WiFi 后重新上电时新镜像仍为 `PENDING_VERIFY` 被 bootloader 回滚导致的失联；移除 `p4BootGuardActive` 死局守卫与 RTC 消毒加固；radio-off 下 BLE 启动补齐（300 ms Hosted 等待、快广播、6 秒让路窗口）；Web 看门狗 P0-9、OTA 提交后兜底重启 P0-17、灯光 NVS 写盘移出 CAN TX 屏障锁 P0-5、CAN 单路 stale 有界重装与独立 BLE 隧道任务等 P0/stab 修复。
- **功能**：盲区氛围灯、驾驶仪表数据接口（`/api/feifan/gauge`）、模块总开关、FSD 屏蔽、CAN GPIO 引脚修改、免重启 `feifan_eap_norestart`、0x331 补发开关状态确认。
