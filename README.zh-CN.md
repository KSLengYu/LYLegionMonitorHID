# LYLegionMonitorHID

[English](README.md)

原仓库名 `LegionMonitorHID`；内核扩展文件名仍为 `LegionMonitorHID.kext`。

面向黑苹果（`x86_64`、`NVRMNVDAFramebuffer` 或 `XeGfxIntelExtFramebuffer`）的 macOS 内核扩展（`com.kslengyu.LegionMonitorHID`，**0.2.3**），把支持 DDC/CI 的外接显示器模拟成 VESA USB Monitor HID 设备，让控制中心与系统设置直接调节外接显示器亮度，不需要后台常驻软件（外接屏亮度键路由依赖系统焦点，未单独实测）。

仓库仅包含源码与构建脚本，不附带预编译 `.kext`。

## 工作原理

- **Info.plist** 使用 `IOProviderClass = IOFramebuffer` 而不是 `IODisplay`：直接匹配 `IODisplay` 会触发 `WindowServer` 沙盒拦截 `system-kext-load` 拒绝加载。
- `LegionMonitorHIDController` 匹配 `NVRMNVDAFramebuffer` 或 `XeGfxIntelExtFramebuffer` 后以 `2 s`（未接外屏时 `1 s`）生命周期轮询监测子级外接 `IODisplay`（跳过 `IOBacklightDisplay`），确认或补入 DisplayID（`0x70`）`tag 0x29` 16 字节 `ContainerID` 扩展块，并随插拔动态发布或销毁带有相同 `kUSBContainerID` 的子设备 `LegionMonitorHID`（`IOHIDDevice`）。
- HID 报告描述符声明 VESA USB Monitor（`0x80`/`0x01`）、Report ID `1`（128 字节 EDID）与 Report ID `2`（`0x82`/`0x10` Brightness，16 位逻辑范围 `4..400`，`UnitExponent = 0`），用于对接 `CoreDisplay`（`DSBrightnessExternalCreate`）和 `corebrightnessd`（`DSHIDDeviceNewExt`）。
- `getReport` / `setReport` 通过 `thread_call_t` 异步工作线程调用 `IOFramebufferI2CInterface` 读写 DDC/CI VCP `0x10`，每次事务用完即关闭 I2C 接口。

## 编译

需要 Xcode 或 CommandLineTools macOS SDK（自动查找 `MacOSX15.5.sdk`、`MacOSX15.4.sdk` 或 `xcrun --sdk macosx --show-sdk-path`）：

```bash
bash build.sh
```

也可以手动指定 `SDKROOT`：

```bash
SDKROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX15.4.sdk bash build.sh
```

产物输出到 **build/LegionMonitorHID.kext**。

## 安装（AuxKC）

将扩展拷入 `/Library/Extensions/LegionMonitorHID.kext` 并修正 `root:wheel` 权限，使用 `kmutil create` 重建 `/Library/KernelCollections/AuxiliaryKernelExtensions.kc`，如系统提示则在"系统设置 -> 隐私与安全性"允许后重启生效。

## Display Overrides 说明

如果 `/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-XXXX/DisplayProductID-YYYY` 里覆写了不含 DisplayID `0x70` / `tag 0x29` `ContainerID` 块的 `IODisplayEDID`，`CoreDisplay` 会优先读取该覆盖文件而看不到内核补入的 `ContainerID`。遇到这种情况时，在对应覆盖 plist 的 EDID 末尾附加含同一 16 字节 UUID（`4C 4D 48 00 <VID_hi> <VID_lo> <PID_hi> <PID_lo> <SN_be32> 4C 47 48 44`）的 `0x70` 扩展块，或删除自定义的 `IODisplayEDID` 覆盖项。

## 实机测试结果

在联想拯救者 Legion Pro 5 `16IAX10`（macOS 26.7.3 `x86_64`，NullMoth `NVRMFB 3.4.1`，RTX 5070 Laptop）外接 LG ULTRAGEAR（`1e6d:5c95`，`DisplayID 458709690`）上实测（无用户态后台工具运行）：

- `CoreDisplay_Display_CopyDisplayContainerID(458709690)` 返回 `4C4D4800-1E6D-5C95-0005-7FF44C474844`。
- `DisplayServicesCanChangeBrightness(458709690)` 返回 `True`（`err = 0`）。
- 调用 `DisplayServicesSetBrightness(458709690, 0.7469)` 将显示器实体 DDC VCP `0x10` 从 `83/100` 调至 `62/100`，恢复后回到 `83/100`；控制中心与系统设置原生滑块可正常调节。
- **0.2.3** 物理 DP 热拔插实测：拔线后销毁旧 HID 节点（`external display detached; tore down HID nub`），插回后重新补入 384 字节 EDID `ContainerID`、第 1 次尝试读出 DDC 亮度 `49/100` 并重建单个 `LegionMonitorHID` 节点，`corebrightnessd` 自动重连（`CanChangeBrightness = True`，后续 `setReport` 写入均 `attempt 1` 成功）。
- **0.2.3** 完整 `0 W D3cold -> D0` 物理拔插 DP 线实测（`off_count=1 -> on_count=1`，独显 `519 ms` 冷唤醒）：插回后重新补入 384 字节 EDID `ContainerID`、发布单个 `LegionMonitorHID` 节点、读回 DDC `58/100`，`corebrightnessd` 自动重连（`CanChangeBrightness = True`、`GetBrightness = 0.7178`，后续 `setReport` 写入均为 `attempt 1` 成功）。
- 混合模式 ACPI S3 睡眠唤醒实测（2026-12-18，搭配 `LegionHybrid` + `xeintelfbsleep=1`）：拔外屏进 `0 W D3cold` S3 -> 睡眠期间插入 DP 线 -> 唤醒（`525 ms` `D3cold -> D0`），`LegionMonitorHID` DDC 第 1 次尝试成功。
- Intel 核显外接 DP（`XeGfxIntelExtFramebuffer`，2026-12-20，`16IAX10` + `LG ULTRAGEAR`，TC1/TC2）：冷启动读取 `ddc(0x10): ok cur=54 max=100`，无 `0xe00002d7` 报错；68 s S3 睡眠、4.468 s 手动唤醒后 `i2c DDC SET val=54 (attempt 1)` 成功。

## 已知限制

- `LegionMonitorHIDController::probe` 目前只匹配 `NVRMNVDAFramebuffer` 和 `XeGfxIntelExtFramebuffer`。
- 每个帧缓冲节点按单台外接显示器处理。
- 睡眠唤醒后的亮度恢复已在 `16IAX10` 混合模式及 Intel 核显外接 DP 的 ACPI S3 实测通过；纯独显模式 S3 与 S0ix 未测。

## 致谢与许可协议

- NullMoth Systems（[nullmoth/nvidia-macos-driver](https://github.com/nullmoth/nvidia-macos-driver)）：`NVRMNVDAFramebuffer` / `NVRMFB`。
- [BSD 2-Clause License](LICENSE)
