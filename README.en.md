# P4can-Pure

**[中文](README.md) · [Français](README.fr.md)**

**Stability-first branch · starts at `v3.29.3-P4can-Pure1`**

> After fixing one small thing, here is a version that asks for only one thing: **stay stable, never reboot.**

UI defaults to Chinese; switch to English in the top-right corner.

> [!IMPORTANT]
> Since `v3.29.3-Pure6.6`, the **full source code is open-sourced** under [`source/`](source/) (`firmware/P4can-unlock-more`, build scripts and docs). Compiled firmware binaries continue to be published via GitHub Releases.

---

## Latest update (v3.29.3-P4can-Pure1)

Download the latest build from the [Releases page](https://github.com/baicyber/P4can-Pure/releases/latest).

Built from the lean and stable `v3.29.3-alight-shift-gpio-rebootfix` baseline, with all features
ported in from `P4can-No-Reboot v3.29.3-exp5` — not just stacking features, but with one core goal:
**no reboots (hardened)**.

**Everything is kept:**

- **Lighting**: exp5 `lighting/` module (AP high-beam, strobe, rear fog, dynamic brake light), incl. the fixed AP manual high-beam logic and cancel gestures; old `feifan_lighting.h`/`feifan_strobe.h` fully removed.
- **Automatic shift**: latest exp5 `automatic_shift/` (incl. v12 live decision).
- **UI**: full exp5 panel, with a **board chip temperature** pill in the top-right (not battery temperature).
- **Bluetooth / iOS APP**: Bluetooth ON by default, with the BLE channel and crypto/password logic the iOS APP needs. iPhone connects over Bluetooth — no Wi-Fi or F50 gateway needed.
- **Wi-Fi**: all exp5 Wi-Fi features (AP/STA relay, config entry) for APP control.
- **Unlimited-range summon**: 0x309 car position → 0x3DB phone position rewrite + 10 Hz heartbeat.
- **Merged switch**: Banned Car + TLSSC Restore in one toggle.
- **Pins**: baseline map preserved (BODY 20/21, CHASSIS 22/23, PARTY 26/27).

---

## How it avoids reboots

### Inherited no-reboot mechanisms (code unchanged)

In-place CAN bring-up retry, graceful degradation instead of full reboot, TWDT priority suppression,
core-pinned task separation, BLE self-heal, persistent BusOff recovery, reset-history ring buffer.

### New: rapid-reboot fuse

> Targets a real, previously unguarded failure mode: **crash a few seconds after boot → reboot → crash again.**

- Uses the existing RTC counters: 4 consecutive boots that all fail to stay up for 20 s;
- when tripped, this boot **skips CAN and keeps only Web / OTA / config**, so you can still connect and recover — breaking the loop;
- a single run lasting over 20 s **auto-clears** the fuse — zero impact on normal operation.

See [CHANGELOG-PURE.md](CHANGELOG-PURE.md).

---

## Download

Latest build (recommended): [Releases page](https://github.com/baicyber/P4can-Pure/releases/latest)

- `...-ota.bin` — web / APP OTA upgrade.
- `...-full.bin` — full flash image (first flash / unbrick).

Upgrade: phone connects to the P4 hotspot → Settings → Firmware Update → pick the package → confirm twice.

> [!WARNING]
> **For Waveshare ESP32-P4-C6 only** (not cross-flashable; port yourself for other hardware).
>
> **32M and 16M builds have incompatible partition tables** — flashing the wrong one won't even start the bootloader; USB recovery only. Confirm your version before flashing.

---

## Credits

**Upstream** [P4can-universal-unlock](https://github.com/06066060606060/P4can-universal-unlock)
· Feature reference [P4can-No-Reboot](https://github.com/baicyber/P4can-No-Reboot)

---

## Safety & compliance

This is a tool for **closed-course debugging**. Changing vehicle behavior (light strobes,
no-disturb suppression, driver-monitor suppression, etc.) may be illegal on public roads and may
leave the vehicle non-compliant with type approval.

- Use entirely at your own risk; the author accepts no liability
- Do not use light/horn/speed-limit-affecting features on public roads
- Make sure you can unbrick before flashing (full image + USB cable)

Not affiliated with Tesla. Tesla, Model 3/Y and other trademarks belong to their owners.
Baseline copyright and terms: [NOTICE](NOTICE); additions to this project: [LICENSE](LICENSE).

---

## ☕ Sponsor

> The firmware is free. If it saved you time, feel free to buy the author a coffee.

<table>
  <tr>
    <td align="center"><img src="docs/sponsor/web_alipay.jpg" width="220" alt="Alipay"><br><sub><b>Alipay</b></sub></td>
    <td align="center"><img src="docs/sponsor/wechat_reward_qr.jpg" width="220" alt="WeChat Reward"><br><sub><b>WeChat Reward</b></sub></td>
  </tr>
</table>

## 📮 Contact

> Feedback and more projects.

<table>
  <tr>
    <td align="center"><img src="docs/sponsor/web_douyin.jpg" width="220" alt="Douyin QR"><br><sub><b>Douyin · @耶基大学懂事长</b><br>ID <code>yejiuni</code></sub></td>
    <td align="center"><img src="docs/sponsor/web_wechatauthor.jpg" width="220" alt="WeChat QR"><br><sub><b>WeChat · scan to add</b></sub></td>
  </tr>
</table>

---

[中文](README.md) · [Français](README.fr.md)
