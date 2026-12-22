/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_MSM_KGSL_SHIM_H
#define _LINUX_MSM_KGSL_SHIM_H

#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <linux/dma-buf.h>
#include <linux/fs.h>
#include <linux/mm_types.h>

struct msm_kgsl_shim_ops {
	int (*open)(struct drm_device *dev, struct drm_file *file, void **ctx_out);
	void (*postclose)(struct drm_device *dev, struct drm_file *file, void *ctx);
	long (*ioctl)(struct drm_device *dev, struct drm_file *file, void *ctx,
		      unsigned int nr, void *data);
	int (*mmap)(struct file *filp, struct vm_area_struct *vma);
	void (*gem_free)(struct drm_gem_object *obj);
	struct dma_buf *(*prime_export)(struct drm_gem_object *obj, int flags);
	struct drm_gem_object *(*prime_import)(struct drm_device *dev,
		struct dma_buf *dma_buf);
	struct drm_gem_object *(*prime_import_sg_table)(struct drm_device *dev,
		struct dma_buf_attachment *attach, struct sg_table *sgt);
	struct sg_table *(*prime_get_sg_table)(struct drm_gem_object *obj);
	void *(*prime_vmap)(struct drm_gem_object *obj);
	void (*prime_vunmap)(struct drm_gem_object *obj, void *vaddr);
	int (*prime_mmap)(struct drm_gem_object *obj, struct vm_area_struct *vma);
};

extern const struct msm_kgsl_shim_ops *msm_kgsl_shim_get_ops(void);


struct sg_table;
struct kgsl_shim_ib {
	u64 gpuaddr;
	u64 size;
	u32 flags;
};

struct kgsl_shim_backend_ops {
	void *(*open_priv)(void);
	void (*close_priv)(void *priv);
	void (*get_hwinfo)(void *priv, u32 *chipid, u64 *gmem_size, u64 *gmem_base, u64 *alwayson, u64 *max_freq, u32 *faults);
	int (*drawctxt_create)(void *priv, u32 flags, u32 *ctxt_id);
	void (*drawctxt_destroy)(void *priv, u32 ctxt_id);
	int (*map_sgt)(void *priv, struct sg_table *sgt, size_t len, u64 *gpuaddr);
	int (*map_sgt_at)(void *priv, struct sg_table *sgt, size_t len, u64 req_gpuaddr);
	void (*get_va_range)(void *priv, u64 *va_start, u64 *va_size);
	void (*unmap_gpuaddr)(void *priv, u64 gpuaddr);
	int (*submit_ibs)(void *priv, u32 ctxt_id, const struct kgsl_shim_ib *ibs, u32 nr_ibs, u32 flags);
	unsigned long (*get_gpu_busy)(void *priv);
};

void kgsl_shim_register_backend(const struct kgsl_shim_backend_ops *ops);
const struct kgsl_shim_backend_ops *kgsl_shim_get_backend(void);

#endif /* _LINUX_MSM_KGSL_SHIM_H */
