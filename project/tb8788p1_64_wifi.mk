#
# TALIH-PD1 (XPad 2023): MT8788 on the mt6771 platform, UFS, A/B, no modem.
#
LOCAL_DIR := $(GET_LOCAL_DIR)
TARGET := tb8788p1_64_wifi
# Board marker used by shared code for TALIH-PD1 specific handling (para A/B record,
# ramoops address, no fstab suffix, ...).
DEFINES += TALIH_PD1
TALIH_RELEASE := M5.0-rc1
MODULES += app/mt_boot \
           dev/lcm \
           lib/lp_lite
# M3: liblp dynamic partition + fetch support in LK fastboot (app/mt_boot).
TALIH_LP_SUPPORT := yes
MTK_UFS_SUPPORT = yes
MTK_UFS_OTP = yes
MTK_EMMC_SUPPORT = yes
MTK_EMMC_SUPPORT_OTP = yes
MTK_KERNEL_POWER_OFF_CHARGING = yes
MTK_SMI_SUPPORT = yes
DEFINES += MTK_NEW_COMBO_EMMC_SUPPORT
DEFINES += MTK_GPT_SCHEME_SUPPORT
MTK_CHARGER_NEW_ARCH := yes
MTK_PUMP_EXPRESS_PLUS_SUPPORT := yes
MTK_CHARGER_INTERFACE := yes
MTK_MT6370_PMU_CHARGER_SUPPORT := yes
MTK_MT6370_PMU_BLED_SUPPORT := yes
DEFINES += MTK_MT6370_PMU
MTK_LCM_PHYSICAL_ROTATION = 0
CUSTOM_LK_LCM="hx83102p_2082110afh036002_53c"
MTK_SECURITY_SW_SUPPORT = yes
MTK_VERIFIED_BOOT_SUPPORT = no
MTK_SEC_FASTBOOT_UNLOCK_SUPPORT = yes
# Development/testing build: never authenticate images loaded by the LK, never
# rewrite seccfg (read-only lock state from seccfg_ro.c), always allow download.
SECCFG_READ_ONLY := yes
SKIP_LK_IMAGE_AUTH := yes
SPM_FW_USE_PARTITION = yes
# Boot logo uses the runtime panel resolution; BOOT_LOGO only selects the
# charging-animation coordinates.
BOOT_LOGO := hd720
DEBUG := 2
DEFINES += WITH_DEBUG_UART=1
# Without this, include/debug.h compiles every dprintf() away.
DEFINES += LK_LOG_INFO
CUSTOM_LK_USB_UNIQUE_SERIAL=no
# Serial number from the proinfo partition ("barcode"), falling back to the
# default when proinfo has no printable ID at its start.
DEFINES += SERIAL_NUM_FROM_BARCODE
MTK_TINYSYS_SCP_SUPPORT = yes
MTK_TINYSYS_SSPM_SUPPORT = yes
MTK_VPU_SUPPORT = yes
MTK_AB_OTA_UPDATER = yes
# The para partition holds the Android 12 bootloader_control ("BCAB") A/B record.
MTK_BOOTCTRL_VERSION := bcab
# WiFi tablet: no modem to load.
LK_LD_MD_SUPPORT = no
MTK_GOOGLE_TRUSTY_SUPPORT=no
MTK_DM_VERITY_OFF = no
MTK_DYNAMIC_CCB_BUFFER_GEAR_ID =
MTK_AVB20_SUPPORT := yes
DEVELOP_STAGE = SB
# M2: the display path (panel + IT6112 bridge + OCP2138 bias) is enabled.
# MACH_FPGA_NO_DISPLAY was used during the headless M1 bring-up stage.
