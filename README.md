# LYLegionMonitorHID

[中文](README.zh-CN.md)

Renamed from `LegionMonitorHID`; the kext is still `LegionMonitorHID.kext`.

macOS `x86_64` kernel extension (`com.kslengyu.LegionMonitorHID`, **0.2.3**) for Hackintosh systems using `NVRMNVDAFramebuffer` or `XeGfxIntelExtFramebuffer` to expose an external DDC/CI display as a VESA USB Monitor HID device so Control Center and System Settings control the monitor natively with no background app (external-display brightness key routing depends on macOS display focus and was not separately verified).

Source and build script only; no prebuilt `.kext` binaries are included.

## How it works

- `IOProviderClass` is set to `IOFramebuffer` instead of `IODisplay` because matching on `IODisplay` triggers a `WindowServer` sandbox denial (`deny(1) system-kext-load`).
- `LegionMonitorHIDController` probes `NVRMNVDAFramebuffer` or `XeGfxIntelExtFramebuffer`, tracks its `IODisplay` child (skipping `IOBacklightDisplay`) on a `2 s` lifecycle poll (`1 s` when unplugged), ensures the display EDID contains a DisplayID (`0x70`) tag `0x29` 16-byte `ContainerID` block, and spawns or tears down the `LegionMonitorHID` (`IOHIDDevice`) child publishing the matching `kUSBContainerID`.
- The HID report descriptor exposes VESA USB Monitor Control (`0x80`/`0x01`), Report ID `1` (128-byte EDID), and Report ID `2` (`0x82`/`0x10` Brightness, 16-bit range `4..400`, `UnitExponent = 0`) so both `CoreDisplay` (`DSBrightnessExternalCreate`) and `corebrightnessd` (`DSHIDDeviceNewExt`) bind to it.
- `getReport` and `setReport` bridge to `IOFramebufferI2CInterface` DDC/CI VCP `0x10` via an async `thread_call_t` worker, opening and closing the I2C interface per transaction.

## Build

Requires Xcode or CommandLineTools macOS SDK (`MacOSX15.5.sdk`, `MacOSX15.4.sdk`, or active `xcrun --sdk macosx --show-sdk-path`):

```bash
bash build.sh
```

Or specify an SDK explicitly:

```bash
SDKROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX15.4.sdk bash build.sh
```

Output is written to **build/LegionMonitorHID.kext**.

## Install (AuxKC)

Install to `/Library/Extensions/LegionMonitorHID.kext` with `root:wheel` ownership, rebuild `/Library/KernelCollections/AuxiliaryKernelExtensions.kc` with `kmutil create`, approve the kext in System Settings -> Privacy & Security if prompted, and reboot.

## Display Overrides note

If `/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-XXXX/DisplayProductID-YYYY` overrides `IODisplayEDID` without a DisplayID `0x70` / tag `0x29` `ContainerID` block, `CoreDisplay` reads the override EDID first and skips the kernel-patched `ContainerID`. Append a 128-byte `0x70` extension block carrying the same 16-byte UUID (`4C 4D 48 00 <VID_hi> <VID_lo> <PID_hi> <PID_lo> <SN_be32> 4C 47 48 44`) to the override plist, or remove the custom `IODisplayEDID` override.

## Tested setup

Tested on Lenovo Legion Pro 5 `16IAX10` (macOS 26.7.3 `x86_64`, NullMoth `NVRMFB 3.4.1`, RTX 5070 Laptop) with an LG ULTRAGEAR (`1e6d:5c95`, `DisplayID 458709690`):

- `CoreDisplay_Display_CopyDisplayContainerID(458709690)` returned `4C4D4800-1E6D-5C95-0005-7FF44C474844`.
- `DisplayServicesCanChangeBrightness(458709690)` returned `True` (`err = 0`).
- `DisplayServicesSetBrightness(458709690, 0.7469)` moved monitor DDC/CI VCP `0x10` from `83/100` to `62/100` and restored to `83/100`, with no user-space helper running.
- Physical DP unplug/replug on **0.2.3**: unplugging tore down the old HID nub (`external display detached; tore down HID nub`), replugging re-injected the 384-byte EDID `ContainerID`, read DDC `49/100` on attempt 1, republished a single `LegionMonitorHID` child, and `corebrightnessd` rebound automatically (`CanChangeBrightness = True`, subsequent `setReport` writes succeeded on attempt 1).
- Full `0 W D3cold -> D0` physical DP unplug/replug on **0.2.3** (`off_count=1 -> on_count=1`, `519 ms` GPU wake): re-injected the 384-byte EDID `ContainerID`, published a single `LegionMonitorHID` child, read DDC `58/100`, and `corebrightnessd` rebound automatically (`CanChangeBrightness = True`, `GetBrightness = 0.7178`, subsequent `setReport` writes succeeded on attempt 1).
- Hybrid ACPI S3 sleep/wake (2026-12-18 with `LegionHybrid` + `xeintelfbsleep=1`): unplugged `0 W D3cold` S3 -> plug DP cable while asleep -> wake (`525 ms` `D3cold -> D0`), `LegionMonitorHID` DDC `attempt 1` succeeded.
- Intel iGPU external DP on `XeGfxIntelExtFramebuffer` (2026-12-20 on `16IAX10` + `LG ULTRAGEAR`, TC1/TC2): cold boot returned `ddc(0x10): ok cur=54 max=100` with no `0xe00002d7` errors; after 68 s S3 sleep and 4.468 s manual wake, `i2c DDC SET val=54 (attempt 1)` succeeded.

## Known limitations

- `LegionMonitorHIDController::probe` currently matches `NVRMNVDAFramebuffer` and `XeGfxIntelExtFramebuffer` only.
- Assumes one external `IODisplay` per matched framebuffer head.
- Sleep/wake brightness recovery is verified on Hybrid ACPI S3 wake and Intel iGPU external DP S3 wake on `16IAX10`; dGPU-only S3 and S0ix are untested.

## Credits and license

- NullMoth Systems ([nullmoth/nvidia-macos-driver](https://github.com/nullmoth/nvidia-macos-driver)): `NVRMNVDAFramebuffer` / `NVRMFB`.
- [BSD 2-Clause License](LICENSE)
