extern int lindroid_trace_delay_ms;
extern int lindroid_debug_log;
#define LINDROID_LOG(fmt, ...) do { if (unlikely(lindroid_debug_log)) pr_emerg(fmt, ##__VA_ARGS__); } while (0)
#define LINDROID_DELAY() do { if (unlikely(lindroid_trace_delay_ms > 0)) msleep(lindroid_trace_delay_ms); } while (0)
#include <linux/types.h>
extern bool drm_lindroid_in_container(void);
#include <linux/delay.h>
static const struct msm_mmu_funcs kgsl_shim_mmu_funcs;
// SPDX-License-Identifier: GPL-2.0-only
#include <linux/msm_kgsl_shim.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <uapi/linux/msm_kgsl.h>

#include "msm_drv.h"
#include "msm_fence.h"
#include "msm_gem.h"
#include "msm_gpu.h"
#include "msm_mmu.h"

static const struct kgsl_shim_backend_ops *kgsl_backend;

void kgsl_shim_register_backend(const struct kgsl_shim_backend_ops *ops)
{
	kgsl_backend = ops;
}
EXPORT_SYMBOL(kgsl_shim_register_backend);

const struct kgsl_shim_backend_ops *kgsl_shim_get_backend(void)
{
	return kgsl_backend;
}
EXPORT_SYMBOL(kgsl_shim_get_backend);

struct kgsl_shim_map_entry {
	struct list_head node;
	u64 iova;
	u64 gpuaddr;
};

struct kgsl_shim_mmu {
	struct msm_mmu base;
	void *kgsl_priv;
	spinlock_t lock;
	struct list_head maps;
};

struct adreno_kgsl_gpu {
	struct msm_gpu base;
	void *kgsl_priv;
	u32 ctxt_id;
	u32 chipid;
	u64 gmem_size;
	u64 gmem_base;
};

u64 kgsl_shim_lookup_gpuaddr(struct msm_gpu *gpu, u64 iova)
{
	struct kgsl_shim_mmu *kmmu;
	struct kgsl_shim_map_entry *me;
	u64 gpuaddr = 0;

	if (!gpu || !gpu->aspace || !gpu->aspace->mmu)
		return 0;
	kmmu = container_of(gpu->aspace->mmu, struct kgsl_shim_mmu, base);
	spin_lock(&kmmu->lock);
	list_for_each_entry(me, &kmmu->maps, node) {
		if (me->iova == iova || me->gpuaddr == iova) {
			gpuaddr = me->gpuaddr;
			break;
		}
	}
	spin_unlock(&kmmu->lock);
	return gpuaddr;
}

u64 kgsl_shim_aspace_gpuaddr(struct msm_mmu *mmu, u64 iova)
{
	struct kgsl_shim_mmu *kmmu;
	struct kgsl_shim_map_entry *me;
	u64 gpuaddr = 0;

	if (!mmu || mmu->funcs != &kgsl_shim_mmu_funcs)
		return 0;
	kmmu = container_of(mmu, struct kgsl_shim_mmu, base);
	spin_lock(&kmmu->lock);
	list_for_each_entry(me, &kmmu->maps, node) {
		if (me->iova == iova || me->gpuaddr == iova) {
			gpuaddr = me->gpuaddr;
			break;
		}
	}
	spin_unlock(&kmmu->lock);
	return gpuaddr;
}

static int kgsl_shim_mmu_map(struct msm_mmu *mmu, uint64_t iova,
			     struct sg_table *sgt, size_t len, int prot)
{
	struct kgsl_shim_mmu *kmmu = container_of(mmu, struct kgsl_shim_mmu, base);
	struct kgsl_shim_map_entry *me;
	u64 gpuaddr = 0;
	int ret;

	if (kgsl_shim_aspace_gpuaddr(mmu, iova) == iova)
		return 0;
	ret = kgsl_backend->map_sgt(kmmu->kgsl_priv, sgt, len, &gpuaddr);
	if (!ret) {
		me = kmalloc(sizeof(*me), GFP_KERNEL);
		if (!me) {
			kgsl_backend->unmap_gpuaddr(kmmu->kgsl_priv, gpuaddr);
			return -ENOMEM;
		}
		me->iova = iova;
		me->gpuaddr = gpuaddr;
		spin_lock(&kmmu->lock);
		list_add(&me->node, &kmmu->maps);
		spin_unlock(&kmmu->lock);
	}
	return ret;
}

static int kgsl_shim_mmu_unmap(struct msm_mmu *mmu, uint64_t iova, size_t len)
{
	struct kgsl_shim_mmu *kmmu = container_of(mmu, struct kgsl_shim_mmu, base);
	struct kgsl_shim_map_entry *me, *tmp;
	u64 gpuaddr = 0;

	spin_lock(&kmmu->lock);
	list_for_each_entry_safe(me, tmp, &kmmu->maps, node) {
		if (me->iova == iova || me->gpuaddr == iova) {
			gpuaddr = me->gpuaddr;
			list_del(&me->node);
			kfree(me);
			break;
		}
	}
	spin_unlock(&kmmu->lock);
	if (gpuaddr)
		kgsl_backend->unmap_gpuaddr(kmmu->kgsl_priv, gpuaddr);
	return 0;
}

static void kgsl_shim_mmu_destroy(struct msm_mmu *mmu)
{
	struct kgsl_shim_mmu *kmmu = container_of(mmu, struct kgsl_shim_mmu, base);
	struct kgsl_shim_map_entry *me, *tmp;

	spin_lock(&kmmu->lock);
	list_for_each_entry_safe(me, tmp, &kmmu->maps, node) {
		u64 gaddr = me->gpuaddr;
		list_del(&me->node);
		kfree(me);
		spin_unlock(&kmmu->lock);
		if (kmmu->kgsl_priv && kgsl_backend && kgsl_backend->unmap_gpuaddr && gaddr)
			kgsl_backend->unmap_gpuaddr(kmmu->kgsl_priv, gaddr);
		spin_lock(&kmmu->lock);
	}
	spin_unlock(&kmmu->lock);
	if (kmmu->kgsl_priv && kgsl_backend && kgsl_backend->close_priv)
		kgsl_backend->close_priv(kmmu->kgsl_priv);
	kfree(kmmu);
}

int kgsl_shim_map_fixed_iova(struct msm_mmu *mmu, struct sg_table *sgt, size_t len, u64 req_gpuaddr)
{
	struct kgsl_shim_mmu *kmmu;
	struct kgsl_shim_map_entry *me;
	int ret;

	if (!mmu || mmu->funcs != &kgsl_shim_mmu_funcs || !kgsl_backend || !kgsl_backend->map_sgt_at)
		return -EINVAL;
	kmmu = container_of(mmu, struct kgsl_shim_mmu, base);
	ret = kgsl_backend->map_sgt_at(kmmu->kgsl_priv, sgt, len, req_gpuaddr);
	if (!ret) {
		me = kmalloc(sizeof(*me), GFP_KERNEL);
		if (me) {
			me->iova = req_gpuaddr;
			me->gpuaddr = req_gpuaddr;
			spin_lock(&kmmu->lock);
			list_add(&me->node, &kmmu->maps);
			spin_unlock(&kmmu->lock);
		}
	}
	return ret;
}

void *kgsl_shim_mmu_get_priv(struct msm_mmu *mmu)
{
	struct kgsl_shim_mmu *kmmu;

	if (!mmu || mmu->funcs != &kgsl_shim_mmu_funcs)
		return NULL;
	kmmu = container_of(mmu, struct kgsl_shim_mmu, base);
	return kmmu->kgsl_priv;
}

struct msm_gem_address_space *kgsl_shim_create_ctx_aspace(struct msm_gpu *gpu, void *ctx_priv)
{
	struct kgsl_shim_mmu *kmmu;
	struct msm_gem_address_space *aspace;

	if (!gpu || !gpu->pdev || !ctx_priv)
		return NULL;
	kmmu = kzalloc(sizeof(*kmmu), GFP_KERNEL);
	if (!kmmu)
		return NULL;
	kmmu->kgsl_priv = ctx_priv;
	spin_lock_init(&kmmu->lock);
	INIT_LIST_HEAD(&kmmu->maps);
	msm_mmu_init(&kmmu->base, &gpu->pdev->dev, &kgsl_shim_mmu_funcs, MSM_MMU_IOMMU);
	aspace = msm_gem_address_space_create(&kmmu->base, "kgsl-ctx-aspace",
					  0x10000000ULL, 0x100000000ULL);
	if (IS_ERR_OR_NULL(aspace)) {
		kfree(kmmu);
		return NULL;
	}
	return aspace;
}

static const struct msm_mmu_funcs kgsl_shim_mmu_funcs = {
	.map = kgsl_shim_mmu_map,
	.unmap = kgsl_shim_mmu_unmap,
	.destroy = kgsl_shim_mmu_destroy,
};

static int adreno_kgsl_get_param(struct msm_gpu *gpu, uint32_t param, uint64_t *value)
{
	struct adreno_kgsl_gpu *kgpu = container_of(gpu, struct adreno_kgsl_gpu, base);
	u64 alwayson = 0;

	switch (param) {
	case MSM_PARAM_GPU_ID:
	case MSM_PARAM_CHIP_ID:
		*value = kgpu->chipid;
		return 0;
	case MSM_PARAM_GMEM_SIZE:
		*value = kgpu->gmem_size;
		return 0;
	case MSM_PARAM_GMEM_BASE:
		*value = kgpu->gmem_base;
		return 0;
	case MSM_PARAM_NR_RINGS:
		*value = 1;
		return 0;
	case MSM_PARAM_MAX_FREQ: {
		u64 mf = 0;
		kgsl_backend->get_hwinfo(kgpu->kgsl_priv, NULL, NULL, NULL, NULL, &mf, NULL);
		*value = mf;
		return 0;
	}
	case MSM_PARAM_TIMESTAMP:
		kgsl_backend->get_hwinfo(kgpu->kgsl_priv, NULL, NULL, NULL, &alwayson, NULL, NULL);
		*value = alwayson;
		return 0;
	case MSM_PARAM_PP_PGTABLE:
		*value = 1;
		return 0;
	case MSM_PARAM_VA_START: {
		u64 vs = 0, vsz = 0;
		if (!kgsl_backend->get_va_range)
			return -EINVAL;
		kgsl_backend->get_va_range(kgpu->kgsl_priv, &vs, &vsz);
		*value = vs;
		return 0;
	}
	case MSM_PARAM_VA_SIZE: {
		u64 vs = 0, vsz = 0;
		if (!kgsl_backend->get_va_range)
			return -EINVAL;
		kgsl_backend->get_va_range(kgpu->kgsl_priv, &vs, &vsz);
		*value = vsz;
		return 0;
	}
	case MSM_PARAM_FAULTS: {
		u32 flt = 0;
		kgsl_backend->get_hwinfo(kgpu->kgsl_priv, NULL, NULL, NULL, NULL, NULL, &flt);
		*value = flt;
		return 0;
	}
	case 0x10: /* MSM_PARAM_HIGHEST_BANK_BIT */
		*value = 15;
		return 0;
	case 0x11: /* MSM_PARAM_RAYTRACING */
		*value = 0;
		return 0;
	default:
		return -EINVAL;
	}
}

static int adreno_kgsl_hw_init(struct msm_gpu *gpu)
{
	return 0;
}

static void adreno_kgsl_submit(struct msm_gpu *gpu, struct msm_gem_submit *submit)
{
	struct adreno_kgsl_gpu *kgpu = container_of(gpu, struct adreno_kgsl_gpu, base);
	struct kgsl_shim_ib *ibs;
	u32 i, ncmds = 0;
	bool trace_ag = drm_lindroid_in_container();

	if (trace_ag) {
		LINDROID_LOG("adreno_kgsl: 1 submit enter nr_cmds=%u\n", submit->nr_cmds);
		}

	if (!kgpu->kgsl_priv || !submit->nr_cmds)
		goto complete;

	ibs = kcalloc(submit->nr_cmds, sizeof(*ibs), GFP_KERNEL);
	if (!ibs)
		goto complete;

	for (i = 0; i < submit->nr_cmds; i++) {
		struct msm_gem_object *bo;
		u64 bo_size;
		u64 bo_iova;
		u64 base_gpuaddr;
		u64 cmd_iova;

		/* Only top-level command buffers (MSM_SUBMIT_CMD_BUF) are queued as IB1s;
		 * IB_TARGET_BUF is already invoked via CP_INDIRECT_BUFFER inside IB1.
		 */
		if (submit->cmd[i].type != MSM_SUBMIT_CMD_BUF &&
		    submit->cmd[i].type != MSM_SUBMIT_CMD_CTX_RESTORE_BUF)
			continue;

		bo = submit->bos[submit->cmd[i].idx].obj;
		bo_size = bo ? bo->base.size : 0;
		bo_iova = submit->bos[submit->cmd[i].idx].iova;
		base_gpuaddr = (submit->queue && submit->queue->ctx && submit->queue->ctx->aspace) ?
			kgsl_shim_aspace_gpuaddr(submit->queue->ctx->aspace->mmu, bo_iova) : 0;
		cmd_iova = submit->cmd[i].iova;

		if (!base_gpuaddr)
			base_gpuaddr = kgsl_shim_lookup_gpuaddr(gpu, bo_iova);
		if (!base_gpuaddr)
			base_gpuaddr = bo_iova;
		if (base_gpuaddr && bo_size &&
		    cmd_iova >= base_gpuaddr && cmd_iova < base_gpuaddr + bo_size)
			ibs[ncmds].gpuaddr = cmd_iova;
		else
			ibs[ncmds].gpuaddr = base_gpuaddr + (cmd_iova - bo_iova);
		ibs[ncmds].size = submit->cmd[i].size * 4;
		ibs[ncmds].flags = KGSL_CMDLIST_IB;
		ncmds++;
	}

	{
		void *sub_priv = (submit->aspace && submit->aspace->mmu) ?
				 kgsl_shim_mmu_get_priv(submit->aspace->mmu) : NULL;
		u32 ctxt_id = (submit->queue && submit->queue->ctx && submit->queue->ctx->seqno) ?
			      (u32)submit->queue->ctx->seqno : kgpu->ctxt_id;
		if (!sub_priv)
			sub_priv = kgpu->kgsl_priv;
		if (trace_ag) {
			LINDROID_LOG("adreno_kgsl: 2 calling submit_ibs ncmds=%u ctxt=%u\n", ncmds, ctxt_id);
				}
		if (ncmds)
			kgsl_backend->submit_ibs(sub_priv, ctxt_id, ibs, ncmds, KGSL_CMDBATCH_END_OF_FRAME);
		if (trace_ag) {
			LINDROID_LOG("adreno_kgsl: 3 after submit_ibs\n"); LINDROID_DELAY();
				}
	}
	kfree(ibs);

complete:
	if (submit->ring->memptrs)
		submit->ring->memptrs->fence = submit->seqno;
	if (submit->fence)
		msm_update_fence(submit->ring->fctx, submit->fence->seqno);
	list_del_init(&submit->node);
	for (i = 0; i < submit->nr_bos; i++) {
		struct msm_gem_object *msm_obj = submit->bos[i].obj;
		if (msm_obj)
			msm_gem_active_put(&msm_obj->base);
	}
}

static void adreno_kgsl_recover(struct msm_gpu *gpu)
{
	del_timer(&gpu->hangcheck_timer);
	msm_gpu_retire(gpu);
}

static unsigned long adreno_kgsl_gpu_busy(struct msm_gpu *gpu)
{
	struct adreno_kgsl_gpu *kgpu = container_of(gpu, struct adreno_kgsl_gpu, base);

	if (kgsl_backend && kgsl_backend->get_gpu_busy && kgpu->kgsl_priv)
		return kgsl_backend->get_gpu_busy(kgpu->kgsl_priv);
	return 0;
}

static struct msm_ringbuffer *adreno_kgsl_active_ring(struct msm_gpu *gpu)
{
	return gpu->rb[0];
}

static void adreno_kgsl_destroy(struct msm_gpu *gpu)
{
	struct adreno_kgsl_gpu *kgpu = container_of(gpu, struct adreno_kgsl_gpu, base);

	msm_gpu_cleanup(gpu);
	if (kgpu->kgsl_priv)
		kgsl_backend->close_priv(kgpu->kgsl_priv);
	kfree(kgpu);
}

static const struct msm_gpu_funcs adreno_kgsl_funcs = {
	.get_param = adreno_kgsl_get_param,
	.hw_init = adreno_kgsl_hw_init,
	.submit = adreno_kgsl_submit,
	.recover = adreno_kgsl_recover,
	.gpu_busy = adreno_kgsl_gpu_busy,
	.active_ring = adreno_kgsl_active_ring,
	.destroy = adreno_kgsl_destroy,
};

struct msm_gpu *adreno_kgsl_gpu_create(struct drm_device *drm, struct platform_device *pdev)
{
	struct adreno_kgsl_gpu *kgpu;
	struct kgsl_shim_mmu *kmmu;
	void *priv;
	int i, ret;

	if (!kgsl_backend)
		return ERR_PTR(-EPROBE_DEFER);
	priv = kgsl_backend->open_priv();
	if (IS_ERR(priv))
		return ERR_CAST(priv);

	kgpu = kzalloc(sizeof(*kgpu), GFP_KERNEL);
	if (!kgpu) {
		kgsl_backend->close_priv(priv);
		return ERR_PTR(-ENOMEM);
	}

	kgpu->kgsl_priv = priv;
	kgsl_backend->get_hwinfo(priv, &kgpu->chipid, &kgpu->gmem_size, &kgpu->gmem_base, NULL, NULL, NULL);

	ret = kgsl_backend->drawctxt_create(priv,
					KGSL_CONTEXT_TYPE_VK |
					KGSL_CONTEXT_NO_GMEM_ALLOC |
					KGSL_CONTEXT_PREAMBLE |
					0,
					&kgpu->ctxt_id);
	if (ret) {
		adreno_kgsl_destroy(&kgpu->base);
		return ERR_PTR(ret);
	}

	kgpu->base.dev = drm;
	kgpu->base.pdev = pdev;
	kgpu->base.funcs = &adreno_kgsl_funcs;
	kgpu->base.name = "adreno-kgsl";
	kgpu->base.nr_rings = 1;
	INIT_LIST_HEAD(&kgpu->base.active_list);
	spin_lock_init(&kgpu->base.perf_lock);
	{
		extern void msm_gpu_init_works(struct msm_gpu *gpu);
		msm_gpu_init_works(&kgpu->base);
	}

	kmmu = kzalloc(sizeof(*kmmu), GFP_KERNEL);
	if (!kmmu) {
		adreno_kgsl_destroy(&kgpu->base);
		return ERR_PTR(-ENOMEM);
	}
	kmmu->kgsl_priv = priv;
	spin_lock_init(&kmmu->lock);
	INIT_LIST_HEAD(&kmmu->maps);
	msm_mmu_init(&kmmu->base, &pdev->dev, &kgsl_shim_mmu_funcs, MSM_MMU_IOMMU);
	kgpu->base.aspace = msm_gem_address_space_create(&kmmu->base, "kgsl-aspace",
							 0x10000000ULL, 0x100000000ULL);
	if (!IS_ERR_OR_NULL(kgpu->base.aspace))
		msm_gem_address_space_get(kgpu->base.aspace);

	{
		void *memptrs = kzalloc(sizeof(struct msm_rbmemptrs), GFP_KERNEL);
		if (memptrs)
			kgpu->base.rb[0] = msm_ringbuffer_new(&kgpu->base, 0, memptrs, 0);
		if (IS_ERR_OR_NULL(kgpu->base.rb[0])) {
			pr_err("adreno_kgsl: msm_ringbuffer_new failed\n");
			kgpu->base.rb[0] = NULL;
			kfree(memptrs);
			adreno_kgsl_destroy(&kgpu->base);
			return ERR_PTR(-ENOMEM);
		}
	}
	for (i = 0; i < ARRAY_SIZE(kgpu->base.rb); i++)
		if (!kgpu->base.rb[i])
			kgpu->base.rb[i] = kgpu->base.rb[0];

	return &kgpu->base;
}

u32 adreno_kgsl_create_file_ctxt(struct msm_gpu *gpu, void *ctx_priv)
{
	struct adreno_kgsl_gpu *kgpu;
	void *priv = ctx_priv;
	u32 ctxt_id = 0;

	if (!gpu || !kgsl_backend || !kgsl_backend->drawctxt_create)
		return 0;
	kgpu = container_of(gpu, struct adreno_kgsl_gpu, base);
	if (!priv)
		priv = kgpu->kgsl_priv;
	if (!kgsl_backend->drawctxt_create(priv,
					   KGSL_CONTEXT_TYPE_VK |
					   KGSL_CONTEXT_NO_GMEM_ALLOC |
					   KGSL_CONTEXT_PREAMBLE |
					   0,
					   &ctxt_id))
		return ctxt_id;
	return 0;
}

void adreno_kgsl_destroy_file_ctxt(struct msm_gpu *gpu, void *ctx_priv, u32 ctxt_id)
{
	struct adreno_kgsl_gpu *kgpu;
	void *priv = ctx_priv;

	if (!gpu || !ctxt_id || !kgsl_backend || !kgsl_backend->drawctxt_destroy)
		return;
	kgpu = container_of(gpu, struct adreno_kgsl_gpu, base);
	if (!priv)
		priv = kgpu->kgsl_priv;
	if (priv != kgpu->kgsl_priv || ctxt_id != kgpu->ctxt_id)
		kgsl_backend->drawctxt_destroy(priv, ctxt_id);
}
