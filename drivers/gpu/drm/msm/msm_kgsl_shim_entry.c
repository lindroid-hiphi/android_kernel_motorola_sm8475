extern int lindroid_trace_delay_ms;
extern int lindroid_debug_log;
#define LINDROID_LOG(fmt, ...) do { if (unlikely(lindroid_debug_log)) pr_emerg(fmt, ##__VA_ARGS__); } while (0)
#define LINDROID_DELAY() do { if (unlikely(lindroid_trace_delay_ms > 0)) msleep(lindroid_trace_delay_ms); } while (0)
#include <linux/delay.h>
// SPDX-License-Identifier: GPL-2.0-only
#include <linux/module.h>
#include <linux/msm_kgsl_shim.h>
#include <linux/platform_device.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_prime.h>

#include "msm_drv.h"
#include "msm_gem.h"
#include "msm_gpu.h"
#include "msm_mmu.h"

extern struct msm_gpu *adreno_kgsl_gpu_create(struct drm_device *drm,
					      struct platform_device *pdev);
extern u64 kgsl_shim_lookup_gpuaddr(struct msm_gpu *gpu, u64 iova);
extern u64 kgsl_shim_aspace_gpuaddr(struct msm_mmu *mmu, u64 iova);
extern void *kgsl_shim_mmu_get_priv(struct msm_mmu *mmu);
extern int kgsl_shim_map_fixed_iova(struct msm_mmu *mmu, struct sg_table *sgt, size_t len, u64 req_gpuaddr);
extern struct msm_gem_address_space *kgsl_shim_create_ctx_aspace(struct msm_gpu *gpu, void *ctx_priv);
extern u32 adreno_kgsl_create_file_ctxt(struct msm_gpu *gpu, void *ctx_priv);
extern void adreno_kgsl_destroy_file_ctxt(struct msm_gpu *gpu, void *ctx_priv, u32 ctxt_id);

struct shim_ext_bo_map {
	struct list_head node;
	struct dma_buf *dmabuf;
	u64 gpuaddr;
};

struct shim_proc_ctx {
	struct list_head node;
	pid_t tgid;
	struct kref ref;
	void *kgsl_priv;
	struct msm_gem_address_space *aspace;
};

static DEFINE_MUTEX(shim_proc_lock);

struct shim_bo_meta {
	struct list_head node;
	struct drm_gem_object *obj;
	void *data;
	size_t size;
};
static DEFINE_MUTEX(shim_meta_lock);
static LIST_HEAD(shim_meta_list);
static LIST_HEAD(shim_proc_list);

struct shim_ctx_wrap {
	struct msm_file_private fpriv;
	struct list_head file_node;
	struct drm_file *file;
	struct shim_proc_ctx *proc;
	void *kgsl_priv;
	struct mutex ext_lock;
	struct list_head ext_maps;
};

static DEFINE_SPINLOCK(shim_file_lock);
static LIST_HEAD(shim_file_list);

static void shim_put_proc_ctx(struct shim_proc_ctx *pc);

static void shim_ctx_wrap_release(struct kref *kref)
{
	struct msm_file_private *ctx = container_of(kref, struct msm_file_private, ref);
	struct shim_ctx_wrap *wrap = container_of(ctx, struct shim_ctx_wrap, fpriv);

	if (ctx->aspace) {
		msm_gem_address_space_put(ctx->aspace);
		ctx->aspace = NULL;
	}
	shim_put_proc_ctx(wrap->proc);
	kfree(wrap);
}

static struct shim_proc_ctx *shim_get_proc_ctx(struct msm_drm_private *p,
					       const struct kgsl_shim_backend_ops *be)
{
	struct shim_proc_ctx *pc;
	pid_t tgid = task_tgid_nr(current);

	mutex_lock(&shim_proc_lock);
	list_for_each_entry(pc, &shim_proc_list, node) {
		if (pc->tgid == tgid) {
			kref_get(&pc->ref);
			mutex_unlock(&shim_proc_lock);
			return pc;
		}
	}
	pc = kzalloc(sizeof(*pc), GFP_KERNEL);
	if (!pc) {
		mutex_unlock(&shim_proc_lock);
		return ERR_PTR(-ENOMEM);
	}
	pc->tgid = tgid;
	kref_init(&pc->ref);
	if (be && be->open_priv) {
		pc->kgsl_priv = be->open_priv();
		if (IS_ERR(pc->kgsl_priv)) {
			int err = PTR_ERR(pc->kgsl_priv);
			kfree(pc);
			mutex_unlock(&shim_proc_lock);
			return ERR_PTR(err);
		}
	}
	pc->aspace = pc->kgsl_priv ? kgsl_shim_create_ctx_aspace(p->gpu, pc->kgsl_priv) : NULL;
	if (!pc->aspace)
		pc->aspace = msm_gpu_create_private_address_space(p->gpu, current);
	list_add(&pc->node, &shim_proc_list);
	mutex_unlock(&shim_proc_lock);
	return pc;
}

static void shim_proc_ctx_release(struct kref *kref)
{
	struct shim_proc_ctx *pc = container_of(kref, struct shim_proc_ctx, ref);
	const struct kgsl_shim_backend_ops *be = kgsl_shim_get_backend();

	list_del(&pc->node);
	if (pc->aspace) {
		msm_gem_address_space_put(pc->aspace);
		pc->aspace = NULL;
	} else if (pc->kgsl_priv && be && be->close_priv) {
		be->close_priv(pc->kgsl_priv);
	}
	kfree(pc);
}

static void shim_put_proc_ctx(struct shim_proc_ctx *pc)
{
	if (!pc)
		return;
	mutex_lock(&shim_proc_lock);
	kref_put(&pc->ref, shim_proc_ctx_release);
	mutex_unlock(&shim_proc_lock);
}

static DEFINE_MUTEX(shim_init_lock);
static struct msm_drm_private *shim_priv;
static struct drm_device *shim_dev;
static struct drm_device *real_dev;
static struct platform_device *shim_pdev;

struct msm_drm_private *msm_kgsl_shim_get_priv(void)
{
	return shim_priv;
}

static void shim_gem_free_work(struct work_struct *work)
{
	msm_gem_free_work(work);
}

static struct msm_drm_private *ensure_shim_priv(struct drm_device *dev)
{
	if (likely(shim_priv))
		return shim_priv;

	mutex_lock(&shim_init_lock);
	if (!shim_priv) {
		struct msm_drm_private *p = kzalloc(sizeof(*p), GFP_KERNEL);
		struct drm_device *sdev = kzalloc(sizeof(*sdev), GFP_KERNEL);

		if (p && sdev) {
			real_dev = dev;
			*sdev = *dev;
			mutex_init(&sdev->struct_mutex);
			spin_lock_init(&sdev->event_lock);
			INIT_LIST_HEAD(&sdev->filelist);
			INIT_LIST_HEAD(&sdev->filelist_internal);
			sdev->dev_private = p;
			shim_dev = sdev;

			p->dev = sdev;
			p->wq = alloc_ordered_workqueue("msm-kgsl-shim", 0);
			INIT_WORK(&p->free_work, shim_gem_free_work);
			init_llist_head(&p->free_list);
			INIT_LIST_HEAD(&p->inactive_list);
			mutex_init(&p->mm_lock);

			shim_pdev = platform_device_register_simple("msm-kgsl-shim", -1, NULL, 0);
			if (!IS_ERR_OR_NULL(shim_pdev)) {
				struct msm_gpu *gpu = adreno_kgsl_gpu_create(sdev, shim_pdev);

				if (!IS_ERR_OR_NULL(gpu))
					p->gpu = gpu;
			}
			shim_priv = p;
		} else {
			kfree(p);
			kfree(sdev);
		}
	}
	mutex_unlock(&shim_init_lock);
	return shim_priv;
}

static int shim_open(struct drm_device *dev, struct drm_file *file, void **ctx_out)
{
	struct msm_drm_private *p = ensure_shim_priv(dev);
	const struct kgsl_shim_backend_ops *be = kgsl_shim_get_backend();
	struct shim_ctx_wrap *wrap;
	struct msm_file_private *ctx;
	void *cpriv = NULL;

	if (!p || !p->gpu || !shim_dev)
		return -ENODEV;

	wrap = kzalloc(sizeof(*wrap), GFP_KERNEL);
	if (!wrap)
		return -ENOMEM;

	wrap->proc = shim_get_proc_ctx(p, be);
	if (IS_ERR(wrap->proc)) {
		int err = PTR_ERR(wrap->proc);
		kfree(wrap);
		return err;
	}
	cpriv = wrap->proc->kgsl_priv;
	wrap->kgsl_priv = cpriv;
	mutex_init(&wrap->ext_lock);
	INIT_LIST_HEAD(&wrap->ext_maps);

	ctx = &wrap->fpriv;
	kref_init(&ctx->ref);
	msm_submitqueue_init(shim_dev, ctx);
	ctx->aspace = wrap->proc->aspace ? msm_gem_address_space_get(wrap->proc->aspace) : NULL;
	ctx->seqno = adreno_kgsl_create_file_ctxt(p->gpu, cpriv);

	wrap->file = file;
	spin_lock(&shim_file_lock);
	list_add(&wrap->file_node, &shim_file_list);
	spin_unlock(&shim_file_lock);
	LINDROID_LOG("shim: open pid=%d wrap=%p cpriv=%p aspace=%p ctxt=%u\n", current->pid, wrap, cpriv, ctx->aspace, ctx->seqno);
	*ctx_out = wrap;
	return 0;
}

static void shim_postclose(struct drm_device *dev, struct drm_file *file, void *ctx_ptr)
{
	struct shim_ctx_wrap *wrap = ctx_ptr;
	const struct kgsl_shim_backend_ops *be = kgsl_shim_get_backend();
	struct shim_ext_bo_map *em, *tmp;
	struct msm_file_private *ctx;

	if (!wrap || !shim_priv)
		return;
	spin_lock(&shim_file_lock);
	list_del_init(&wrap->file_node);
	spin_unlock(&shim_file_lock);
	LINDROID_LOG("shim: postclose pid=%d wrap=%p cpriv=%p\n", current->pid, wrap, wrap->kgsl_priv);

	ctx = &wrap->fpriv;
	mutex_lock(&wrap->ext_lock);
	list_for_each_entry_safe(em, tmp, &wrap->ext_maps, node) {
		if (wrap->kgsl_priv && be && be->unmap_gpuaddr && em->gpuaddr)
			be->unmap_gpuaddr(wrap->kgsl_priv, em->gpuaddr);
		dma_buf_put(em->dmabuf);
		list_del(&em->node);
		kfree(em);
	}
	mutex_unlock(&wrap->ext_lock);

	if (ctx->seqno)
		adreno_kgsl_destroy_file_ctxt(shim_priv->gpu, wrap->kgsl_priv, ctx->seqno);
	msm_submitqueue_close(ctx);
	kref_put(&ctx->ref, shim_ctx_wrap_release);
}

static long shim_ioctl(struct drm_device *dev, struct drm_file *file, void *ctx_ptr,
		       unsigned int nr, void *data)
{
	struct msm_drm_private *p = ensure_shim_priv(dev);
	void *saved_fpriv;
	long ret = -EINVAL;

	struct shim_ctx_wrap *wrap = NULL, *iter;
	struct msm_file_private *fctx = NULL;

	if (!p || !shim_dev)
		return -ENODEV;

	spin_lock(&shim_file_lock);
	list_for_each_entry(iter, &shim_file_list, file_node) {
		if (iter->file == file) {
			if (kref_get_unless_zero(&iter->fpriv.ref)) {
				wrap = iter;
				fctx = &iter->fpriv;
			}
			break;
		}
	}
	spin_unlock(&shim_file_lock);
	if (!fctx)
		return -ENODEV;

	saved_fpriv = file->driver_priv;
	file->driver_priv = fctx;

	switch (nr) {
	case DRM_MSM_GET_PARAM: {
		struct drm_msm_param *args = data;
		ret = ((args->pipe == 0 || args->pipe == MSM_PIPE_3D0) && p->gpu) ?
		      p->gpu->funcs->get_param(p->gpu, args->param, &args->value) : -EINVAL;
		break;
	}
	case DRM_MSM_GEM_NEW: {
		struct drm_msm_gem_new *args = data;
		u32 kflags = args->flags & MSM_BO_FLAGS;
		if (!(kflags & MSM_BO_CACHE_MASK))
			kflags |= MSM_BO_WC;
		ret = msm_gem_new_handle(shim_dev, file, args->size, kflags, &args->handle, NULL);
		if (!ret) {
			struct drm_gem_object *obj = drm_gem_object_lookup(file, args->handle);
			if (obj) {
				obj->dev = dev;
				drm_gem_object_put(obj);
			}
		}
		break;
	}
	case DRM_MSM_GEM_INFO: {
		struct drm_msm_gem_info *args = data;
		struct drm_gem_object *obj = drm_gem_object_lookup(file, args->handle);
		struct msm_file_private *ctx = fctx;
		struct msm_gem_object *msm_obj;

		if (!obj) {
			ret = -ENOENT;
			break;
		}
		msm_obj = to_msm_bo(obj);
		switch (args->info) {
		case MSM_INFO_GET_OFFSET:
			args->value = msm_gem_mmap_offset(obj);
			ret = 0;
			break;
		case MSM_INFO_GET_IOVA: {
			static DEFINE_MUTEX(get_iova_lock);
			u64 gaddr = 0;
			int step = 1;

			mutex_lock(&get_iova_lock);
			if (!ctx->aspace || !ctx->aspace->mmu) {
				ret = -ENODEV;
				mutex_unlock(&get_iova_lock);
				break;
			}
			ret = msm_gem_get_iova(obj, ctx->aspace, &args->value);
			if (!ret) {
				step = 2;
				gaddr = kgsl_shim_aspace_gpuaddr(ctx->aspace->mmu, args->value);
				if (!gaddr) {
					step = 3;
					ret = msm_gem_get_and_pin_iova(obj, ctx->aspace, &args->value);
					if (!ret) {
						step = 4;
						gaddr = kgsl_shim_aspace_gpuaddr(ctx->aspace->mmu, args->value);
					}
				}
				if (gaddr)
					args->value = gaddr;
				else if (!ret)
					ret = -EINVAL;
			}
			mutex_unlock(&get_iova_lock);
			if (ret || !args->value) {
				LINDROID_LOG("msm_shim: GET_IOVA fail step=%d obj=%p size=%zu flags=0x%x imp=%p filp=%p ret=%d val=0x%llx\n",
					 step, obj, obj->size, msm_obj->flags, obj->import_attach, obj->filp, ret, args->value);
				LINDROID_DELAY();
			}
			break;
		}
		case MSM_INFO_SET_NAME:
			if (args->value && args->len && args->len < 64) {
				char *name = memdup_user_nul(u64_to_user_ptr(args->value), args->len);
				if (IS_ERR(name)) {
					ret = PTR_ERR(name);
				} else {
					msm_gem_object_set_name(obj, "%s", name);
					kfree(name);
					ret = 0;
				}
			} else {
				ret = 0;
			}
			break;
		case MSM_INFO_GET_NAME:
			if (!args->value) {
				args->len = strlen(msm_obj->name);
				ret = 0;
			} else {
				size_t len = min_t(size_t, args->len, strlen(msm_obj->name));
				ret = copy_to_user(u64_to_user_ptr(args->value), msm_obj->name, len) ? -EFAULT : 0;
				args->len = len;
			}
			break;
		case 0x04: /* Mesa 25.0+ MSM_INFO_SET_IOVA */
		case MSM_INFO_SET_IOVA: {
			struct page **pgs;
			if (!ctx->aspace || !ctx->aspace->mmu) {
				ret = -EINVAL;
				break;
			}
			if (!args->value) {
				ret = 0;
				break;
			}
			if (!msm_obj->sgt)
				pgs = msm_gem_get_pages(obj);
			else
				pgs = NULL;
			mutex_lock(&msm_obj->lock);
			{
				struct msm_gem_vma *vma;
				list_for_each_entry(vma, &msm_obj->vmas, list) {
					if (vma->aspace == ctx->aspace && vma->mapped && vma->iova == args->value) {
						mutex_unlock(&msm_obj->lock);
						ret = 0;
						goto out_put_obj;
					}
				}
			}
			if (!msm_obj->sgt && IS_ERR(pgs)) {
				mutex_unlock(&msm_obj->lock);
				ret = PTR_ERR(pgs);
				break;
			}
			if (!msm_obj->sgt && pgs) {
				int npages = obj->size >> PAGE_SHIFT;
				struct sg_table *nsgt = kmalloc(sizeof(*nsgt), GFP_KERNEL);
				if (nsgt && !sg_alloc_table_from_pages(nsgt, pgs, npages, 0,
						(size_t)npages << PAGE_SHIFT, GFP_KERNEL))
					msm_obj->sgt = nsgt;
				else
					kfree(nsgt);
			}
			if (!msm_obj->sgt) {
				mutex_unlock(&msm_obj->lock);
				ret = -ENOMEM;
				break;
			}
			ret = kgsl_shim_map_fixed_iova(ctx->aspace->mmu, msm_obj->sgt, obj->size, args->value);
			if (!ret) {
				struct msm_gem_vma *vma, *found = NULL;
				list_for_each_entry(vma, &msm_obj->vmas, list) {
					if (vma->aspace == ctx->aspace) {
						found = vma;
						break;
					}
				}
				if (!found) {
					found = kzalloc(sizeof(*found), GFP_KERNEL);
					if (found) {
						found->aspace = ctx->aspace;
						list_add_tail(&found->list, &msm_obj->vmas);
					}
				}
				if (found) {
					found->iova = args->value;
					found->mapped = true;
				}
			}
			mutex_unlock(&msm_obj->lock);
			if (ret)
				pr_err("msm_shim: SET_IOVA fail ret=%d val=0x%llx size=%zu flags=0x%x\n",
				       ret, args->value, obj->size, msm_obj->flags);
			break;
		}
		case 0x06: /* MSM_INFO_SET_METADATA */
		case 0x07: /* MSM_INFO_GET_METADATA */
			ret = 0;
			break;
		default:
			pr_err("msm_shim: GEM_INFO unknown info=0x%x val=0x%llx\n", args->info, args->value);
			ret = -EINVAL;
			break;
		}
out_put_obj:
		drm_gem_object_put(obj);
		break;
	}
	case DRM_MSM_GEM_CPU_PREP: {
		struct drm_msm_gem_cpu_prep *args = data;
		struct drm_gem_object *obj = drm_gem_object_lookup(file, args->handle);
		ktime_t t = ktime_set(args->timeout.tv_sec, args->timeout.tv_nsec);

		ret = obj ? msm_gem_cpu_prep(obj, args->op, &t) : -ENOENT;
		if (obj)
			drm_gem_object_put(obj);
		break;
	}
	case DRM_MSM_GEM_CPU_FINI: {
		struct drm_msm_gem_cpu_fini *args = data;
		struct drm_gem_object *obj = drm_gem_object_lookup(file, args->handle);

		ret = obj ? msm_gem_cpu_fini(obj) : -ENOENT;
		if (obj)
			drm_gem_object_put(obj);
		break;
	}
	case DRM_MSM_GEM_SUBMIT:
		ret = msm_ioctl_gem_submit(shim_dev, data, file);
		break;
	case DRM_MSM_WAIT_FENCE: {
		struct drm_msm_wait_fence *args = data;
		ktime_t t = ktime_set(args->timeout.tv_sec, args->timeout.tv_nsec);
		struct msm_gpu_submitqueue *q = msm_submitqueue_get(fctx, args->queueid);

		ret = q ? msm_wait_fence(p->gpu->rb[q->prio]->fctx, args->fence, &t, true) : -ENOENT;
		if (q)
			msm_submitqueue_put(q);
		break;
	}
	case DRM_MSM_GEM_MADVISE: {
		struct drm_msm_gem_madvise *args = data;
		struct drm_gem_object *obj = drm_gem_object_lookup(file, args->handle);

		if (obj) {
			struct drm_device *orig_dev = obj->dev;
			mutex_lock(&shim_dev->struct_mutex);
			obj->dev = shim_dev;
			ret = msm_gem_madvise(obj, args->madv);
			obj->dev = orig_dev;
			mutex_unlock(&shim_dev->struct_mutex);
			if (ret >= 0) {
				args->retained = ret;
				ret = 0;
			}
			drm_gem_object_put(obj);
		} else {
			ret = -ENOENT;
		}
		break;
	}
	case DRM_MSM_SUBMITQUEUE_NEW: {
		struct drm_msm_submitqueue *args = data;
		ret = msm_submitqueue_create(shim_dev, fctx, args->prio, args->flags, &args->id);
		break;
	}
	case DRM_MSM_SUBMITQUEUE_CLOSE:
		ret = msm_submitqueue_remove(fctx, *(u32 *)data);
		break;
	case DRM_MSM_SUBMITQUEUE_QUERY:
		ret = msm_submitqueue_query(shim_dev, fctx, data);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	file->driver_priv = saved_fpriv;
	kref_put(&fctx->ref, shim_ctx_wrap_release);
	return ret;
}

static void shim_gem_free(struct drm_gem_object *obj)
{
	{
		static bool sgf_logged;
		if (!sgf_logged) { sgf_logged = true; LINDROID_LOG("shim_entry: first gem_free obj=%p size=%zu\n", obj, obj ? obj->size : 0); }
	}
	if (shim_priv && shim_dev) {
		struct msm_gem_object *mobj = to_msm_bo(obj);
		obj->dev = shim_dev;
		while (!list_empty(&mobj->vmas)) {
			struct msm_gem_vma *vma = list_first_entry(&mobj->vmas, struct msm_gem_vma, list);
			struct msm_gem_address_space *aspace = vma->aspace;
			msm_gem_unpin_iova(obj, aspace);
			if (!list_empty(&mobj->vmas) &&
			    list_first_entry(&mobj->vmas, struct msm_gem_vma, list) == vma)
				break;
		}
		{
			struct shim_bo_meta *m, *tmp;
			mutex_lock(&shim_meta_lock);
			list_for_each_entry_safe(m, tmp, &shim_meta_list, node) {
				if (m->obj == obj) {
					list_del(&m->node);
					kfree(m->data);
					kfree(m);
					break;
				}
			}
			mutex_unlock(&shim_meta_lock);
		}
		msm_gem_free_object(obj);
		return;
	}
	msm_gem_free_object(obj);
}

static struct drm_gem_object *shim_prime_import(struct drm_device *dev,
		struct dma_buf *dma_buf)
{
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;
	struct drm_gem_object *obj;

	{
		static bool spi_logged;
		if (!spi_logged) { spi_logged = true; LINDROID_LOG("shim_entry: first prime_import size=%zu\n", dma_buf ? dma_buf->size : 0); }
	}
	ensure_shim_priv(dev);
	if (!shim_dev || !shim_pdev)
		return ERR_PTR(-ENODEV);

	if (dma_buf->ops && dma_buf->ops->release == drm_gem_dmabuf_release) {
		obj = dma_buf->priv;
		if (obj && obj->dev == dev) {
			drm_gem_object_get(obj);
			return obj;
		}
	}

	dma_coerce_mask_and_coherent(&shim_pdev->dev, ~0ULL);
	attach = dma_buf_attach(dma_buf, &shim_pdev->dev);
	if (IS_ERR(attach))
		return ERR_CAST(attach);

	get_dma_buf(dma_buf);
	sgt = dma_buf_map_attachment(attach, DMA_BIDIRECTIONAL);
	if (IS_ERR(sgt)) {
		dma_buf_detach(dma_buf, attach);
		dma_buf_put(dma_buf);
		return ERR_CAST(sgt);
	}

	obj = msm_gem_prime_import_sg_table(shim_dev, attach, sgt);
	if (IS_ERR(obj)) {
		LINDROID_LOG("shim_prime_import: import_sg_table failed ret=%ld size=%zu\n", PTR_ERR(obj), dma_buf->size);
		dma_buf_unmap_attachment(attach, sgt, DMA_BIDIRECTIONAL);
		dma_buf_detach(dma_buf, attach);
		dma_buf_put(dma_buf);
		return obj;
	}
	obj->dev = dev;
	return obj;
}

static struct drm_gem_object *shim_prime_import_sg_table(struct drm_device *dev,
		struct dma_buf_attachment *attach, struct sg_table *sgt)
{
	struct drm_gem_object *obj;

	ensure_shim_priv(dev);
	obj = msm_gem_prime_import_sg_table(shim_dev ? shim_dev : dev, attach, sgt);
	if (!IS_ERR_OR_NULL(obj))
		obj->dev = dev;
	return obj;
}

static const struct vm_operations_struct shim_vm_ops = {
	.fault = msm_gem_fault,
	.open = drm_gem_vm_open,
	.close = drm_gem_vm_close,
};

static int shim_mmap_op(struct file *filp, struct vm_area_struct *vma)
{
	int ret = msm_gem_mmap(filp, vma);
	if (!ret)
		vma->vm_ops = &shim_vm_ops;
	return ret;
}

static int shim_prime_mmap_op(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
	int ret = msm_gem_prime_mmap(obj, vma);
	if (!ret)
		vma->vm_ops = &shim_vm_ops;
	return ret;
}

static const struct msm_kgsl_shim_ops kgsl_shim_ops = {
	.open = shim_open,
	.postclose = shim_postclose,
	.ioctl = shim_ioctl,
	.mmap = shim_mmap_op,
	.gem_free = shim_gem_free,
	.prime_export = drm_gem_prime_export,
	.prime_import = shim_prime_import,
	.prime_import_sg_table = shim_prime_import_sg_table,
	.prime_get_sg_table = msm_gem_prime_get_sg_table,
	.prime_vmap = msm_gem_prime_vmap,
	.prime_vunmap = msm_gem_prime_vunmap,
	.prime_mmap = shim_prime_mmap_op,
};

const struct msm_kgsl_shim_ops *msm_kgsl_shim_get_ops(void)
{
	return &kgsl_shim_ops;
}
EXPORT_SYMBOL(msm_kgsl_shim_get_ops);
