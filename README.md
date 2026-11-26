# ColorOS 17 Vibrator & Haptics AIDL V2 Bridge (`tanzanite`)

A standalone, zero-`libc++_shared.so` native C++ AIDL V2 Vibrator HAL bridge that translates **ColorOS 17 `IVibrator` V2 + `IOplusVibrator` V2 (Richtap / Linear Motor Extension)** haptic calls onto **Xiaomi / MediaTek ERM vibrator sysfs backends** (`/sys/class/leds/vibrator` or `/sys/class/timed_output/vibrator`).

---

## Test Environment & ROM Baseline

| Component | Details |
| :--- | :--- |
| **Test Device** | Redmi Note 14 4G (`tanzanite`, SKU `tanzanite_n_gl`) |
| **SoC / ABI** | MediaTek Helio G99-Ultra (`MT6789`), `arm64-v8a`, VNDK 31 |
| **Display** | 1080×2400 AMOLED (`panel_o7_38_0c_0a_dsc_vdo`) |
| **Kernel** | `5.10.251-HayaseYuuka-v3.4-MillenniumTeam+` (**SELinux Enforcing**) — also tested on `5.10.269-EvernightKernel-Android-PERMISSIVE` |
| **Stock Firmware (Base Vendor)** | HyperOS 2 — `OS2.0.214.0.VOGEUXM` (`Redmi/tanzanite/tanzanite:12/SP1A.210812.016/OS2.0.214.0.VOGEUXM:user/release-keys`, Android 12 / SDK 31 vendor) |
| **ColorOS Version** | ColorOS 17 (`V17.0.0`, Android 17 / SDK 37) |
| **ColorOS Base ROM** | OnePlus Ace 5 Ultra CN (`PLC110`), `PLC110_11_A.01` (`PLC110_11.A.01_001_202610210112`, `CP2A.260605.016 release-keys`) |
| **Deployment Method** | DSU (`vendor.img` repacked with `mkfs.erofs`) |

---

## What Is Bridged

| Layer | Target / Backend |
| :--- | :--- |
| **Exposed Service** | `android.hardware.vibrator.IVibrator/default` (Stable AIDL V2, hash `ea8742d6993e1a82917da38b9938e537aa7fcb54`) |
| **Attached Binder Extension** | `vendor.oplus.hardware.oplusvibrator.IOplusVibrator` (Stable AIDL V2, hash `b103e6d812aa472b9c5b7deefd7986fa729ce1a8`, attached via `AIBinder_setExtension`) |
| **Kernel Hardware Backend** | Primary: `/sys/class/leds/vibrator/{state,duration,activate}` (MTK LEDs transient trigger)<br>Fallback: `/sys/class/timed_output/vibrator/enable` |
| **Replaces Stock Binary** | `/vendor/bin/hw/android.hardware.vibrator-service.mediatek` (lacks `IOplusVibrator` V2 extension and `CAP_COMPOSE_EFFECTS` / ColorOS waveform haptics) |

---

## Files Bridged / Modified

| File Path | Action | Mode / Owner | SELinux Context |
| :--- | :--- | :--- | :--- |
| `vendor/bin/hw/android.hardware.vibrator-service.tanzanite` | **Added** | `0755` (`0:2000`) | `u:object_r:hal_vibrator_default_exec:s0` |
| `vendor/etc/init/vibrator-mtk-default.rc` | **Replaced** | `0644` (`0:0`) | `u:object_r:vendor_configs_file:s0` |
| `vendor/etc/vintf/manifest/vibrator-mtk-default.xml` | **Replaced** | `0644` (`0:0`) | `u:object_r:vendor_configs_file:s0` |

> [!NOTE]
> The stock `/vendor/bin/hw/android.hardware.vibrator-service.mediatek` binary can remain untouched on `/vendor` because `vibrator-mtk-default.rc` redirects `service vendor.vibrator-default` to `/vendor/bin/hw/android.hardware.vibrator-service.tanzanite`.

### Required ColorOS Feature XMLs (`my_product/etc/permissions/`)
For ColorOS O-Haptics / `linearmotor` UI integration, verify these stock ColorOS feature XML entries exist:
- `oplus.feature.android.xml`: `oplus.software.vibrator_lmvibrator`, `oplus.software.vibrator_richctap`, `oplus.hardware.vibrator_oplus_v1`, `oplus.hardware.vibrator_xlinear_type`
- `oplus.product.feature_multimedia_unique.xml`: `oplus.software.haptic_vibrator_v1.support`

---

## How the Logic Works

### Why Stock MTK Vibrator Breaks on ColorOS 17
ColorOS 17's `OplusLinearmotorVibratorService` (`linearmotor`) and SystemUI / FOD / keyboard haptics do **not** only call standard AOSP `IVibrator::on()`. They retrieve a VINTF binder extension via `IBinder.getExtension()` expecting **`vendor.oplus.hardware.oplusvibrator.IOplusVibrator` V2**, and invoke ColorOS-specific transactions such as:
- `linearMotorVibratorOn(waveformId, strength, loop)` (tx `15`) — used by UI clicks, FOD success/error (`waveformId=69`), lockscreen, and ringtones
- `performHe(...)` / `performEnvelope(...)` / `performRtp(...)` (tx `10..12`) — Richtap / O-Haptics effects
- `setDynamicScale`, `setAmplitude`, `setVmax`, `setVibratorTouchStyle` (tx `2, 5, 19, 26`)

Without the `IOplusVibrator` extension, ColorOS either silently drops all system haptics or fails haptic initialization. Furthermore, ERM motors on MTK devices require a minimum spin-up pulse (~14 ms) or short LRA pulses (<10 ms) feel completely dead.

### Bridge Architecture

```mermaid
flowchart TD
    A["ColorOS 17 Framework<br/>VibratorManagerService + LinearmotorService"] -->|"IVibrator V2 tx 1..24"| B["VibratorAidlBridge<br/>(android.hardware.vibrator-service.tanzanite)"]
    A -->|"IBinder.getExtension() -> IOplusVibrator V2 tx 1..28"| B
    B --> C["ERM Pulse & Waveform Mapper<br/>scaleErmDuration() >= 14ms spin-up clamp<br/>Error waveforms -> crisp double-pulse"]
    C --> D["Sequencer Worker Thread<br/>(mutex + condition_variable + sequence cancel)"]
    D -->|Primary| E["/sys/class/leds/vibrator/{state,duration,activate}"]
    D -->|Fallback| F["/sys/class/timed_output/vibrator/enable"]
    D -->|"IVibratorCallback::onComplete() tx 1"| A
```

### Detailed Implementation Breakdown
1. **Dual VINTF-Stable Binder Setup (`createVibratorServiceBinder`)**:
   - Registers `android.hardware.vibrator.IVibrator/default` marked with `AIBinder_markVintfStability()`.
   - Creates a second VINTF-stable binder for `vendor.oplus.hardware.oplusvibrator.IOplusVibrator` and attaches it directly to the primary `IVibrator` binder via `AIBinder_setExtension(vib, oplusExt)`.
2. **Standard AIDL V2 `IVibrator` (`onTransactVibrator`, tx `1..24`)**:
   - Advertises capabilities `CAP_ON_CALLBACK | CAP_PERFORM_CALLBACK | CAP_AMPLITUDE_CONTROL | CAP_COMPOSE_EFFECTS`.
   - Implements `on`, `off`, `perform` (`CLICK`, `DOUBLE_CLICK`, `TICK`, `THUD`, `POP`, `HEAVY_CLICK`, `TEXTURE_TICK`), `setAmplitude`, `getSupportedPrimitives` (`1..8`), `getPrimitiveDuration`, and `compose` (unpacking `CompositeEffect[]` parcelables into timed `VibSegment` sequences).
   - Fires `IVibratorCallback::onComplete()` (tx `1`, `FLAG_ONEWAY`) asynchronously when a job finishes without cancellation.
3. **ColorOS 17 `IOplusVibrator` V2 Extension (`onTransactOplusVib`, tx `1..28`)**:
   - Maps `linearMotorVibratorOn(waveformId, strength, loop)` (tx `15`) onto ERM-tuned pulses:
     - Error/warning IDs (`3, 4, 68, 69, 153`, including FOD mismatch `69`) -> crisp double-pulse (`on`, 45 ms gap, `on`).
     - UI click / keyboard / FOD success (`0, 1, 2, 100..115, 152, 154, 407`) -> crisp 22 ms scaled pulse.
     - Looped ringtones (`loop=true`) -> 140 ms on / 220 ms off cycle until `linearMotorVibratorOff` or `stop`/`off`.
   - Maps `performHe` (tx `12`), `performEnvelope` (tx `10`), and `performRtp` (tx `11`) into clamped spin-up-safe pulses.
   - Tracks `setDynamicScale`, `setAmplitude`, `setVmax`, and `setVibratorTouchStyle` cleanly so Settings sliders work without binder errors.
4. **Thread-Safe Preemptible Sequencer (`vibratorWorkerLoop`)**:
   - Uses a monotonic sequence counter (`gCurrentSeq`) and `std::condition_variable::wait_for` so a new haptic request or `off()`/`stop()` immediately cancels any in-flight segment, stops the motor (`activate=0`), and cleanly releases `IVibratorCallback` strong references.
5. **Runtime Debug Log Toggle (`bridge_log.h`)**:
   - Quiet by default (only 1-line boot banner and errors logged). Toggle live without rebooting:
     ```bash
     adb shell setprop persist.vendor.cos.bridge.debug 1   # enable verbose logs
     adb shell setprop persist.vendor.cos.bridge.debug 0   # silence verbose logs
     ```

---

## SELinux Enforcing Policy

See [`config/selinux_enforcing.cil.snippet`](config/selinux_enforcing.cil.snippet) for the audited Android 17 / VNDK 31 CIL rules for `hal_vibrator_default` (`sysfs_leds_31_0` + binder client pairs).

---

## Installation (Vendor Overlay)

1. Download the `v1.1.0` release archive (or build from source) and copy the `vendor/` files into your port's vendor tree:
   - `vendor/bin/hw/android.hardware.vibrator-service.tanzanite`
   - `vendor/etc/init/vibrator-mtk-default.rc`
   - `vendor/etc/vintf/manifest/vibrator-mtk-default.xml`
2. Append the entries from [`config/vendor_fs_config.snippet`](config/vendor_fs_config.snippet) and [`config/vendor_file_contexts.snippet`](config/vendor_file_contexts.snippet) to your `vendor_fs_config` and `vendor_file_contexts`.
3. If running **SELinux Enforcing**, merge [`config/selinux_enforcing.cil.snippet`](config/selinux_enforcing.cil.snippet) into your vendor SELinux policy (and recompile `precompiled_sepolicy`).
4. Repack `vendor.img` (e.g., `mkfs.erofs`).

---

## Building from Source

```bash
export NDK_DIR=/path/to/android-ndk-r27c
export BINDER_NDK=/path/to/stock_cos/system/system/lib64/libbinder_ndk.so
./build.sh
```

Zero `libc++_shared.so` dependency (`-static-libstdc++`).

---

## Verification & Self-Test

```bash
adb push vendor/bin/hw/android.hardware.vibrator-service.tanzanite /data/local/tmp/vib_test
adb shell 'chmod 755 /data/local/tmp/vib_test && /data/local/tmp/vib_test --self-test'
# Expected: exit code 0, IVibrator ver=2, IOplusVibrator ext ver=2, perform & linearMotorVibratorOn OK

adb shell service check android.hardware.vibrator.IVibrator/default
adb shell cmd vibrator_manager synced oneshot 100
```

---

## Troubleshooting Guide

Enable verbose runtime logs first:
```bash
adb shell setprop persist.vendor.cos.bridge.debug 1
adb logcat -s VibratorAidlBridge VibratorManagerService OplusLinearmotorVibratorService
```

| Symptom | Likely Cause | How to Check & Fix |
| :--- | :--- | :--- |
| **No vibration anywhere (even `cmd vibrator_manager`)** | Service not running, or `/sys/class/leds/vibrator/*` ownership/SELinux denial | Run `adb shell service check android.hardware.vibrator.IVibrator/default` and `adb shell ls -lZ /sys/class/leds/vibrator/`. Check `adb logcat -d \| grep avc:.*vibrator` — ensure `hal_vibrator_default` has `sysfs_leds_31_0` read/write and `vibrator-mtk-default.rc` chowns the sysfs nodes to `system:system`. |
| **Calls/alarms vibrate, but ColorOS UI clicks / FOD / O-Haptics are silent** | Missing ColorOS `oplus.software.vibrator_lmvibrator` feature XML or `IOplusVibrator` extension not attached | Run `--self-test` to confirm `IOplusVibrator ext ver=2`. Check `adb shell dumpsys linearmotor` and verify `oplus.feature.android.xml` declares `oplus.software.vibrator_lmvibrator`. |
| **Short UI clicks feel completely dead or barely noticeable** | ERM motor spin-up inertia exceeds pulse duration | `scaleErmDuration()` clamps short pulses to `>= 14 ms`; on heavier ERM motors you can raise the minimum clamp (e.g. `18..22 ms`) in `src/vibrator_bridge.cpp` and rebuild. |
| **Vibration stays stuck ON after an incoming call / ringtone** | `linearMotorVibratorOff` or `off()` didn't reach the bridge | With `debug=1`, verify `VibratorAidlBridge` logs `off()` / `linearMotorVibratorOff()` and writes `0` to `/sys/class/leds/vibrator/activate`. |

---

## License

MIT License — see [LICENSE](LICENSE).
