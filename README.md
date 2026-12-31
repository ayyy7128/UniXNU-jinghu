# UniXNU-jinghu — macOS 27.3 on Xiaomi Pad 7 Ultra (`jinghu` / XRING O1)

[![Platform](https://img.shields.io/badge/Device-Xiaomi%20Pad%207%20Ultra%20(jinghu)-orange)]()
[![SoC](https://img.shields.io/badge/SoC-Xiaomi%20XRING%20O1%20(O80)-blue)]()
[![OS](https://img.shields.io/badge/macOS-27.3%20(26C5035r%20arm64e)-black)]()
[![License](https://img.shields.io/badge/License-BSD--2--Clause--Patent-green)](LICENSE)

小米平板 7 Ultra（代号 **`jinghu` / `O80` / `25032RP42C`**，玄戒 **XRING O1** 10 核 3 集群 AMP + **Immortalis-G925 MC16** GPU）的 **macOS 27.3 (`26C5035r`, arm64e, 16 KiB 页)** UniXNU 设备仓、全套原生驱动源码、补丁与构建工具集（当前实机基线：**Boot 140**）。

> **免责声明 / Legal Notice**  
> 本仓库仅包含自主编写与开源协议下的驱动源码、设备树、补丁及构建脚本，**不包含**任何 Apple 闭源二进制（IPSW / kernelcache / kext / TrustCache）、小米专有固件（`.bin` / `.fw`）或个人设备三码/密钥。用户需自行从官方渠道提取所需系统与设备固件。

---

## 核心特性与硬件适配状态（Boot 140 实机基线）

| 模块 | 状态 | 实机验证详情 |
| --- | :---: | --- |
| **三系统引导 (Project Silicium UEFI v82)** | ✅ | 集成 `UniXNU.efi` + `DarwinBoot.efi` 于 [Mu-XringO1](https://github.com/ayyy7128/Mu-XringO1)，与 Windows 11 / Android HyperOS / Linux 共存，支持 macOS 内直接 Wi-Fi OTA 刷写 ESP (`macos_ota_esp_fat32.pl`) |
| **XNU 27.3 内核、10 核 AMP & 9.35 GiB 双 Bank 内存** | ✅ | 3 集群 AMP Edge (`armcpu-edge=1`)、Bank 0+1 9.35 GiB 物理内存、双 Bank `pmap.c` Normal-NC + FlushPoC (UniXNU PR #464/#465)、`0xA0040000` RAMOOPS 崩溃日志自愈 |
| **UFS 持久化存储（零改 GPT）** | ✅ | 复用独立分区 `sdc83` (`SHNGROOT v2` + 64 GiB 持久化 APFS Data) + 围栏化 `sdc81` ESP，不改动安卓/Win11 分区表 |
| **3200×2136 120Hz Dual-DSI2 OLED** | ✅ | 实时线程 (`pri=81`) DPU TBU 零拷贝直出、14-bit DBV 原生亮度滑块、霍尔翻盖开盖秒亮 |
| **Immortalis-G925 MC16 GPU (`NativeMaliMetalV2`)** | ⚠️ | 桌面、WindowServer、Safari、常规 App 120Hz 硬件加速流畅，TILER_OOM 128 MiB 动态扩容、AFBC 16×16、CSF 硬件自动复位自愈 (`maliRecoverHardwareLocked`)、Tier 0/1/2 DVFS；**已知问题见下方** |
| **VC9000D 4K 10-bit 硬件视频解码** | ✅ | H.264 / HEVC 8-bit & 10-bit Main10 4K 硬解（71 FPS @ 4K 10-bit），`AVAssetReader + IOSurface` 40/40 帧 0 超时，空闲自动下电 |
| **MT6639 Wi-Fi 7 & AirDrop (`awdl0`)** | ✅ | PCIe1 MT6639 Wi-Fi 7 (`1201 Mbps` 5GHz/80MHz)、`airportd` 扫描 25–28 AP、软件 `awdl0` UP/RUNNING + `rapportd` AirDrop 兼容钩子 |
| **MT6639 蓝牙 (`UART3 4Mbps`)** | ✅ | `/dev/cu.BLTH` + Type-0 `bluetoothd`，支持小米焦点笔 M80P 加密连接与蓝牙音频 |
| **8 扬声器 Halo DSP & CS47L92 四麦全双工** | ✅ | HiFi5 ADSP + 8/8 颗 Halo DSP 功放 + CS47L92 38 项 RevA 勘误 + FLL1HJ 锁相 48kHz + TDM9 4×32-bit 四麦均衡采集 |
| **Goodix 7997F 十指触控 & 小米焦点笔 M80P** | ✅ | 51×76 四向校正、4096 级压感、原生 TLV 0x5A 射频、SC9625 磁吸无线充、类 HyperOS 顶部毛玻璃悬浮弹窗 (`JinghuPenHud.swift`) |
| **官方磁吸 Pogo 键盘 / 触控板 (Nanosic WN8030)** | ✅ | I2C10 原生 HID 键盘与触控板，支持低功耗待机 |
| **原生 Apple Touch ID (Goodix 3956 + BiometricKit)** | ✅ | `/private/var/ngpu/libexec` union mount 接管 `biometrickitd`，`MinimalAppleACM` Policy 1 (锁屏) + Policy 2 (KofN `type=7`)，实机收编多枚指纹 |
| **光线传感器 & CoreBrightness 自动亮度** | ✅ | SensorHub `stk3bcx` (NS-EL1) + `ShengAlsHidService`，实机闭环动态调节屏幕亮度 |
| **物理按键 & 10 核真休眠 (`platform-sleep=1`)** | ✅ | 9 从核 PSCI `CPU_OFF`/`CPU_ON` 无损恢复 (`cpu_off_fail=0`)、SPMI 电源键 (`0x20`) / 侧边指纹 (`GPIO_005`) / 霍尔翻盖 (`GPIO_010`) 防风暴 GPIO0 SPI 183 唤醒 |
| **满血快充 (65W/120W SC8577 电荷泵) & 硬件 RTC** | ✅ | 小米 65W Mi-PPS 2:1 电荷泵实测 55.1W (`17.24V/3.20A`, 电池端 `+5853mA`)、SPMI PMIC 硬件 RTC 三系统时间同步 |
| **USB-C Host (xHCI) & 前后摄像头** | ✅ | DWC3 + SC660X DRP + 20ms OTG 5V 预充防浪涌；前置 OV32D40 2×2 降噪去紫 + 虚拟 UVC 桥接，退出 0 功耗下电 |
| **Apple 服务 (Apple ID / iCloud / App Store / APNs)** | ⚠️ | 支持 SMBIOS 三码、`Anisette`、`hvg_sysctl` 真机隐藏与 `libunixnu_ids/airdrop/music_bridge` 兼容库；无硬件 SEP 导致 BAA 不可用，部分场景需重新输入密码刷新钥匙串 |
| **VIP9000 MP6 NPU (44 TOPS) & USB-C DP 外接输出** | 🚧 | NPU 已完成 Stage 3 只读遥测与 SMC/vring 自检（接入 `JinghuStatus.app`）；USB-C DP PD/HL5281/PS5169 链路就绪，默认安全待命 (`jinghu-dp-auto=0`) |

---

## 已知问题（Known Issues）

欢迎社区 PR 共同完善以下遗留问题：

1. **首次开机预登录界面黑壁纸 & 辅助功能键盘未自动弹出**：系统升级/重开机首次进入预登录（FileVault / Pre-login）阶段时，仍可能出现黑屏壁纸且屏幕软键盘未自动弹出（外接 USB / Pogo 键盘或指纹/密码登录后桌面正常）。
2. **天气 App 与地图 App 的 GPU 渲染异常**：虽然 Boot 140 在 `NativeMaliMetal` 中修复了 VS/FS buffer 判空 (`Cmp missing SSA operand`) 并合入了双 Bank `pmap` 缓存一致性补丁，但实机上 **天气 App 仍存在方块渲染伪影**，**地图 App 3D VectorKit 视图仍为黑屏**，需进一步排查 `NativeMaliMetalV2` / Mesa Panfrost Valhall 对 Apple VFX 与 VectorKit 管线的兼容性。
3. **无 SEP 设备上的 Apple 服务限制**：由于非 Apple Silicon 硬件缺少物理 SEP / PMGR，内核保留 `vmm-present=1` 并通过 `hvg_sysctl.c` 对关键进程隐藏；BAA 硬件证明不可用，且部分账号/钥匙串凭据需手动重新验证或配合 `UniXNU/AppleAuthStore` 完整栈使用。
4. **NPU 推理与 USB-C DP 外接双屏**：VIP9000 NPU Stage 4/5 NNRT 算子推理与 USB-C DP 外接显示器双屏输出尚待继续适配。

---

## 仓库目录结构

```text
UniXNU-jinghu/
├── board.toml                         # UniXNU Format 2 板级定义
├── feeds.toml                         # 上游 SoC (xring-o1) 与 NativeMaliMetal 依赖锁定
├── configs/
│   ├── jinghu_macos_defconfig         # macOS 27.3 defconfig
│   └── unixnu.toml.example            # Boot 140 实机启动配置示例
├── dts/
│   └── jinghu.dts                     # Xiaomi Pad 7 Ultra (O80) 设备树（12 GiB 内存映射与外设）
├── drivers/                           # 板级原生驱动源码
│   ├── JinghuAudio/                   # 8 扬声器 Halo DSP + CS47L92 四麦阵列
│   ├── JinghuBt/                      # MT6639 UART3 蓝牙与 /dev/cu.BLTH
│   ├── JinghuCamera/                  # 摄像头公共头文件
│   ├── JinghuDisplay/                 # OLED 背光、DVFS 性能调度、USB-C DP
│   ├── JinghuPower/                   # 电池/快充、按键/霍尔/RTC、指纹、ALS、Pogo、NPU、SC9625 笔座、真休眠、HID
│   ├── JinghuRamOverlay/              # 内存覆盖层持久化辅助
│   ├── JinghuTouch/                   # Goodix 7997F 十指触控 + 小米焦点笔 M80P TLV 0x5A
│   ├── JinghuUsb/                     # DWC3 xHCI Host + SC660X DRP + SC8577 互锁
│   ├── JinghuVdec/                    # VC9000D 硬件视频解码桥接
│   ├── JinghuWifi/                    # MT6639 Wi-Fi 7 NVRAM + 软件 AWDL 胶水层
│   ├── MinimalAppleACM/               # 原生 Apple ACM / Touch ID Policy 1 & 2 (KofN)
│   ├── NativeMaliMetal/               # macOS 27.3 Metal v2 ObjC++ 封装 (NativeMaliMetalV2_macos27.mm)
│   ├── XringMaliCsf/                  # Mali-G925 CSF 内核态驱动与硬件自动复位自愈
│   └── XringUfs/                      # 围栏化 UFS 存储驱动
├── package/                           # 源码级根绑定与 DPU TBU/心跳服务 (JinghuSourceStorage.cpp)
├── patches/
│   ├── xnu/                           # XNU 26C5035r 补丁序列 (ramoops, pmap 双 Bank WC/FlushPoC, hvg_sysctl, libexec union, platform-sleep)
│   └── upstream/                      # 相对上游仓库的完整 diff 补丁
│       ├── NativeMaliMetal-jinghu-macos27.patch
│       ├── UniXNU-xring-o1-common-jinghu.patch
│       ├── UniXNU-host-jinghu.patch
│       ├── AppleKeyStoreState-jinghu.patch
│       └── GopFramebuffer-jinghu.patch
├── scripts/
│   ├── fp/                            # 原生 Touch ID 守护进程源码 (jinghu_biometricd.m, jinghu_goodix_bridge.c, PAM/Auth 插件)
│   ├── pen/                           # 小米焦点笔悬浮弹窗 (JinghuPenHud.swift) 与 BLE 助手
│   ├── status/                        # Pad 7 Ultra 硬件体检状态栏助手 (JinghuStatus.swift)
│   └── od/                            # OpenDirectory 健康自检脚本
└── tools/                             # 交叉构建、打包、UEFI 合成与 macOS 内 Wi-Fi OTA 刷写脚本
```

---

## 构建与部署概览

### 1. 准备上游依赖
本仓库基于以下开源项目构建（版本锁定见 [`feeds.toml`](feeds.toml)）：
- [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU)（主构建框架与 XNU 26C5035r 交叉工具链）
- [liang1228/UniXNU-xring-o1-common](https://github.com/liang1228/UniXNU-xring-o1-common)（玄戒 O1 公共 SoC 驱动）
- [liang1228/NativeMaliMetal](https://github.com/liang1228/NativeMaliMetal)（Mali Valhall CSF v13 Metal 运行时与 AIR-to-NIR 编译器）
- [ayyy7128/Mu-XringO1](https://github.com/ayyy7128/Mu-XringO1)（Project Silicium 多系统 UEFI）

拉取上述仓库后，按需应用 `patches/upstream/*.patch` 与 `patches/xnu/*.patch`。

### 2. 构建核心产物（Linux / WSL2 交叉编译）
1. **构建板级驱动与 XNU 内核**：
   - 使用 `tools/build_jinghu_legacy_display.py` 与 `tools/build_jinghu_source_storage.py` 编译板级驱动库；
   - 重链 `mach.development.bcm2837.unstripped`，执行 `./unixnu prelink --device <UniXNU-jinghu> --os macos-27`；
   - **关键提示**：`prelink` 后需将内层 Mach-O 头 `@0x8008` 从 `0x80000002` 修正为 `0xC0000002`（避免 `DarwinBoot.efi` 报 `load error`），并以 `UNIXNU_XNU_ARCH=arm64e` 运行 `seal-source-crypto-kernel.py` 完成 POST 封签。
2. **构建 GPU Metal 驱动包与 TrustCache**：
   - 运行 `tools/build_jinghu_mali_metal_bundle.py` 编译 `NativeMaliMetalV2.bundle` 并打包 `kernel.macho.gpuaddon` + `kernel.macho.trustcache`；
   - 如启用原生 Touch ID / 兼容库，使用 `tools/update_jinghu_trustcache.py` 合并所有自定义二进制的 CDHash。
3. **部署与 Wi-Fi OTA 更新**：
   - 引导配置参考 [`configs/unixnu.toml.example`](configs/unixnu.toml.example)，将 `kernel.macho`、`kernel.macho.gpuaddon`、`kernel.macho.trustcache` 及 `unixnu.toml` 放置于 ESP 分区的 `\EFI\UniXNU\Payloads\`；
   - 进入 macOS 后，可直接通过 `tools/macos_ota_esp_fat32.pl` 对 UFS ESP 原生裸盘执行带 100% SHA-256 回读校验的免安卓 Wi-Fi OTA 更新：
     ```bash
     sudo perl macos_ota_esp_fat32.pl --write  /dev/rdiskX EFI/UniXNU/Payloads/kernel.macho /tmp/kernel.macho
     sudo perl macos_ota_esp_fat32.pl --verify /dev/rdiskX EFI/UniXNU/Payloads/kernel.macho /tmp/kernel.macho
     ```

---

## 致谢（Credits）

- **[UniXNU](https://github.com/UniXNU)** — 提供了强大的非苹果 ARM64e 设备运行 XNU / macOS 的基础框架、工具链与上游参考（含 `sheng` 适配与 `AppleAuthStore` 等项目）
- **[liang1228](https://github.com/liang1228)** — 玄戒 O1 公共驱动库 (`UniXNU-xring-o1-common`) 与 Mali Valhall 原生 Metal 栈 (`NativeMaliMetal`) 的开创性工作
- **[Project Silicium / Mu-XringO1](https://github.com/ayyy7128/Mu-XringO1)** — 多系统 ARM64 UEFI 底座
- **[Mesa Panfrost](https://mesa3d.org/)** — Valhall 着色器编译器与硬件描述符定义
- **[Hi-Jiajun (KiLiminal)](https://github.com/Hi-Jiajun)** & **PaeoniaOS** — 玄戒 O1 硬件寄存器与外设研究参考

---

## 开源协议

本项目采用 **[BSD-2-Clause-Patent](LICENSE)** 协议开源。
