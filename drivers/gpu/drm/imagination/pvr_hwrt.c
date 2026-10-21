// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright (c) 2023 Imagination Technologies Ltd. */

#include "pvr_free_list.h"
#include "pvr_hwrt.h"
#include "pvr_gem.h"
#include "pvr_rogue_cr_defs_client.h"
#include "pvr_rogue_fwif.h"
#include "pvr_vm.h"

#include <drm/drm_gem.h>
#include <drm/drm_print.h>
#include <linux/bitops.h>
#include <linux/math.h>
#include <linux/moduleparam.h>
#include <linux/slab.h>
#include <linux/xarray.h>
#include <uapi/drm/pvr_drm.h>

static_assert(ROGUE_FWIF_NUM_RTDATAS == 2);
static_assert(ROGUE_FWIF_NUM_GEOMDATAS == 1);
static_assert(ROGUE_FWIF_NUM_RTDATA_FREELISTS == 2);

/*
 * struct pvr_rt_mtile_info - Render target macrotile information
 */
struct pvr_rt_mtile_info {
	u32 mtile_x[3];
	u32 mtile_y[3];
	u32 tile_max_x;
	u32 tile_max_y;
	u32 tile_size_x;
	u32 tile_size_y;
	u32 num_tiles_x;
	u32 num_tiles_y;
};

/* Size of Shadow Render Target Cache entry */
#define SRTC_ENTRY_SIZE sizeof(u32)
/* Size of Renders Accumulation Array entry */
#define RAA_ENTRY_SIZE sizeof(u32)

static int
hwrt_init_kernel_structure(struct pvr_file *pvr_file,
			   struct drm_pvr_ioctl_create_hwrt_dataset_args *args,
			   struct pvr_hwrt_dataset *hwrt)
{
	struct pvr_device *pvr_dev = pvr_file->pvr_dev;
	int err;

	hwrt->pvr_dev = pvr_dev;
	hwrt->max_rts = args->layers;

	/* Get pointers to the free lists */
	for (int i = 0; i < ARRAY_SIZE(hwrt->free_lists); i++) {
		hwrt->free_lists[i] = pvr_free_list_lookup(pvr_file,  args->free_list_handles[i]);
		if (!hwrt->free_lists[i]) {
			err = -EINVAL;
			goto err_put_free_lists;
		}
	}

	if (hwrt->free_lists[ROGUE_FW_LOCAL_FREELIST]->current_pages <
	    pvr_get_free_list_min_pages(pvr_dev)) {
		err = -EINVAL;
		goto err_put_free_lists;
	}

	return 0;

err_put_free_lists:
	for (int i = 0; i < ARRAY_SIZE(hwrt->free_lists); i++) {
		pvr_free_list_put(hwrt->free_lists[i]);
		hwrt->free_lists[i] = NULL;
	}

	return err;
}

static void
hwrt_fini_kernel_structure(struct pvr_hwrt_dataset *hwrt)
{
	for (int i = 0; i < ARRAY_SIZE(hwrt->free_lists); i++) {
		pvr_free_list_put(hwrt->free_lists[i]);
		hwrt->free_lists[i] = NULL;
	}
}

static void
hwrt_fini_common_fw_structure(struct pvr_hwrt_dataset *hwrt)
{
	pvr_fw_object_destroy(hwrt->common_fw_obj);
}

static int
get_cr_isp_mtile_size_val(struct pvr_device *pvr_dev, u32 samples,
			  struct pvr_rt_mtile_info *info, u32 *value_out)
{
	u32 x = info->mtile_x[0];
	u32 y = info->mtile_y[0];
	u32 samples_per_pixel;
	int err;

	err = PVR_FEATURE_VALUE(pvr_dev, isp_samples_per_pixel, &samples_per_pixel);
	if (err)
		return err;

	if (samples_per_pixel == 1) {
		if (samples >= 4)
			x <<= 1;
		if (samples >= 2)
			y <<= 1;
	} else if (samples_per_pixel == 2) {
		if (samples >= 8)
			x <<= 1;
		if (samples >= 4)
			y <<= 1;
	} else if (samples_per_pixel == 4) {
		if (samples >= 8)
			y <<= 1;
	} else {
		WARN(true, "Unsupported ISP samples per pixel value");
		return -EINVAL;
	}

	*value_out = ((x << ROGUE_CR_ISP_MTILE_SIZE_X_SHIFT) & ~ROGUE_CR_ISP_MTILE_SIZE_X_CLRMSK) |
		     ((y << ROGUE_CR_ISP_MTILE_SIZE_Y_SHIFT) & ~ROGUE_CR_ISP_MTILE_SIZE_Y_CLRMSK);

	return 0;
}

static int
get_cr_multisamplectl_val(u32 samples, bool y_flip, u64 *value_out)
{
	static const struct {
		u8 x[8];
		u8 y[8];
	} sample_positions[4] = {
		/* 1 sample */
		{
			.x = { 8 },
			.y = { 8 },
		},
		/* 2 samples */
		{
			.x = { 12, 4 },
			.y = { 12, 4 },
		},
		/* 4 samples */
		{
			.x = { 6, 14, 2, 10 },
			.y = { 2, 6, 10, 14 },
		},
		/* 8 samples */
		{
			.x = { 9, 7, 13, 5, 3, 1, 11, 15 },
			.y = { 5, 11, 9, 3, 13, 7, 15, 1 },
		},
	};
	const int idx = fls(samples) - 1;
	u64 value = 0;

	if (idx < 0 || idx > 3)
		return -EINVAL;

	for (u32 i = 0; i < 8; i++) {
		value |= ((u64)sample_positions[idx].x[i]) << (i * 8);
		if (y_flip)
			value |= (((u64)(16 - sample_positions[idx].y[i]) & 0xf)) << (i * 8 + 4);
		else
			value |= ((u64)sample_positions[idx].y[i]) << (i * 8 + 4);
	}

	*value_out = value;

	return 0;
}

static int
get_cr_te_aa_val(struct pvr_device *pvr_dev, u32 samples, u32 *value_out)
{
	u32 samples_per_pixel;
	u32 value = 0;
	int err = 0;

	err = PVR_FEATURE_VALUE(pvr_dev, isp_samples_per_pixel, &samples_per_pixel);
	if (err)
		return err;

	switch (samples_per_pixel) {
	case 1:
		if (samples >= 2)
			value |= ROGUE_CR_TE_AA_Y_EN;
		if (samples >= 4)
			value |= ROGUE_CR_TE_AA_X_EN;
		break;
	case 2:
		if (samples >= 2)
			value |= ROGUE_CR_TE_AA_X2_EN;
		if (samples >= 4)
			value |= ROGUE_CR_TE_AA_Y_EN;
		if (samples >= 8)
			value |= ROGUE_CR_TE_AA_X_EN;
		break;
	case 4:
		if (samples >= 2)
			value |= ROGUE_CR_TE_AA_X2_EN;
		if (samples >= 4)
			value |= ROGUE_CR_TE_AA_Y2_EN;
		if (samples >= 8)
			value |= ROGUE_CR_TE_AA_Y_EN;
		break;
	default:
		WARN(true, "Unsupported ISP samples per pixel value");
		return -EINVAL;
	}

	*value_out = value;

	return 0;
}

/*
 * JT215M bring-up (parameter format v1 experiments): scale HWRT values at run time via
 * /sys/module/powervr/parameters/jt215m_*. All 1 = unchanged.
 */
static unsigned int jt215m_isp_mtile_mul = 1, jt215m_te_screen_mul = 1;
static unsigned int jt215m_te_mtile_mul = 1, jt215m_rgn_size_mul = 1;
module_param(jt215m_isp_mtile_mul, uint, 0644);
module_param(jt215m_te_screen_mul, uint, 0644);
module_param(jt215m_te_mtile_mul, uint, 0644);
module_param(jt215m_rgn_size_mul, uint, 0644);

/*
 * JT215M bring-up: extra per-RT data flags (HWRTDATA_*) for new datasets, e.g. 0x10 =
 * HWRTDATA_DISABLE_TILE_REORDERING. 0 = unchanged.
 */
static unsigned int jt215m_rtd_flags;
module_param(jt215m_rtd_flags, uint, 0644);

/* JT215M bring-up: override and dump the HWRT common structure at run time. */
static char *jt215m_hwrt_poke;
static unsigned int jt215m_hwrt_dump;
module_param(jt215m_hwrt_poke, charp, 0644);
module_param(jt215m_hwrt_dump, uint, 0644);

static void
jt215m_hwrt_debug(struct pvr_device *pvr_dev, struct pvr_hwrt_dataset *hwrt)
{
	/* Optional common-struct overrides: "OFF=VAL[/MASK]" items, ',' separated. */
	if (jt215m_hwrt_poke && jt215m_hwrt_poke[0]) {
		char *buf = kstrdup(jt215m_hwrt_poke, GFP_KERNEL);
		char *item, *rest;

		if (!buf) {
			drm_err(from_pvr_device(pvr_dev), "jt215m-hwrt: out of memory\n");
			return;
		}
		rest = buf;
		while ((item = strsep(&rest, ",")) != NULL) {
			char *tok = item;
			char *mask_str = strsep(&tok, "/");
			char *off_str = strsep(&mask_str, "=");
			u32 off, val, mask = U32_MAX;
			u32 *word;

			if (!off_str || !mask_str)
				continue; /* no '=': placeholder like "none" */

			if (kstrtou32(off_str, 0, &off) ||
			    kstrtou32(mask_str, 0, &val) ||
			    (tok && kstrtou32(tok, 0, &mask)) ||
			    off % 4 || (u64)off + 4 > sizeof(hwrt->common)) {
				drm_warn(from_pvr_device(pvr_dev),
					 "jt215m-hwrt: bad poke item '%s', skipped\n",
					 item);
				continue;
			}

			word = (u32 *)((u8 *)&hwrt->common + off);
			*word = (*word & ~mask) | (val & mask);
		}
		kfree(buf);
	}

	if (jt215m_hwrt_dump > 0) {
		jt215m_hwrt_dump--;
		print_hex_dump(KERN_INFO, "jt215m-hwrt ", DUMP_PREFIX_OFFSET, 16, 4,
			       &hwrt->common, sizeof(hwrt->common), false);
		print_hex_dump(KERN_INFO, "jt215m-hwrtd0 ", DUMP_PREFIX_OFFSET, 16, 4,
			       &hwrt->data[0].data, sizeof(hwrt->data[0].data), false);
	}
}

/*
 * JT215M bring-up (parameter format v1 experiments): dump the region
 * headers (and the start of the TPC buffer) of a HWRT dataset when it is
 * torn down. Runs 10/11 showed the vk-tri flow neither calls the
 * destroy ioctl nor VM_UNMAP for the RT buffers, so the dump is hooked
 * into file teardown, where the VM contexts are still alive. Debug only.
 */
static unsigned int jt215m_rgn_dump;
module_param(jt215m_rgn_dump, uint, 0644);
/* Bytes of the region header array printed in hex (default 640 = the first 128 headers). */
static unsigned int jt215m_rgn_dump_bytes = 640;
module_param(jt215m_rgn_dump_bytes, uint, 0644);

static u8 *
jt215m_vmap_dev_addr(struct pvr_file *pvr_file,
		     struct pvr_vm_context *vm_ctx,
		     struct pvr_hwrt_dataset *hwrt,
		     u64 dev_addr, unsigned int rtd, const char *what,
		     u64 *size_out, struct pvr_gem_object **obj_out)
{
	struct pvr_gem_object *pvr_obj = NULL;
	struct pvr_vm_context *ctx;
	unsigned long idx;
	u64 map_off = 0, map_size = 0;
	u8 *map;

	/*
	 * Prefer the caller's context (the VM-destroy path runs after the
	 * context was erased from the file's table, so iteration would not
	 * find it); otherwise try every context of the file.
	 */
	if (vm_ctx) {
		pvr_obj = pvr_vm_find_gem_object(vm_ctx, dev_addr, &map_off,
						 &map_size);
	} else {
		xa_for_each(&pvr_file->vm_ctx_handles, idx, ctx) {
			pvr_obj = pvr_vm_find_gem_object(ctx, dev_addr,
							 &map_off, &map_size);
			if (pvr_obj)
				break;
		}
	}
	if (!pvr_obj) {
		drm_info(from_pvr_device(hwrt->pvr_dev),
			 "jt215m-rgn: rtd %u %s=%#llx not mapped\n", rtd, what,
			 dev_addr);
		return NULL;
	}

	map = pvr_gem_object_vmap(pvr_obj);
	if (IS_ERR(map)) {
		drm_info(from_pvr_device(hwrt->pvr_dev),
			 "jt215m-rgn: rtd %u %s vmap failed %ld\n", rtd, what,
			 PTR_ERR(map));
		pvr_gem_object_put(pvr_obj);
		return NULL;
	}

	/* RT buffers are mapped at their own base, so the buffer starts at
	 * the mapping's offset within the object.
	 */
	*size_out = map_size;
	*obj_out = pvr_obj;
	return map + map_off;
}

static void
jt215m_dump_rgn_headers(struct pvr_file *pvr_file,
			     struct pvr_vm_context *vm_ctx,
			struct pvr_hwrt_dataset *hwrt, unsigned int rtd)
{
	struct drm_device *drm_dev = from_pvr_device(hwrt->pvr_dev);
	struct rogue_fwif_hwrtdata_common *common = &hwrt->common;
	struct pvr_gem_object *pvr_obj;
	u32 xmax, ymax, tiles, n, i, j, zeros = 0, ffs = 0, others = 0, valids = 0;
	u64 dev_addr = hwrt->data[rtd].data.rgn_header_dev_addr;
	u64 size = 0;
	u8 *buf, *cls;
	char *row;

	if (!dev_addr) {
		drm_info(drm_dev, "jt215m-rgn: rtd %u no rgn_header_dev_addr\n", rtd);
		return;
	}

	buf = jt215m_vmap_dev_addr(pvr_file, vm_ctx, hwrt, dev_addr, rtd,
				   "rgn_header_dev_addr", &size, &pvr_obj);
	if (!buf)
		return;

	xmax = (common->te_screen & ~ROGUE_CR_TE_SCREEN_XMAX_CLRMSK) >>
	       ROGUE_CR_TE_SCREEN_XMAX_SHIFT;
	ymax = (common->te_screen & ~ROGUE_CR_TE_SCREEN_YMAX_CLRMSK) >>
	       ROGUE_CR_TE_SCREEN_YMAX_SHIFT;
	tiles = (xmax + 1) * (ymax + 1);
	/* Region headers are 5 bytes per tile (v1 fact, pvr-v1-check.py):
	 * byte 0 = flags (bit 0 = valid), bytes 1-4 = parameter offset.
	 */
	n = min_t(u64, tiles, size / 5);

	cls = kmalloc(n, GFP_KERNEL);
	if (cls) {
		for (i = 0; i < n; i++) {
			u8 b0 = buf[i * 5];
			bool all_zero = !buf[i * 5 + 1] && !buf[i * 5 + 2] &&
					!buf[i * 5 + 3] && !buf[i * 5 + 4];

			if (b0 == 0)
				cls[i] = all_zero ? 0 : 1; /* invalid: empty/params */
			else if (b0 == 1)
				cls[i] = 2; /* valid */
			else if (b0 == 0xff)
				cls[i] = 3;
			else
				cls[i] = 4;
		}
		for (i = 0; i < n; i++) {
			if (cls[i] == 0)
				zeros++;
			else if (cls[i] == 2)
				valids++;
			else if (cls[i] == 3)
				ffs++;
			else
				others++;
		}
	}

	drm_info(drm_dev,
		 "jt215m-rgn: rtd %u rgn=%#llx te_screen=%#x isp_mtile_size=%#x rgn_header_size=%u tiles=%ux%u headers=%u of %llu bytes invalid_empty=%u invalid_params=%u valid=%u ff=%u other=%u\n",
		 rtd, dev_addr, common->te_screen, common->isp_mtile_size,
		 common->rgn_header_size, xmax + 1, ymax + 1, n, size, zeros,
		 others - ffs, valids, ffs, 0);

	row = kmalloc(xmax + 2, GFP_KERNEL);
	if (row) {
		for (i = 0; i < min_t(u32, ymax + 1, 128); i++) {
			for (j = 0; j <= xmax; j++) {
				u32 k = i * (xmax + 1) + j;

				if (k >= n || !cls) {
					row[j] = ' ';
				} else if (cls[k] == 0) {
					row[j] = '.'; /* invalid, no params */
				} else if (cls[k] == 1) {
					row[j] = 'p'; /* invalid, has params */
				} else if (cls[k] == 2) {
					row[j] = 'V'; /* valid */
				} else if (cls[k] == 3) {
					row[j] = 'F';
				} else {
					row[j] = '#';
				}
			}
			row[j] = '\0';
			drm_info(drm_dev, "jt215m-rgn: rtd %u row %u: %s\n", rtd, i, row);
		}
		kfree(row);
	}

	print_hex_dump(KERN_INFO, "jt215m-rgn ", DUMP_PREFIX_OFFSET, 20, 1, buf,
		       min_t(u64, jt215m_rgn_dump_bytes, size), false);

	kfree(cls);
	pvr_gem_object_vunmap(pvr_obj);
	pvr_gem_object_put(pvr_obj);
}

/**
 * jt215m_dump_rgn() - JT215M debug: dump a dataset's region headers.
 * @pvr_file: Owner of the dataset's VM contexts.
 * @hwrt: HWRT dataset to dump.
 *
 * Consumes one unit of the jt215m_rgn_dump counter. Called from the destroy
 * ioctl and from file teardown.
 */
static void
jt215m_dump_rgn_body(struct pvr_file *pvr_file, struct pvr_vm_context *vm_ctx,
			     struct pvr_hwrt_dataset *hwrt)
{
	unsigned int rtd;

	for (rtd = 0; rtd < ARRAY_SIZE(hwrt->data); rtd++) {
		u64 addr = hwrt->data[rtd].data.rgn_header_dev_addr;

		if (rtd > 0 &&
		    (!addr || addr == hwrt->data[0].data.rgn_header_dev_addr))
			continue;

		jt215m_dump_rgn_headers(pvr_file, vm_ctx, hwrt, rtd);

		if (hwrt->data[rtd].data.tail_ptrs_dev_addr) {
			struct pvr_gem_object *pvr_obj;
			u64 size = 0;
			u8 *buf;

			buf = jt215m_vmap_dev_addr(pvr_file, vm_ctx, hwrt,
						   hwrt->data[rtd].data.tail_ptrs_dev_addr,
						   rtd, "tail_ptrs_dev_addr", &size, &pvr_obj);
			if (buf) {
				print_hex_dump(KERN_INFO, "jt215m-rgn ", DUMP_PREFIX_OFFSET, 32, 8,
					       buf, min_t(u64, 64, size), false);
				pvr_gem_object_vunmap(pvr_obj);
				pvr_gem_object_put(pvr_obj);
			}
		}
	}
}

/**
 * jt215m_dump_rgn() - JT215M debug: dump a dataset's region headers.
 * @pvr_file: Owner of the dataset's VM contexts.
 * @hwrt: HWRT dataset to dump.
 *
 * Consumes one unit of the jt215m_rgn_dump counter. Called from the destroy
 * ioctl and from file teardown.
 */
void jt215m_dump_rgn(struct pvr_file *pvr_file, struct pvr_hwrt_dataset *hwrt)
{
	if (!jt215m_rgn_dump)
		return;
	jt215m_rgn_dump--;

	jt215m_dump_rgn_body(pvr_file, NULL, hwrt);
}

static bool
jt215m_addr_in_vm(struct pvr_vm_context *vm_ctx, u64 addr)
{
	struct pvr_gem_object *pvr_obj;
	u64 off = 0, size = 0;

	if (!addr)
		return false;

	pvr_obj = pvr_vm_find_gem_object(vm_ctx, addr, &off, &size);
	if (!pvr_obj)
		return false;

	pvr_gem_object_put(pvr_obj);
	return true;
}

/**
 * jt215m_dump_rgn_in_vm() - JT215M debug: dump datasets mapped in @vm_ctx.
 * @pvr_file: Owner of the HWRT datasets.
 * @vm_ctx: VM context about to be destroyed.
 *
 * Run 12 showed Mesa destroys its VM context (DRM_IOCTL_PVR_DESTROY_VM_CONTEXT)
 * before the RT buffers would otherwise be released, and by file teardown the
 * mappings are already gone. Hook this into the destroy path while the
 * mappings still exist.
 */
void jt215m_dump_rgn_in_vm(struct pvr_file *pvr_file, struct pvr_vm_context *vm_ctx)
{
	struct pvr_hwrt_dataset *hwrt;
	unsigned long handle;

	if (!jt215m_rgn_dump)
		return;

	xa_for_each(&pvr_file->hwrt_handles, handle, hwrt) {
		unsigned int rtd;

		for (rtd = 0; rtd < ARRAY_SIZE(hwrt->data); rtd++) {
			if (jt215m_addr_in_vm(vm_ctx,
					       hwrt->data[rtd].data.rgn_header_dev_addr) ||
			    jt215m_addr_in_vm(vm_ctx,
					      hwrt->data[rtd].data.tail_ptrs_dev_addr)) {
				if (!jt215m_rgn_dump)
					return;
				jt215m_rgn_dump--;
				jt215m_dump_rgn_body(pvr_file, vm_ctx, hwrt);
				break;
			}
		}
	}
}

static void
hwrtdata_common_init(void *cpu_ptr, void *priv)
{
	struct pvr_hwrt_dataset *hwrt = priv;

	memcpy(cpu_ptr, &hwrt->common, sizeof(hwrt->common));
}

static int
hwrt_init_common_fw_structure(struct pvr_file *pvr_file,
			      struct drm_pvr_ioctl_create_hwrt_dataset_args *args,
			      struct pvr_hwrt_dataset *hwrt)
{
	struct drm_pvr_create_hwrt_geom_data_args *geom_data_args = &args->geom_data_args;
	struct pvr_device *pvr_dev = pvr_file->pvr_dev;
	struct pvr_rt_mtile_info info;
	int err;

	err = PVR_FEATURE_VALUE(pvr_dev, tile_size_x, &info.tile_size_x);
	if (WARN_ON(err))
		return err;

	err = PVR_FEATURE_VALUE(pvr_dev, tile_size_y, &info.tile_size_y);
	if (WARN_ON(err))
		return err;

	info.num_tiles_x = DIV_ROUND_UP(args->width, info.tile_size_x);
	info.num_tiles_y = DIV_ROUND_UP(args->height, info.tile_size_y);

	if (PVR_HAS_FEATURE(pvr_dev, simple_parameter_format_version)) {
		u32 parameter_format;

		err = PVR_FEATURE_VALUE(pvr_dev, simple_parameter_format_version,
					&parameter_format);
		if (WARN_ON(err))
			return err;

		WARN_ON(parameter_format != 1 && parameter_format != 2);

		if (parameter_format == 1) {
			/* Version 1 has a single macrotile covering the whole render. */
			info.mtile_x[0] = info.num_tiles_x;
			info.mtile_y[0] = info.num_tiles_y;
			info.tile_max_x = info.num_tiles_x - 1;
			info.tile_max_y = info.num_tiles_y - 1;
		} else {
			/*
			 * Set up 16 macrotiles with a multiple of 2x2 tiles per macrotile,
			 * which is aligned to a tile group.
			 */
			info.mtile_x[0] = DIV_ROUND_UP(info.num_tiles_x, 8) * 2;
			info.mtile_y[0] = DIV_ROUND_UP(info.num_tiles_y, 8) * 2;
			info.tile_max_x = round_up(info.num_tiles_x, 2) - 1;
			info.tile_max_y = round_up(info.num_tiles_y, 2) - 1;
		}
		info.mtile_x[1] = 0;
		info.mtile_y[1] = 0;
		info.mtile_x[2] = 0;
		info.mtile_y[2] = 0;
		info.mtile_x[0] *= jt215m_te_mtile_mul;
		info.mtile_y[0] *= jt215m_te_mtile_mul;
		info.tile_max_x = (info.tile_max_x + 1) * jt215m_te_screen_mul - 1;
		info.tile_max_y = (info.tile_max_y + 1) * jt215m_te_screen_mul - 1;
	} else {
		/* Set up 16 macrotiles with a multiple of 4x4 tiles per macrotile. */
		info.mtile_x[0] = round_up(DIV_ROUND_UP(info.num_tiles_x, 4), 4);
		info.mtile_y[0] = round_up(DIV_ROUND_UP(info.num_tiles_y, 4), 4);
		info.mtile_x[1] = info.mtile_x[0] * 2;
		info.mtile_y[1] = info.mtile_y[0] * 2;
		info.mtile_x[2] = info.mtile_x[0] * 3;
		info.mtile_y[2] = info.mtile_y[0] * 3;
		info.tile_max_x = info.num_tiles_x - 1;
		info.tile_max_y = info.num_tiles_y - 1;
	}

	hwrt->common.geom_caches_need_zeroing = false;

	hwrt->common.isp_merge_lower_x = args->isp_merge_lower_x;
	hwrt->common.isp_merge_lower_y = args->isp_merge_lower_y;
	hwrt->common.isp_merge_upper_x = args->isp_merge_upper_x;
	hwrt->common.isp_merge_upper_y = args->isp_merge_upper_y;
	hwrt->common.isp_merge_scale_x = args->isp_merge_scale_x;
	hwrt->common.isp_merge_scale_y = args->isp_merge_scale_y;

	err = get_cr_multisamplectl_val(args->samples, false,
					&hwrt->common.multi_sample_ctl);
	if (err)
		return err;

	err = get_cr_multisamplectl_val(args->samples, true,
					&hwrt->common.flipped_multi_sample_ctl);
	if (err)
		return err;

	hwrt->common.mtile_stride = info.mtile_x[0] * info.mtile_y[0];

	err = get_cr_te_aa_val(pvr_dev, args->samples, &hwrt->common.teaa);
	if (err)
		return err;

	hwrt->common.screen_pixel_max =
		(((args->width - 1) << ROGUE_CR_PPP_SCREEN_PIXXMAX_SHIFT) &
		 ~ROGUE_CR_PPP_SCREEN_PIXXMAX_CLRMSK) |
		(((args->height - 1) << ROGUE_CR_PPP_SCREEN_PIXYMAX_SHIFT) &
		 ~ROGUE_CR_PPP_SCREEN_PIXYMAX_CLRMSK);

	hwrt->common.te_screen =
		((info.tile_max_x << ROGUE_CR_TE_SCREEN_XMAX_SHIFT) &
		 ~ROGUE_CR_TE_SCREEN_XMAX_CLRMSK) |
		((info.tile_max_y << ROGUE_CR_TE_SCREEN_YMAX_SHIFT) &
		 ~ROGUE_CR_TE_SCREEN_YMAX_CLRMSK);
	hwrt->common.te_mtile1 =
		((info.mtile_x[0] << ROGUE_CR_TE_MTILE1_X1_SHIFT) & ~ROGUE_CR_TE_MTILE1_X1_CLRMSK) |
		((info.mtile_x[1] << ROGUE_CR_TE_MTILE1_X2_SHIFT) & ~ROGUE_CR_TE_MTILE1_X2_CLRMSK) |
		((info.mtile_x[2] << ROGUE_CR_TE_MTILE1_X3_SHIFT) & ~ROGUE_CR_TE_MTILE1_X3_CLRMSK);
	hwrt->common.te_mtile2 =
		((info.mtile_y[0] << ROGUE_CR_TE_MTILE2_Y1_SHIFT) & ~ROGUE_CR_TE_MTILE2_Y1_CLRMSK) |
		((info.mtile_y[1] << ROGUE_CR_TE_MTILE2_Y2_SHIFT) & ~ROGUE_CR_TE_MTILE2_Y2_CLRMSK) |
		((info.mtile_y[2] << ROGUE_CR_TE_MTILE2_Y3_SHIFT) & ~ROGUE_CR_TE_MTILE2_Y3_CLRMSK);

	{
		struct pvr_rt_mtile_info isp_info = info;

		isp_info.mtile_x[0] = info.mtile_x[0] / jt215m_te_mtile_mul * jt215m_isp_mtile_mul;
		isp_info.mtile_y[0] = info.mtile_y[0] / jt215m_te_mtile_mul * jt215m_isp_mtile_mul;
		err = get_cr_isp_mtile_size_val(pvr_dev, args->samples, &isp_info,
						&hwrt->common.isp_mtile_size);
	}
	if (err)
		return err;

	hwrt->common.tpc_stride = geom_data_args->tpc_stride;
	hwrt->common.tpc_size = geom_data_args->tpc_size;

	hwrt->common.rgn_header_size = args->region_header_size * jt215m_rgn_size_mul;

	jt215m_hwrt_debug(pvr_dev, hwrt);

	drm_info(from_pvr_device(pvr_dev),
		"hwrt %ux%u s%u: te_screen=%#x te_mtile1=%#x te_mtile2=%#x mtile_stride=%u isp_mtile_size=%#x rgn=%u screen_max=%#x msctl=%#llx teaa=%#x merge=%#x,%#x,%#x,%#x,%#x,%#x tpc=%#x,%#x zero_cache=%u\n",
		args->width, args->height, args->samples, hwrt->common.te_screen,
		hwrt->common.te_mtile1, hwrt->common.te_mtile2, hwrt->common.mtile_stride,
		hwrt->common.isp_mtile_size, hwrt->common.rgn_header_size,
		hwrt->common.screen_pixel_max, hwrt->common.multi_sample_ctl,
		hwrt->common.teaa, hwrt->common.isp_merge_lower_x,
		hwrt->common.isp_merge_lower_y, hwrt->common.isp_merge_upper_x,
		hwrt->common.isp_merge_upper_y, hwrt->common.isp_merge_scale_x,
		hwrt->common.isp_merge_scale_y, hwrt->common.tpc_stride,
		hwrt->common.tpc_size, hwrt->common.geom_caches_need_zeroing);

	err = pvr_fw_object_create(pvr_dev, sizeof(struct rogue_fwif_hwrtdata_common),
				   PVR_BO_FW_FLAGS_DEVICE_UNCACHED, hwrtdata_common_init, hwrt,
				   &hwrt->common_fw_obj);

	return err;
}

static void
hwrt_fw_data_init(void *cpu_ptr, void *priv)
{
	struct pvr_hwrt_data *hwrt_data = priv;

	memcpy(cpu_ptr, &hwrt_data->data, sizeof(hwrt_data->data));
}

static int
hwrt_data_init_fw_structure(struct pvr_file *pvr_file,
			    struct pvr_hwrt_dataset *hwrt,
			    struct drm_pvr_ioctl_create_hwrt_dataset_args *args,
			    struct drm_pvr_create_hwrt_rt_data_args *rt_data_args,
			    struct pvr_hwrt_data *hwrt_data)
{
	struct drm_pvr_create_hwrt_geom_data_args *geom_data_args = &args->geom_data_args;
	struct pvr_device *pvr_dev = pvr_file->pvr_dev;
	struct rogue_fwif_rta_ctl *rta_ctl;
	int err;

	pvr_fw_object_get_fw_addr(hwrt->common_fw_obj,
				  &hwrt_data->data.hwrt_data_common_fw_addr);

	for (int free_list_i = 0; free_list_i < ARRAY_SIZE(hwrt->free_lists); free_list_i++) {
		pvr_fw_object_get_fw_addr(hwrt->free_lists[free_list_i]->fw_obj,
					  &hwrt_data->data.freelists_fw_addr[free_list_i]);
	}

	hwrt_data->data.tail_ptrs_dev_addr = geom_data_args->tpc_dev_addr;
	hwrt_data->data.vheap_table_dev_addr = geom_data_args->vheap_table_dev_addr;
	hwrt_data->data.rtc_dev_addr = geom_data_args->rtc_dev_addr;

	hwrt_data->data.pm_mlist_dev_addr = rt_data_args->pm_mlist_dev_addr;
	hwrt_data->data.macrotile_array_dev_addr = rt_data_args->macrotile_array_dev_addr;
	hwrt_data->data.rgn_header_dev_addr = rt_data_args->region_header_dev_addr;
	hwrt_data->data.hwrt_data_flags |= READ_ONCE(jt215m_rtd_flags);

	rta_ctl = &hwrt_data->data.rta_ctl;

	rta_ctl->render_target_index = 0;
	rta_ctl->active_render_targets = 0;
	rta_ctl->valid_render_targets_fw_addr = 0;
	rta_ctl->rta_num_partial_renders_fw_addr = 0;
	rta_ctl->max_rts = args->layers;

	if (args->layers > 1) {
		err = pvr_fw_object_create(pvr_dev, args->layers * SRTC_ENTRY_SIZE,
					   PVR_BO_FW_FLAGS_DEVICE_UNCACHED,
					   NULL, NULL, &hwrt_data->srtc_obj);
		if (err)
			return err;
		pvr_fw_object_get_fw_addr(hwrt_data->srtc_obj,
					  &rta_ctl->valid_render_targets_fw_addr);

		err = pvr_fw_object_create(pvr_dev, args->layers * RAA_ENTRY_SIZE,
					   PVR_BO_FW_FLAGS_DEVICE_UNCACHED,
					   NULL, NULL, &hwrt_data->raa_obj);
		if (err)
			goto err_put_shadow_rt_cache;
		pvr_fw_object_get_fw_addr(hwrt_data->raa_obj,
					  &rta_ctl->rta_num_partial_renders_fw_addr);
	}

	err = pvr_fw_object_create(pvr_dev, sizeof(struct rogue_fwif_hwrtdata),
				   PVR_BO_FW_FLAGS_DEVICE_UNCACHED,
				   hwrt_fw_data_init, hwrt_data, &hwrt_data->fw_obj);
	if (err)
		goto err_put_raa_obj;

	pvr_free_list_add_hwrt(hwrt->free_lists[0], hwrt_data);

	return 0;

err_put_raa_obj:
	if (args->layers > 1)
		pvr_fw_object_destroy(hwrt_data->raa_obj);

err_put_shadow_rt_cache:
	if (args->layers > 1)
		pvr_fw_object_destroy(hwrt_data->srtc_obj);

	return err;
}

static void
hwrt_data_fini_fw_structure(struct pvr_hwrt_dataset *hwrt, int hwrt_nr)
{
	struct pvr_hwrt_data *hwrt_data = &hwrt->data[hwrt_nr];

	pvr_free_list_remove_hwrt(hwrt->free_lists[0], hwrt_data);

	if (hwrt->max_rts > 1) {
		pvr_fw_object_destroy(hwrt_data->raa_obj);
		pvr_fw_object_destroy(hwrt_data->srtc_obj);
	}

	pvr_fw_object_destroy(hwrt_data->fw_obj);
}

/**
 * pvr_hwrt_dataset_create() - Create a new HWRT dataset
 * @pvr_file: Pointer to pvr_file structure.
 * @args: Creation arguments from userspace.
 *
 * Return:
 *  * Pointer to new HWRT, or
 *  * ERR_PTR(-%ENOMEM) on out of memory.
 */
struct pvr_hwrt_dataset *
pvr_hwrt_dataset_create(struct pvr_file *pvr_file,
			struct drm_pvr_ioctl_create_hwrt_dataset_args *args)
{
	struct pvr_hwrt_dataset *hwrt;
	int err, i = 0;

	/* Create and fill out the kernel structure */
	hwrt = kzalloc_obj(*hwrt);

	if (!hwrt)
		return ERR_PTR(-ENOMEM);

	err = hwrt_init_kernel_structure(pvr_file, args, hwrt);
	if (err < 0)
		goto err_free;

	err = hwrt_init_common_fw_structure(pvr_file, args, hwrt);
	if (err < 0)
		goto err_fini_kernel_structure;

	for (; i < ARRAY_SIZE(hwrt->data); i++) {
		err = hwrt_data_init_fw_structure(pvr_file, hwrt, args,
						  &args->rt_data_args[i],
						  &hwrt->data[i]);
		if (err < 0)
			goto err_fini_data_structures;

		hwrt->data[i].hwrt_dataset = hwrt;
	}

	kref_init(&hwrt->ref_count);
	return hwrt;

err_fini_data_structures:
	while (--i >= 0)
		hwrt_data_fini_fw_structure(hwrt, i);

	hwrt_fini_common_fw_structure(hwrt);

err_fini_kernel_structure:
	hwrt_fini_kernel_structure(hwrt);

err_free:
	kfree(hwrt);

	return ERR_PTR(err);
}

static void
pvr_hwrt_dataset_release(struct kref *ref_count)
{
	struct pvr_hwrt_dataset *hwrt =
		container_of(ref_count, struct pvr_hwrt_dataset, ref_count);

	for (int i = ARRAY_SIZE(hwrt->data) - 1; i >= 0; i--) {
		WARN_ON(pvr_fw_structure_cleanup(hwrt->pvr_dev, ROGUE_FWIF_CLEANUP_HWRTDATA,
						 hwrt->data[i].fw_obj, 0));
		hwrt_data_fini_fw_structure(hwrt, i);
	}

	hwrt_fini_common_fw_structure(hwrt);
	hwrt_fini_kernel_structure(hwrt);

	kfree(hwrt);
}

/**
 * pvr_destroy_hwrt_datasets_for_file: Destroy any HWRT datasets associated
 * with the given file.
 * @pvr_file: Pointer to pvr_file structure.
 *
 * Removes all HWRT datasets associated with @pvr_file from the device
 * hwrt_dataset list and drops initial references. HWRT datasets will then be
 * destroyed once all outstanding references are dropped.
 */
void pvr_destroy_hwrt_datasets_for_file(struct pvr_file *pvr_file)
{
	struct pvr_hwrt_dataset *hwrt;
	unsigned long handle;

	xa_for_each(&pvr_file->hwrt_handles, handle, hwrt) {
		jt215m_dump_rgn(pvr_file, hwrt);
		pvr_hwrt_dataset_put(xa_erase(&pvr_file->hwrt_handles, handle));
	}
}

/**
 * pvr_hwrt_dataset_put() - Release reference on HWRT dataset
 * @hwrt: Pointer to HWRT dataset to release reference on
 */
void
pvr_hwrt_dataset_put(struct pvr_hwrt_dataset *hwrt)
{
	if (hwrt)
		kref_put(&hwrt->ref_count, pvr_hwrt_dataset_release);
}
