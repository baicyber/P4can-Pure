# P4can-Pure

**[English](README.en.md) · [Français](README.fr.md)**

**稳定优先分支 · 从 `v3.29.3-P4can-Pure1` 开始**

> 修好一件小事之后，做一个**只求稳、不求多**的版本：**能不重启就不重启。**

**界面默认中文**，右上角语言开关可切英文。

> [!IMPORTANT]
> 本仓库**只通过 GitHub Release 发布编译好的固件（.bin），不开源源码**。源码保留在作者本地 / 私有环境。

---

## 最新版更新（v3.29.3-P4can-Pure1）

最新成品在 [Releases 页面](https://github.com/baicyber/P4can-Pure/releases/latest) 下载。

**这一版做了什么：** 以 `v3.29.3-alight-shift-gpio-rebootfix`（功能少、稳定）为基线，
把 `P4can-No-Reboot v3.29.3-exp5` 的全部功能移植进来 —— 但不是简单堆功能，
核心目标是**稳定不重启（重点加强）**。

**功能全部保留：**

- **灯光**：exp5 的 `lighting/` 模块（AP 远光、爆闪、后雾灯、动态刹车灯），含修复后的 AP 手动远光逻辑与取消手势；老的 `feifan_lighting.h` / `feifan_strobe.h` 已彻底移除。
- **自动换挡**：exp5 最新版 `automatic_shift/`（含 v12 live decision）。
- **UI**：exp5 整套面板，右上角新增**板载芯片温度**显示（不是电池温度）。
- **蓝牙 / iOS APP**：默认蓝牙打开，含 iOS APP 所需的 BLE 控制通道与加密、密码逻辑。iPhone 可蓝牙直连，无需 Wi-Fi 或 F50 网关。
- **Wi-Fi**：exp5 全部 Wi-Fi 功能（AP / STA 中继、配置入口），供 APP 控制。
- **无限距离召唤**：0x309 车坐标 → 0x3DB 手机坐标改写 + 10 Hz 心跳，三十米那道坎没了。
- **被封车辆 + TLSSC 恢复合二为一**：面板单个开关同时控制两项。
- **针脚**：沿用基线配置（BODY 20/21、CHASSIS 22/23、PARTY 26/27）。

---

## 它怎么做到不重启

### 完整继承的免重启机制（代码保持原样）

CAN bring-up 就地重装重试、失败降级而非整机重启、TWDT 优先级压制、
任务绑核分离、BLE 自愈、BusOff 持久化恢复、复位历史环形缓冲。

### Pure 新增：快速连续重启熔断器

> 针对真实存在却没被覆盖的失效模式：**启动几秒就崩溃 → 自动重启 → 再崩溃** 的死循环。

- 用已有的 RTC 计数器记录：连续 4 次启动都没能稳定运行到 20 秒；
- 一旦触发，本轮**跳过 CAN、只保留 Web / OTA / 配置入口**，让人还能连上去升级救回，切断死循环；
- 只要有一轮稳定运行超过 20 秒，熔断**自动解除**，正常运行零影响。

详见 [CHANGELOG-PURE.md](CHANGELOG-PURE.md)。

---

## 下载

**最新版（推荐）** 在 [Releases 页面](https://github.com/baicyber/P4can-Pure/releases/latest) 下载

- `...-ota.bin`：网页 / APP OTA 升级包。
- `...-full.bin`：整片线刷包（首次烧录 / 救砖）。

升级：手机连 P4 热点 → 设置 → 固件更新 → 选升级包 → 点两下确认。

> [!WARNING]
> **微雪 ESP32-P4-C6 专用**（不同版本不可通刷，其他设备请自己移植）。
>
> **32M 和 16M 版本分区表不匹配**，烧错连 bootloader 都起不来，只能用 USB 救回来，确认好对应版本再刷。

---

## 致谢

**上游源头** [P4can-universal-unlock](https://github.com/06066060606060/P4can-universal-unlock)
· 功能参考 [P4can-No-Reboot](https://github.com/baicyber/P4can-No-Reboot)

---

## 安全与合规

这是给**封闭场地调试**用的工具。改动车身行为（灯光爆闪、免打扰抑制、
驾驶员监控抑制等）在公共道路上可能违法，也可能让车辆进入不符合型式认证的状态。

- 一切后果自负，作者不承担任何责任
- 不要在公共道路使用影响灯光、喇叭、限速识别的功能
- 刷机前确认你有办法救砖（完整包 + USB 线）

与特斯拉公司无任何关联。特斯拉、Model 3/Y 等商标归其所有者。
固件基线的版权与条款见 [NOTICE](NOTICE)，本项目新增部分的授权见 [LICENSE](LICENSE)。

---

## ☕ 赞助

> 固件免费提供。如果它确实帮到了你，欢迎赞助作者一些 token，助力后续更新~

<table>
  <tr>
    <td align="center"><img src="docs/sponsor/web_alipay.jpg" width="220" alt="支付宝收款码"><br><sub><b>支付宝</b></sub></td>
    <td align="center"><img src="docs/sponsor/wechat_reward_qr.jpg" width="220" alt="微信赞赏码"><br><sub><b>微信赞赏</b></sub></td>
  </tr>
</table>

## 📮 联系作者

> 问题反馈，更多项目。

<table>
  <tr>
    <td align="center"><img src="docs/sponsor/web_douyin.jpg" width="220" alt="抖音二维码"><br><sub><b>抖音 · @耶基大学懂事长</b><br>抖音号 <code>yejiuni</code></sub></td>
    <td align="center"><img src="docs/sponsor/web_wechatauthor.jpg" width="220" alt="微信二维码"><br><sub><b>微信 · 扫码添加作者</b></sub></td>
  </tr>
</table>

---

[English](README.en.md) · [Français](README.fr.md)
