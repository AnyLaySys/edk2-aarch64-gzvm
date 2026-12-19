# Windows 11 ARM64 on GZVM：任务列表

状态日期：2026-12-19  
适用目标：`edk2-aarch64-gzvm` + `qemu-gzvm`（ALS）在 MediaTek GenieZone 上启动 Windows 11 ARM64。  
已完成固件提交：`31296a138`（`26.12.19P1 补 GZVM Windows 的 GICv2m MSI、PL011 与 ramfb 模式`）。

## 已完成 / 已验证

- [x] 固件 ACPI 从 FDT 生成并暴露（`PcdForceNoAcpi=TRUE` 只影响 DT 发布；`AcpiTableDxe` 在 GZVM 构建中无条件加载）。真机 UEFI Shell 确认 XSDT 含 FACP/DSDT/GTDT/APIC/MCFG/IORT/SPCR/DBG2/BGRT。
- [x] GICv3 下解析 GICv2m，并在 MADT 发布 GIC MSI Frame（type 0x0D、PhysicalBase `0x08020000`、Flags 1、SPIBase `0x50`、SPICount 随设备数变化）。
- [x] SPCR/DBG2 正确标记 PL011（Interface Type / Port SubType = 3），不再误报 SBSA UART。
- [x] QemuRamfbDxe 增加 1280x800 / 1920x1200 模式，默认 1280x800。
- [x] 真机（`/dev/gzvm` + ALS 预置 qemu-gzvm）验证：新固件 + `-device ramfb` + UEFI Shell 可以启动；GICD_CTLR=0x12、GICD_TYPER=0x50（SecurityExtn=1）。
- [x] 确认 IORT 只有 Root Complex、没有 ITS，与无 SMMU/无 ITS 的 QEMU ACPI 形状一致，不是缺陷。
- [x] 确认 ALS 设备集只有 virtio-blk/net/input/snd + virtio-gpu 或 ramfb；没有 USB/xHCI、NVMe、virtio-scsi、AHCI、TPM。

## P0：先让 Windows 首启走到 OOBE / 桌面

- [ ] **Windows 镜像首启**：准备 OOBE-pending 的 Windows 11 ARM64 **raw** 镜像（viostor + vioinput + 可选 NetKVM；testsigning 或 MS-signed viostor），用 `displayDevice=ramfb`、`cpuCores=1`、`audioOutput=false`、`cdrom=false` 启动，抓串口/KD。验收：过 Windows Boot Manager、winload、OOBE 到桌面；没有则保留可定位的停止点。
- [ ] **PMU / PMCCNTR**：qemu-gzvm 屏蔽 PMU；U-AVF 在同代 GenieZone 上证明 Windows 的 `smss`/`wininit` 可能因 EL0 `MRS PMCCNTR` 触发 `0xC000001D`。需要确认当前 Windows 版本是否仍触发，并选择：qemu/GZ 暴露 PMU，或 Windows 侧 trap adapter/shim。验收：不再因 PMCCNTR 崩溃，或明确记录必须的 workaround。
- [ ] **单核基线 → 多核 PSCI**：先 `-smp 1`；GZ 会拒绝 Windows CPU_ON 非零 context。确认 1 vCPU 可用后，再评估 GZ 修复或 context0 trampoline，推进 2/8 vCPU。验收：单核稳定，多核有明确结论。
- [ ] **Windows 关机 / 重启**：当前 FADT `RESET_REG_SUP=0`，qemu-gzvm 无 PmReset；确认 OOBE 自动重启是否失败。需要时补 QEMU/GZ 的 reset 机制或 Windows 侧处理。验收：reboot/shutdown 可用，或记录 app 侧强制重启流程。

## P1：把首启变成可复现的 ALS 工作区

- [ ] **ALS Windows 配置**：`displayDevice=ramfb`、`cpuCores=1`、`audioOutput=false`、`cdrom=false`、raw 磁盘、`iothread`、按需网络；`uefiPath` 指向新 FD。验收：从 ALS 启动 Windows 镜像，不需要手工命令行。
- [ ] **TRIM / DISCARD**：ALS 当前固定 `discard=unmap`；viostor 有已知 UNMAP 0xD1 风险。设备侧 `discard=off` 或镜像侧 `DisableDeleteNotify`，先选一个并验证。验收：首启/安装/重启过程不再出现 UNMAP 相关 0xD1。
- [ ] **ESP fallback / 持久变量**：无持久 NVRAM 时依赖 `\EFI\BOOT\BOOTAA64.EFI`；确认镜像生成该 fallback。评估 pflash / uefi-vars 方案。验收：空 NVRAM 首启可重复；重启后 BootOrder 行为有文档。
- [ ] **Windows 侧验证当前固件改动**：确认 Windows 使用 GIC MSI Frame（MSI-X 生效）、SPCR/DBG2 PL011 可用于 EMS/KD、ramfb 能切到目标分辨率。验收：Windows 设备管理器/日志证明 MSI-X、串口、显示状态。
- [ ] **重建 qemu-gzvm / ALS 二进制**：设备预置 qemu-gzvm 为 2026-09-05，源码已到 2026-12；复测前用当前源码重建，避免旧二进制差异。验收：记录二进制 commit/构建时间。
- [ ] **多设备 / 多队列 MSI 向量检查**：确认 ALS 6 个设备（含磁盘多队列、音频、GPU）下 GICv2m SPI 数不超 GZ 上限；首启 1 队列可先规避。验收：8 队列/多设备配置有结论。

## P2：后续质量与性能

- [ ] 固件健壮性：`ArmGenericTimerParser` 容忍 5 个 timer 中断（仅 `-machine virt,virtualization=on` 触发）；修正 `ConfigurationManager` 的 `AcpiTableCount` 尾部裁剪逻辑；清理 GZVM DSC 中未进 FDF 的 OVMF ACPI/SMBIOS 模块；为 Release 构建保留 PL011 DebugLib 或证据级别日志。
- [ ] 显示路线：BasicDisplay+ramfb 是首启路径；如要 60fps/可调分辨率，评估 virtio-gpu 线性 GOP + 签名 viogpudo，或 U-AVF 的 IddCx/WGC 路线。
- [ ] 上游化：将 GICv3 下 GICv2m、PL011 ACPI 子类型修复整理成可提交上游 DynamicTablesPkg 的补丁。
- [ ] 文档：把 Windows 首启的最终 app 命令行、镜像版本、BCD 设置、驱动版本、验证日志固化到仓库。

## 已知限制

- 不使用 stock Windows Setup：在 1 vCPU / 无 TPM2 / 无 Secure Boot 下会被拦；使用离线/OOBE-pending 镜像或 WinPE DISM 安装。
- 当前没有 TPM / Secure Boot；UEFI 变量在 RAM；无 USB/NVMe；这些限制对应的替代方案见上。
- U-AVF 的 Windows 产品带自定义 EFI shim/kernel 补丁；其现象和取证方法可参考，不宜整套复制。
