# Xiaomi Pad 5 (`nabu`) — Linux 7.4 Status

> **SoC:** Qualcomm Snapdragon 860 (`SM8150-AC`, `aarch64`) · **Branch:** `nabu/7.4.y` · **Baseline:** `Linux 7.4-rc7` · **Package:** `linux-nabu-rc` (`7.4.rc7-0`)

---

## Hardware Support Matrix

| Category | Hardware | Status | Notes |
| :--- | :--- | :---: | :--- |
| **Display** | 2.5K 120Hz LCD (`2560x1600`) | ✅ | Novatek NT36523 DSI, seamless 120Hz ↔ 60Hz DFPS, DPU VFP scheduling |
| **Touch** | Multi-touch & Pen Sync | ✅ | Novatek NT36523 SPI (`novatek_nt36523_fw.bin`), 10-point, 60Hz wake sync |
| **Backlight** | KTZ8866 Controller | ✅ | 26.4V OVP, 23mA full-scale, 2048-entry exponential curve |
| **GPU** | Adreno 640 | ✅ | Turnip Vulkan 1.3 (`0x6040001`), Freedreno OpenGL 4.6, GMU v2.0.261 |
| **Video** | Iris / Venus VPU5 | ✅ | `iris_driver` (`/dev/video0`, `/dev/video1`), H.264 / HEVC / VP9 VA-API |
| **Speakers** | Quad CS35L41 Amps | ✅ | I2S/TDM (`QUAT_TDM_RX_0`), ALSA UCM + PipeWire |
| **Headphones** | Type-C / 3.5mm Jack | ✅ | `MultiMedia3` + `SLIMBUS_0_RX <-> AIF1_PB` (WCD9340) + ADSP recovery |
| **Mic** | Multi-Mic Array | ✅ | WCD9341 (`hw:0,1`, `MultiMedia2`), 24-bit / 48kHz |
| **Cameras** | OV13B10 (13MP) + OV8856 (8MP) | ✅ | CCI (`4-0010` / `5-0010`), CAMSS CSIPHY0/1, CN3927 VCM autofocus |
| **Flash** | Dual Rear LED | ✅ | PM8150L (`/sys/class/leds/white:flash`) via `nabu-torch` |
| **Wi-Fi / BT** | WCN3990 (802.11ac / BT 5.0) | ✅ | `ath10k_snoc` (DFS + `nabu-pmac`) & BlueZ `hci0` UART |
| **Sensors** | Accel, Gyro, ALS, Rotation | ✅ | SLPI FastRPC (`/dev/fastrpc-sdsp`), QRTR/IIO, `iio-sensor-proxy` |
| **Stylus** | Xiaomi Smart Pen + IDTP9418 | ✅ | `NVTCapacitivePen` (4096 pressure, tilt) + wireless magnetic charging |
| **Keyboard** | Magnetic Pogo Cover | ✅ | Dedicated DWC3 host (`&usb_2`), preserved pinctrl across blank |
| **Charging** | LN8000 33W + PM8150B | ✅ | 2:1 direct charge pump, USB-PD BC1.2 fallback, 5s CC sticky window |
| **Storage** | Samsung UFS + ICE | ✅ | Locked gears (`37.5–300 MHz`), inline crypto (`ICE v3.1.79`, AES-256-XTS) |
| **Power / USB** | S2idle & USB-C 2.0 OTG | ✅ | S2idle (`0x11`), 300ms power-key grace, DWC3 OTG (`&usb_1`) |
| **Display Out** | USB DisplayLink | ✅ | Supported via `evdi` + DisplayLink daemon |
| **DP Alt-Mode** | USB-C DisplayPort | ❌ | Hardware N/A (USB 3.0 lines not routed to Type-C port) |

---

## Key Kernel & Driver Work

- **Display & Touch:** Pinned DSI `VACTIVE` porch layout with `0x1E4` shadow flush in VFP for tear-free 120Hz ↔ 60Hz DFPS; restored `nabu_sync_pen_direct()` on unblank to prevent 60Hz NT36523 register loss; 2048-entry KTZ8866 curve prevents 60Hz ripple.
- **Iris VPU5:** Ported SM8150 dual-GDSC (`mvs0`/`mvs1`) + dual-clock (`vcodec0_core`/`vcodec1_core`) scaling, deferred OPP voltage ordering, zeroed HFI rings, enforced 11-DPB VP9 capture minimum, and hardened `iris_close()` against late-response UAFs (`H.264`, `HEVC`, `VP9` verified).
- **Audio & DSP:** Added `MultiMedia3` headphone DAI link, `ADSP_EALREADY` port resync in `q6afe-dai.c`, and clean `ASM_DATA_CMD_*_V2` close handling in `q6asm.c`.
- **Charging & Power:** Unlocked LN8000 33W direct charge (`qcom,required-authenticators = <0>`), 5s CC sticky window, `<900mA` IR-drop full-charge guard, `<3.2V` trickle protection, and 300ms `CONFIG_SUSPEND_S2IDLE_WAKE_GRACE` power-key debounce.
- **Storage, Sensors & UKI:** Enabled UFS inline crypto (`&ice`), SLPI FastRPC high-IOVA mapping, early `a640_zap.mbn` initramfs bundling, and automated `ukify` UKI generation (`packages/linux-nabu-74/`).
