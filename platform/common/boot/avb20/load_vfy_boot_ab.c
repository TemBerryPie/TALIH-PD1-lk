/* Copyright Statement:
 *
 * This software/firmware and related documentation ("MediaTek Software") are
 * protected under relevant copyright laws. The information contained herein
 * is confidential and proprietary to MediaTek Inc. and/or its licensors.
 * Without the prior written permission of MediaTek inc. and/or its licensors,
 * any reproduction, modification, use or disclosure of MediaTek Software,
 * and information contained herein, in whole or in part, shall be strictly prohibited.
 */
/* MediaTek Inc. (C) 2015. All rights reserved.
 *
 * BY OPENING THIS FILE, RECEIVER HEREBY UNEQUIVOCALLY ACKNOWLEDGES AND AGREES
 * THAT THE SOFTWARE/FIRMWARE AND ITS DOCUMENTATIONS ("MEDIATEK SOFTWARE")
 * RECEIVED FROM MEDIATEK AND/OR ITS REPRESENTATIVES ARE PROVIDED TO RECEIVER ON
 * AN "AS-IS" BASIS ONLY. MEDIATEK EXPRESSLY DISCLAIMS ANY AND ALL WARRANTIES,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE IMPLIED WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE OR NONINFRINGEMENT.
 * NEITHER DOES MEDIATEK PROVIDE ANY WARRANTY WHATSOEVER WITH RESPECT TO THE
 * SOFTWARE OF ANY THIRD PARTY WHICH MAY BE USED BY, INCORPORATED IN, OR
 * SUPPLIED WITH THE MEDIATEK SOFTWARE, AND RECEIVER AGREES TO LOOK ONLY TO SUCH
 * THIRD PARTY FOR ANY WARRANTY CLAIM RELATING THERETO. RECEIVER EXPRESSLY ACKNOWLEDGES
 * THAT IT IS RECEIVER'S SOLE RESPONSIBILITY TO OBTAIN FROM ANY THIRD PARTY ALL PROPER LICENSES
 * CONTAINED IN MEDIATEK SOFTWARE. MEDIATEK SHALL ALSO NOT BE RESPONSIBLE FOR ANY MEDIATEK
 * SOFTWARE RELEASES MADE TO RECEIVER'S SPECIFICATION OR TO CONFORM TO A PARTICULAR
 * STANDARD OR OPEN FORUM. RECEIVER'S SOLE AND EXCLUSIVE REMEDY AND MEDIATEK'S ENTIRE AND
 * CUMULATIVE LIABILITY WITH RESPECT TO THE MEDIATEK SOFTWARE RELEASED HEREUNDER WILL BE,
 * AT MEDIATEK'S OPTION, TO REVISE OR REPLACE THE MEDIATEK SOFTWARE AT ISSUE,
 * OR REFUND ANY SOFTWARE LICENSE FEES OR SERVICE CHARGE PAID BY RECEIVER TO
 * MEDIATEK FOR SUCH MEDIATEK SOFTWARE AT ISSUE.
 */
#include <pal_typedefs.h>
#include <pal_log.h>
#include <platform/verified_boot.h>
#include <platform/boot_mode.h>
#include <platform/mtk_wdt.h>

#include <bootimg.h>
#include <load_vfy_boot.h>
#include <verified_boot_error.h>
#include <verified_boot_common.h>
#include <avb_slot_verify.h>
#include <avb_ops.h>
#include <avb_ab_flow.h>
#include <avb_ab_ops.h>
#include <string.h>
#include <vboot_state.h>
#include <avb_cmdline.h>
#include <libfdt.h>
#include <target.h>
#include <avb_user_verification.h>
#include <bootctrl.h>
#include <bootargs.h>
#include <preload_partition.h>
#include <mt_boot.h>
#include <boot_info.h>
#include <avb_persist.h>
#include <dm_verity_status.h>
#include <avb_RoT.h>
#ifdef VENDOR_BOOT_SUPPORT
#include <bootimg_v3.h>
#endif

#define KB (1024)
#define MB (1024 * KB)
#define AVB_HEAP_SZ (100 * MB)
#define TMPBUF_SIZE (200)

#define CMDLINE_ROOT_RAM           "root=/dev/ram"
#define CMDLINE_ROOT_SYSTEM_COMMON "skip_initramfs ro rootwait init=/init"

extern BOOT_ARGUMENT *g_boot_arg;
extern AvbABOps ab_ops;

unsigned long get_timer(unsigned long base);

void *avb_heap;
uint32_t avb_heap_sz;

#ifdef VENDOR_BOOT_SUPPORT
/* With boot header version 3/4 the vendor ramdisk, the device tree and the vendor command line
 * live in vendor_boot, which vbmeta verifies along with boot. */
static const char *boot_partitions[] = {"boot", "vendor_boot", NULL};
#else
static const char *boot_partitions[] = {"boot", NULL};
#endif
static const char *recovery_partitions[] = {"recovery", NULL};

static uint32_t boot_partitions_sz = sizeof(boot_partitions) / sizeof(char *) - 1;
static uint32_t recovery_partitions_sz = sizeof(recovery_partitions) / sizeof(char *) - 1;

/* please keep avb_cmdline_attrs and avb_dt_attrs sync since we
 * use them for cmdline attrs to dt attrs conversion */
static const char *avb_cmdline_attrs[] = {
	"androidboot.vbmeta.hash_alg",
	"androidboot.vbmeta.size",
	"androidboot.vbmeta.digest",
	NULL
};

static const char *avb_dt_attrs[] = {
	"vbmeta.hash_alg",
	"vbmeta.size",
	"vbmeta.digest",
	NULL
};

uint32_t __attribute__((weak)) collect_rot_info(AvbSlotVerifyData *slot_data)
{
	return 0;
}

static uint32_t preload_partitions(uint32_t bootimg_type)
{
	uint32_t ret = 0;
	uint32_t i;
	/* please add load address to load_addrs[] for new partition */
	uint32_t load_addrs[] = {0};
	uint32_t load_addrs_sz = sizeof(load_addrs) / sizeof(uint32_t);

	if (bootimg_type == BOOTIMG_TYPE_BOOT && load_addrs_sz != boot_partitions_sz)
		return 0x1;
	else if (bootimg_type == BOOTIMG_TYPE_RECOVERY && load_addrs_sz != recovery_partitions_sz)
		return 0x2;

	load_addrs[0] = (uint32_t)target_get_scratch_address();

	i = 0;

	switch (bootimg_type) {
	case BOOTIMG_TYPE_BOOT:
	case BOOTIMG_TYPE_RECOVERY:
		while (boot_partitions[i] != NULL) {
			pal_log_err("preloading %s\n", boot_partitions[i]);
			ret = preload_partition(boot_partitions[i], load_addrs[i]);
			if (ret)
				return ret;
			i++;
		}
		break;
	default:
		break;
	}

	return ret;
}

static uint32_t record_avb_version(AvbSlotVerifyData *slot_data)
{
	uint32_t ret = 0;

#ifdef MTK_SECURITY_ANTI_ROLLBACK
	uint32_t i = 0;
	uint64_t min_ver = 0;

	if (slot_data == NULL) {
		ret = AVB_IO_RESULT_ERROR_IO;
		goto end;
	}

	min_ver = slot_data->rollback_indexes[0];
	if (min_ver == AVB_VER_INITIAL_VALUE) {
		ret = AVB_IO_RESULT_ERROR_OOM;
		goto end;
	}

	/* We do not take recovery image version into consideration here
	 * since there is no recovery image when AB system is turned on.
	 */
	for (i = 0; i < AVB_MAX_NUMBER_OF_ROLLBACK_INDEX_LOCATIONS; i++) {
		pal_log_info("ver(%d) = %llu\n", i, slot_data->rollback_indexes[i]);
		if (slot_data->rollback_indexes[i] != AVB_VER_INITIAL_VALUE)
			if (slot_data->rollback_indexes[i] < min_ver)
				min_ver = slot_data->rollback_indexes[i];
	}

	pal_log_err("[avb] min_ver = %llu\n", min_ver);

	/* update AVB otp field*/
	ret = set_avb_otp_ver(AVB_GROUP, (uint32_t)min_ver);

end:
#endif
	return ret;
}

static uint32_t boot_authentication(uint32_t bootimg_type)
{
#ifdef MTK_SECURITY_SW_SUPPORT
	uint32_t policy_entry_idx = 0;
	uint32_t img_auth_required = 0;

	if (bootimg_type == BOOTIMG_TYPE_BOOT || bootimg_type == BOOTIMG_TYPE_RECOVERY)
		policy_entry_idx = get_policy_entry_idx(boot_partitions[0]);
	else {
		pal_log_err("[avb] invalid boot image type\n");
		return 1;
	}

	img_auth_required = get_vfy_policy(policy_entry_idx);
	pal_log_err("[avb] img_auth_required = %d\n", img_auth_required);

	return img_auth_required;
#else
	pal_log_err("[avb] img_auth_required = 0\n");
	return 0;
#endif
}

static uint32_t avb_cmdline_postprocessing(char *cmdline, void *fdt)
{
	uint32_t ret = 0;
	uint32_t i = 0;
	int nodeoffset;
	int fdt_ret = 0;
	char fdt_value[MAX_VALUE_SZ + 1] = {0};

	/* extract avb parameters from cmdline */
	for (i = 0; ; i++) {
		if (avb_cmdline_attrs[i] == NULL)
			break;
		ret = avb_extract_from_cmdline(cmdline,
					       strlen(cmdline),
					       avb_cmdline_attrs[i]);
		if (ret) {
			pal_log_err("[avb] extract %s fails\n", avb_cmdline_attrs[i]);
			return -1;
		}
	}

	/* create /firmware/android if it does not exist  */
	nodeoffset = fdt_path_offset(fdt, "/firmware/android");
	if (nodeoffset < 0) {
		nodeoffset = fdt_path_offset(fdt, "/firmware");
		if (nodeoffset < 0) {
			/* Add subnode "firmware" in root */
			nodeoffset = fdt_add_subnode(fdt, 0, "firmware");
			if (nodeoffset < 0) {
				pal_log_err("Warning: can't add firmware node in device tree\n");
				return -1;
			}
		}

		/* Add subnode "android" in "/firmware" */
		nodeoffset = fdt_add_subnode(fdt, nodeoffset, "android");
		if (nodeoffset < 0) {
			pal_log_err("Warning: can't add firmware/android node in device tree\n");
			return -1;
		}
	}

	/* set cmdline attributes to device tree */
	for (i = 0; ; i++) {
		if (avb_dt_attrs[i] == NULL)
			break;
		ret = avb_get_cmdline(avb_cmdline_attrs[i], fdt_value, MAX_VALUE_SZ);
		if (ret == STATUS_OK) {
			fdt_ret = fdt_setprop_string(fdt, nodeoffset, avb_dt_attrs[i], fdt_value);
			if (fdt_ret) {
				pal_log_err("Error: can't set property in device tree\n");
				return -1;
			}
		}

		/* we allow the case that entry is not found */
		if (ret == ERR_AVB_CMDLINE_ENTRY_NOT_FOUND)
			ret = STATUS_OK;
	}

	return ret;
}

static uint32_t boot_post_processing(AvbOps *ops, uint32_t bootimg_type,
				     AvbSlotVerifyData *slot_data)
{
	uint32_t ret = 0;
	uint32_t i = 0;
	bool out_verification_enabled = true;

#ifndef PRELOAD_PARTITION_SUPPORT
	uint32_t boot_load_addr = 0;
#endif
	char *part_name = get_bootimg_partition_name(bootimg_type);
	char vboot_cmdline_ab[TMPBUF_SIZE] = {0};

	if (part_name == NULL)
		return AVB_IO_RESULT_ERROR_IO;

	if (slot_data == NULL)
		return AVB_IO_RESULT_ERROR_IO;

	ret = collect_rot_info(slot_data);
	if (ret)
		return AVB_IO_RESULT_ERROR_IO;

#ifndef PRELOAD_PARTITION_SUPPORT
	boot_load_addr = (uint32_t)target_get_scratch_address();

	/* relocate boot image from slot data to its target buffer */
	for (i = 0; i < slot_data->num_loaded_partitions; i++) {
		if (!strcmp(part_name,
			    slot_data->loaded_partitions[i].partition_name)) {
			if (slot_data->loaded_partitions[i].data != (uint8_t *)boot_load_addr)
				memcpy((void *)boot_load_addr,
				       slot_data->loaded_partitions[i].data,
				       slot_data->loaded_partitions[i].data_size);
			break;
		}
	}
#ifdef VENDOR_BOOT_SUPPORT
	/* vendor_boot after it in the scratch area, 1 MB aligned */
	if (i < slot_data->num_loaded_partitions) {
		uint32_t boot_size = slot_data->loaded_partitions[i].data_size;
		uint32_t vb_addr = boot_load_addr + ((boot_size + 0xfffff) & ~0xfffffu);
		uint32_t k;

		for (k = 0; k < slot_data->num_loaded_partitions; k++) {
			AvbPartitionData *p = &slot_data->loaded_partitions[k];

			if (strcmp(p->partition_name, "vendor_boot"))
				continue;
			if (vb_addr - boot_load_addr + p->data_size > SCRATCH_SIZE) {
				pal_log_err("[avb] vendor_boot (0x%x) does not fit the scratch area\n",
					    (uint32_t)p->data_size);
				return AVB_IO_RESULT_ERROR_OOM;
			}
			memcpy((void *)vb_addr, p->data, p->data_size);
			vendor_boot_set_image((void *)vb_addr, p->data_size);
			break;
		}
	}
#endif
#endif
	if (i == slot_data->num_loaded_partitions)
		return AVB_SLOT_VERIFY_RESULT_ERROR_INVALID_ARGUMENT;
	if (load_bootinfo_bootimg((void *)boot_load_addr) || prepare_kernel_dtb()) {
		pal_log_err("[avb] boot image or DTB preparation failed\n");
		return AVB_IO_RESULT_ERROR_IO;
	}
	/* process kernel cmdline */
#ifdef SYSTEM_AS_ROOT
	if (bootimg_type == BOOTIMG_TYPE_BOOT) {
		cmdline_append(CMDLINE_ROOT_SYSTEM_COMMON);
		/* root file system is already in avb slot data when
		 * BOARD_BUILD_SYSTEM_ROOT_IMAGE is true, so we don't
		 * have to handle it again here.
		 */
	} else
#endif
		cmdline_append(CMDLINE_ROOT_RAM);

	if(!avb_user_verification_get(ops, get_suffix(), &out_verification_enabled)) {
		pal_log_err("[avb] Fail to get verification state\n");
		out_verification_enabled = true;
	}

	if (out_verification_enabled) {
		ret = avb_cmdline_postprocessing(slot_data->cmdline, get_kernel_fdt());
		if (ret)
			goto end;
	}

	pal_log_err("[avb] cmdline = %s\n", slot_data->cmdline);
	cmdline_append(slot_data->cmdline);

	ret = write_persist_value(ops, PERSIST_PART_NAME);
	if (ret)
		goto end;

	snprintf(vboot_cmdline_ab, TMPBUF_SIZE,
		 "androidboot.slot_suffix=%s androidboot.slot=%s",
		 get_suffix(), get_suffix() + 1);
	cmdline_append(vboot_cmdline_ab);
	set_bootimg_loaded(boot_load_addr);
end:
	return ret;
}

static uint32_t handle_vboot_state(uint32_t bootimg_type)
{
	uint32_t ret = STATUS_OK;
	int32_t vboot_state_ret = 0;

	/* device should not boot if any error occurs
	 * in this function
	 */

	/* be careful that error code should not be overriden by
	 * return value of the following error handling functions.
	 */
	vboot_state_ret = print_boot_state();
	if (vboot_state_ret)
		return ERR_VB_STATE_PRINT_FAIL;

	if (bootimg_type == BOOTIMG_TYPE_BOOT ||
	    bootimg_type == BOOTIMG_TYPE_RECOVERY)
		vboot_state_ret = show_warning(boot_partitions[0]);
	else
		return ERR_VB_STATE_SHOW_WARNING_FAIL;

	if (vboot_state_ret)
		return ERR_VB_STATE_SHOW_WARNING_FAIL;

	vboot_state_ret = set_boot_state_to_cmdline();
	if (vboot_state_ret)
		return ERR_VB_STATE_SET_CMDLINE_FAIL;

	return ret;
}

static int load_boot_with_ops(uint32_t bootimg_type, AvbABOps *source)
{
	const bool trial = source != &ab_ops;
	int ret = STATUS_OK;
	uint32_t img_vfy_time = 0;
	AvbSlotVerifyResult avb_ret = AVB_SLOT_VERIFY_RESULT_OK;
	AvbSlotVerifyData *slot_data = NULL;
	AvbSlotVerifyFlags avb_flag = AVB_SLOT_VERIFY_FLAGS_NONE;
	uint32_t lock_state = LKS_DEFAULT;
	uint32_t dm_status = 0;
	AvbHashtreeErrorMode hashtree_error_mode = AVB_HASHTREE_ERROR_MODE_RESTART_AND_INVALIDATE;

	img_vfy_time = get_timer(0);

	g_boot_state = BOOT_STATE_RED;

	/* heap initialization for avb */
	avb_heap_sz = AVB_HEAP_SZ;
	pal_log_debug("[avb] avb heap alloc size 0x%x\n", avb_heap_sz);
	avb_heap = (void *)(uint32_t)mblock_reserve_ext(&g_boot_arg->mblock_info,
			avb_heap_sz,
			4 * KB,
			0xc0000000,
			0,
			"avb");
	if (avb_heap == 0) {
		pal_log_err("[avb] avb heap alloc fails\n");
		avb_heap_sz = 0;
		return -1;
	} else
		pal_log_debug("[avb] avb heap alloc 0x%x\n", (uint32_t)avb_heap);

#ifdef MTK_SEC_FASTBOOT_UNLOCK_SUPPORT
#if defined(MTK_DM_VERITY_OFF) || defined(MTK_BUILD_DEFAULT_UNLOCK) || !defined(MTK_SECURITY_SW_SUPPORT)
	/* This feature is for test purpose only.
	 * we unlock device without wiping userdata, which should not
	 * happen for MP product. We do this because after userdata
	 * has been wiped, Android will fail to mount userdata and reboot
	 * to recovery to format userdata, and then reboot. If we always
	 * wipe userdata in boot process, Android will never get a properly
	 * formatted userdata.
	 */
#ifdef MTK_SECURITY_SW_SUPPORT
	/* unlock device */
	if (sec_set_device_lock(0) != 0) {
		ret = ERR_AVB_UNLOCK_DEVICE_FAILED;
		goto end;
	}
#endif

	/* disable verification */
	if (avb_user_verification_set(ab_ops.ops, get_suffix(), 0) != true) {
		ret = ERR_AVB_SET_VERIFICATION_FAILED;
		goto end;
	}
#endif
#endif

	if (boot_authentication(bootimg_type) == 0)
		avb_flag = AVB_SLOT_VERIFY_FLAGS_ALLOW_VERIFICATION_ERROR;

#ifdef PRELOAD_PARTITION_SUPPORT
	if (preload_partitions(bootimg_type)) {
		avb_ret = AVB_SLOT_VERIFY_RESULT_ERROR_IO;
		goto end;
	}
#endif

	get_dm_verity_status(&dm_status);
	if (dm_status)
		avb_flag |= AVB_SLOT_VERIFY_FLAGS_RESTART_CAUSED_BY_HASHTREE_CORRUPTION;

	get_hash_tree_error_mode((uint32_t *)&hashtree_error_mode);

	ret = init_persist_value(ab_ops.ops, PERSIST_PART_NAME, PERSIST_VALUE_OFFSET);
	if (ret) {
		pal_log_err("init_persist_value ret = 0x%x\n", ret);
		goto end;
	}

	switch (bootimg_type) {
	case BOOTIMG_TYPE_BOOT:
	case BOOTIMG_TYPE_RECOVERY:
		// Both preloader and avb_ab_flow function decrease tries_remaining variable
		// when successfully_boot is equal to 0, so it needs to increase tries_remaining
		// here.

		// Increase tries_remaining only in following three conditions
		// 1. tries_remaining < AVB_AB_MAX_TRIES_REMAINING
		// 2. tries_remaining > 0
		// 3. successful_boot is equal to 0
		if (!trial)
			increase_tries_remaining();
		avb_ret = avb_ab_flow(source,
				  boot_partitions,
				  avb_flag,
				  hashtree_error_mode,
				  &slot_data);

		/* 不把 I/O 或元数据错误当作成功，试启动也不能回落到存储镜像。 */
		if (trial && !((int)avb_ret == AVB_AB_FLOW_RESULT_OK ||
		               (int)avb_ret == AVB_AB_FLOW_RESULT_OK_WITH_VERIFICATION_ERROR)) {
			ret = -1;
			goto end;
		}

		if (avb_flag & AVB_SLOT_VERIFY_FLAGS_ALLOW_VERIFICATION_ERROR)
			avb_ret = AVB_SLOT_VERIFY_RESULT_OK;

		if (avb_ret != AVB_SLOT_VERIFY_RESULT_OK)
			goto end;

		break;
	default:
		avb_ret = AVB_SLOT_VERIFY_RESULT_ERROR_INVALID_ARGUMENT;
		goto end;
	}

	if (avb_ret == AVB_SLOT_VERIFY_RESULT_OK) {
		if (trial && (!slot_data || slot_data->num_loaded_partitions != 1 ||
		    !slot_data->loaded_partitions[0].preloaded ||
		    slot_data->loaded_partitions[0].data != source->ops->user_data)) {
			pal_log_err("[RAMBOOT] missing preloaded boot image\n");
			ret = -1;
			goto end;
		}
		ret = boot_post_processing(source->ops, bootimg_type, slot_data);
		if (ret)
			goto end;

		g_boot_state = BOOT_STATE_GREEN;

#ifdef MTK_SECURITY_YELLOW_STATE_SUPPORT
		if (vb_custom_key_exist())
			g_boot_state = BOOT_STATE_YELLOW;
#endif
		if (boot_authentication(bootimg_type) != 0 &&
			g_boot_state == BOOT_STATE_GREEN) {
			ret = record_avb_version(slot_data);
			if (ret != AVB_IO_RESULT_OK) {
				pal_log_err("update avb otp version fail.\n");
				ret = AVB_IO_RESULT_OK;
			}
		}
	}

end:
	pal_log_err("[avb] boot/recovery vfy time = %d ms\n",
		    (unsigned int)get_timer(img_vfy_time));

	if (slot_data != NULL)
		hashtree_error_mode = slot_data->resolved_hashtree_error_mode;

	/* After this function call, memory is returned to lk.
	 * Please avoid using avb_heap after this function call
	 */
	mblock_create(&g_boot_arg->mblock_info,
		      &g_boot_arg->orig_dram_info,
		      (uint64_t)(uint32_t)avb_heap & 0xffffffff,
		      (uint64_t)avb_heap_sz & 0xffffffff);

	pal_log_err("[avb] avb_ret = %d\n", avb_ret);
	pal_log_err("[avb] ret = %d\n", ret);
#ifdef TALIH_PD1
	/* 后续锁状态查询会改写 ret，先保留加载或 DTB 准备失败的原因。 */
	if (ret || avb_ret != AVB_SLOT_VERIFY_RESULT_OK || !g_boot_info.img_loaded)
		return ret ? ret : -1;
#endif

	/* if device state is "unlocked," override
	 * boot state with "ORANGE."
	 */
#ifdef MTK_SECURITY_SW_SUPPORT
	ret = get_lock_state(&lock_state);
#endif
	/*
	 * AYANEO Pocket Air Mini: unlocked / custom firmware. Always boot in the
	 * orange (unlocked) state so the kernel cmdline gets
	 * androidboot.verifiedbootstate=orange, matching the device's stock
	 * unlocked bootloader. Green/locked makes the kernel reject the modified
	 * images and silently reboot.
	 */
#if !defined(KEEP_STOCK_BOOT_STATE)
	g_boot_state = BOOT_STATE_ORANGE;
#else
	/* the stock rule: an unlocked device boots orange, a locked one keeps the verified state */
	if (ret == 0 && lock_state == LKS_UNLOCK)
		g_boot_state = BOOT_STATE_ORANGE;
#endif

	dm_verity_handler((uint32_t)hashtree_error_mode);

	ret = (int)handle_vboot_state(bootimg_type);
	if (ret != STATUS_OK)
		mtk_arch_reset(1);

	if (avb_ret != AVB_SLOT_VERIFY_RESULT_OK)
		ret = ERR_AVB_VERIFICAITON_FAILED;

	return ret;
}

int load_vfy_boot(uint32_t bootimg_type, uint32_t addr)
{
	return load_boot_with_ops(bootimg_type, &ab_ops);
}

#ifdef TALIH_PD1
#include "talih_boot_image.h"

/* 只在本次调用中向 libavb 提供已下载的 boot，其他分区沿用板级实现。 */
static AvbIOResult ram_boot_partition(AvbOps *ops, const char *name, size_t requested,
				      uint8_t **out, size_t *actual)
{
	const char *suffix = get_suffix();
	*out = NULL;
	*actual = 0;
	if (strncmp(name, "boot_", 5))
		return AVB_IO_RESULT_OK;
	if (!suffix || strcmp(name + 4, suffix) || requested != TALIH_BOOT_CAPACITY)
		return AVB_IO_RESULT_ERROR_IO;
	*out = ops->user_data;
	*actual = requested;
	pal_log_err("[RAMBOOT] source=USB partition=%s bytes=%u\n", name, (unsigned)requested);
	return AVB_IO_RESULT_OK;
}

int load_vfy_boot_ram(void *data, uint32_t size)
{
	AvbABOps flow = ab_ops;
	AvbOps ops = *ab_ops.ops;
	if (data != (void *)target_get_scratch_address() || !size ||
	    size > TALIH_BOOT_CAPACITY || TALIH_BOOT_CAPACITY > SCRATCH_SIZE)
		return -1;
	/* 紧凑镜像的尾部补零，不能把上次 download 的内容传给加载器。 */
	memset((uint8_t *)data + size, 0, TALIH_BOOT_CAPACITY - size);
	flow.ops = &ops;
	ops.ab_ops = &flow;
	ops.user_data = data;
	ops.get_preloaded_partition = ram_boot_partition;
	return load_boot_with_ops(BOOTIMG_TYPE_BOOT, &flow);
}
#endif

