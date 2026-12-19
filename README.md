# TALIH-PD1-lk

面向 学而思 XPad 2023（TALIH-PD1，MT8788 / tb8788p1_64_wifi）的开发与测试用 Little Kernel（LK）bootloader。平台为 UFS、A/B 双分区、无 modem。

本构建仅用于开发与测试：镜像认证和刷写权限校验已关闭，seccfg 只读且不会写回安全配置。请勿用于生产设备或安全启动场景。

## 主要特点

- 独立 target/project：`tb8788p1_64_wifi`。
- LK 显示初始化：HX83102P TDDI 1600x2176 4-lane DSI 面板、IT6112 MIPI 桥（I2C3@0x56 及伴随器件 0x5e）、OCP2138 偏压（I2C1@0x3e）与背光；开机 logo 旋转 270 度显示，充电接口朝下。
- TALIH-PD1 A/B 启动：使用 para 分区的 BCAB A/B 记录；无 misc 分区时在内存中构造 AVB slot 元数据，沿用 preloader 选中的 slot。
- Fastboot：支持 `adb reboot bootloader`、`adb reboot fastboot`、`fastboot reboot-bootloader`（BCB/RTC PDN1 bit13）；识别并清理 para 中的 `boot-recovery --fastboot`、`boot-fastboot`、`bootonce-bootloader` BCB，保留 BCAB 与 env 区域。
- 开发调试：跳过 off-mode charging；从 proinfo 读取 32 字节条码作为序列号；LK 日志在跳转内核前及 fastboot 入口落盘 expdb。
- 启动参数：不附加 fstab suffix；ramoops 使用 TALIH-PD1 的 pstore 预留地址；不加载 modem。
- 签名与打包：`tools/ayaneo/sign_lk.py --device talih` 复用设备 cert1/cert2 与 MTK 测试 key，按 0x100000 对齐输出 lk_a 镜像。

## 主要修改

- `project/tb8788p1_64_wifi.mk`、`target/tb8788p1_64_wifi/`：新增板级配置，启用 UFS、A/B、BCAB、AVB、无 modem 与开发认证开关。
- `dev/lcm/hx83102p_2082110afh036002_53c/`：新增面板驱动，包含 IT6112 初始化与 63 项面板 FIFO 初始化表、OCP2138 偏压、上电时序、链路检查与背光控制。
- `platform/mt6771/mt_disp_drv.c`、`platform/mt6771/mt_logo.c`、`dev/video/mtk_cfb.c`：LK 显示/logo 路径、videolfb 交接属性及显示未初始化时的保护。
- `platform/common/recovery.c`、`platform/common/avb/libavb_ab/avb_ab_flow.c`、`platform/common/bootctrl/bcab/bootctrl_api.c`、`app/mt_boot/sys_commands.c`、`platform/mt6771/boot_mode.c`：para BCB/BCAB、A/B、AVB 与重启 fastboot 支持。
- `platform/mt6771/platform.c`、`platform/mt6771/sec_policy.c`、`platform/mt6771/rules.mk`、`app/mt_boot/dl_commands.c`：新增 `SECCFG_READ_ONLY` 与 `SKIP_LK_IMAGE_AUTH` 开发开关，关闭镜像与 logo 认证及刷写权限校验；seccfg 仅读取不写回。
- `platform/mt6771/mt_kernel_power_off_charging.c`、`platform/mt6771/include/platform/memory_layout.h`、`platform/mt6771/timer.c`、`platform/common/log_store/log_store_lk.c`：跳过充电模式、logo 预留 6 MiB、启动时间戳占位与 log_store 空指针保护。
- `app/mt_boot/mt_boot.c`、`app/mt_boot/fastboot.c`、`app/mt_boot/dl_commands.c`：proinfo 序列号、ramoops/fstab 参数、expdb 日志落盘、fastboot 分区变量与 boot/boot_b 校验修正。
- `tools/ayaneo/sign_lk.py`、`tools/talih/`、`img_hdr_lk.cfg`：TALIH 签名参数、证书与 lk_main_dtb、按设备配置分区大小，修正镜像分区名。

## 构建

在已配置好 LK 工具链的构建环境中执行：

```sh
make tb8788p1_64_wifi -j$(nproc)
python3 tools/ayaneo/sign_lk.py --device talih \
    build-tb8788p1_64_wifi/lk.img lk_talih_pd1.img
```

`make` 会生成 `build-tb8788p1_64_wifi/lk.img`，其后的 MTK 内部签名步骤失败可忽略；使用上述脚本生成最终可刷写镜像。产物为 1 MiB，对应 `lk_a` 分区。
