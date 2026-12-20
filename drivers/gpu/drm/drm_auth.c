extern int lindroid_trace_delay_ms;
extern int lindroid_debug_log;
#define LINDROID_LOG(fmt, ...) do { if (unlikely(lindroid_debug_log)) pr_emerg(fmt, ##__VA_ARGS__); } while (0)
#define LINDROID_DELAY() do { if (unlikely(lindroid_trace_delay_ms > 0)) msleep(lindroid_trace_delay_ms); } while (0)
#include <linux/delay.h>
/*
 * Created: Tue Feb  2 08:37:54 1999 by faith@valinux.com
 *
 * Copyright 1999 Precision Insight, Inc., Cedar Park, Texas.
 * Copyright 2000 VA Linux Systems, Inc., Sunnyvale, California.
 * All Rights Reserved.
 *
 * Author Rickard E. (Rik) Faith <faith@valinux.com>
 * Author Gareth Hughes <gareth@valinux.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * VA LINUX SYSTEMS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

#include <linux/slab.h>
#include <linux/workqueue.h>

#include <drm/drm_auth.h>
#include <drm/drm_crtc.h>
#include <drm/drm_atomic.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_lease.h>
#include <drm/drm_print.h>

#include "drm_internal.h"
#include "drm_legacy.h"

/**
 * DOC: master and authentication
 *
 * &struct drm_master is used to track groups of clients with open
 * primary/legacy device nodes. For every &struct drm_file which has had at
 * least once successfully became the device master (either through the
 * SET_MASTER IOCTL, or implicitly through opening the primary device node when
 * no one else is the current master that time) there exists one &drm_master.
 * This is noted in &drm_file.is_master. All other clients have just a pointer
 * to the &drm_master they are associated with.
 *
 * In addition only one &drm_master can be the current master for a &drm_device.
 * It can be switched through the DROP_MASTER and SET_MASTER IOCTL, or
 * implicitly through closing/openeing the primary device node. See also
 * drm_is_current_master().
 *
 * Clients can authenticate against the current master (if it matches their own)
 * using the GETMAGIC and AUTHMAGIC IOCTLs. Together with exchanging masters,
 * this allows controlled access to the device for an entire group of mutually
 * trusted clients.
 */

static int lindroid_card0_master;
static struct drm_master *saved_card0_master;
static struct drm_device *saved_card0_dev;
static struct drm_device *lindroid_card0_dev;
static void (*lindroid_handoff_cb)(struct drm_device *dev);
static bool lindroid_kwin_active;

void drm_lindroid_mark_kwin_active(void)
{
	lindroid_kwin_active = true;
}
EXPORT_SYMBOL(drm_lindroid_mark_kwin_active);

void drm_lindroid_trigger_handoff_reset(struct drm_device *dev)
{
	if (!lindroid_kwin_active && lindroid_handoff_cb && dev)
		lindroid_handoff_cb(dev);
}

void drm_lindroid_register_handoff_cb(struct drm_device *dev,
				      void (*cb)(struct drm_device *dev))
{
	lindroid_card0_dev = dev;
	lindroid_handoff_cb = cb;
}
EXPORT_SYMBOL(drm_lindroid_register_handoff_cb);

static void drm_lindroid_restore_saved_master(struct drm_device *dev)
{
	if (dev && dev == saved_card0_dev && saved_card0_master && !dev->master) {
		dev->master = saved_card0_master;
		saved_card0_master = NULL;
		LINDROID_LOG("drm_auth: restore_saved_master restored dev->master=%p\n", dev->master);
	}
}

static DECLARE_WAIT_QUEUE_HEAD(lindroid_handoff_wq);
static atomic_t lindroid_handoff_draining = ATOMIC_INIT(0);

bool drm_lindroid_is_msm_card0(struct drm_device *dev);
void drm_lindroid_wait_handoff_ready(struct drm_device *dev)
{
	if (drm_lindroid_is_msm_card0(dev))
		wait_event_interruptible(lindroid_handoff_wq, !atomic_read(&lindroid_handoff_draining));
}
EXPORT_SYMBOL(drm_lindroid_wait_handoff_ready);

static void (*lindroid_drain_threads_cb)(struct drm_device *dev);

void drm_lindroid_register_drain_cb(void (*cb)(struct drm_device *dev))
{
	lindroid_drain_threads_cb = cb;
}
EXPORT_SYMBOL(drm_lindroid_register_drain_cb);

static void drm_lindroid_drain_card0_commits(struct drm_device *dev)
{
	struct drm_crtc *crtc;
	if (!dev)
		return;
	drm_for_each_crtc(crtc, dev) {
		struct drm_crtc_commit *commit = NULL;
		spin_lock(&crtc->commit_lock);
		if (!list_empty(&crtc->commit_list)) {
			commit = list_last_entry(&crtc->commit_list, struct drm_crtc_commit, commit_entry);
			drm_crtc_commit_get(commit);
		}
		spin_unlock(&crtc->commit_lock);
		if (commit) {
			wait_for_completion_timeout(&commit->hw_done, HZ);
			wait_for_completion_timeout(&commit->flip_done, HZ);
			drm_crtc_commit_put(commit);
		}
	}
	if (lindroid_drain_threads_cb)
		lindroid_drain_threads_cb(dev);
}

static int lindroid_card0_master_set(const char *val, const struct kernel_param *kp)
{
	int prev = lindroid_card0_master;
	int next = 0;
	int ret;

	ret = kstrtoint(val, 0, &next);
	if (ret)
		return ret;

	atomic_set(&lindroid_handoff_draining, 1);
	LINDROID_LOG("drm_auth: master_set prev=%d next=%d dev=%p\n", prev, next, lindroid_card0_dev);

	if (prev == 0 && next != 0) {
		lindroid_kwin_active = false;
		if (lindroid_card0_dev) {
			/* Drain all active SurfaceFlinger commits to completion BEFORE flipping ownership */
			drm_lindroid_drain_card0_commits(lindroid_card0_dev);
			mutex_lock(&lindroid_card0_dev->master_mutex);
			if (lindroid_card0_dev->master && !saved_card0_master) {
				saved_card0_master = drm_master_get(lindroid_card0_dev->master);
				saved_card0_dev = lindroid_card0_dev;
			}
			mutex_unlock(&lindroid_card0_dev->master_mutex);
			if (lindroid_handoff_cb)
				lindroid_handoff_cb(lindroid_card0_dev);
		}
		smp_wmb();
		lindroid_card0_master = next;
		LINDROID_LOG("drm_auth: handoff 0->1 complete saved_master=%p\n", saved_card0_master);
	} else if (prev != 0 && next == 0) {
		if (saved_card0_dev) {
			drm_lindroid_drain_card0_commits(saved_card0_dev);
			if (lindroid_handoff_cb)
				lindroid_handoff_cb(saved_card0_dev);
		}
		smp_wmb();
		lindroid_card0_master = 0;
		if (saved_card0_dev) {
			mutex_lock(&saved_card0_dev->master_mutex);
			if (saved_card0_master) {
				if (saved_card0_dev->master)
					drm_master_put(&saved_card0_dev->master);
				saved_card0_dev->master = saved_card0_master;
				saved_card0_master = NULL;
			}
			mutex_unlock(&saved_card0_dev->master_mutex);
		}
		LINDROID_LOG("drm_auth: handoff 1->0 complete dev->master=%p\n", saved_card0_dev ? saved_card0_dev->master : NULL);
	} else {
		lindroid_card0_master = next;
	}

	atomic_set(&lindroid_handoff_draining, 0);
	wake_up_all(&lindroid_handoff_wq);
	return 0;
}

static const struct kernel_param_ops lindroid_card0_master_ops = {
	.set = lindroid_card0_master_set,
	.get = param_get_int,
};

module_param_cb(lindroid_card0_master, &lindroid_card0_master_ops, &lindroid_card0_master, 0664);
MODULE_PARM_DESC(lindroid_card0_master, "0=Android HWC owns card0 DRM master, 1=Container owns card0 DRM master");

int lindroid_trace_delay_ms = 0;
EXPORT_SYMBOL(lindroid_trace_delay_ms);
module_param(lindroid_trace_delay_ms, int, 0664);
MODULE_PARM_DESC(lindroid_trace_delay_ms, "Delay in ms for Lindroid DRM/KGSL trace breadcrumbs (0=off)");

int lindroid_debug_log = 0;
EXPORT_SYMBOL(lindroid_debug_log);
module_param(lindroid_debug_log, int, 0664);
MODULE_PARM_DESC(lindroid_debug_log, "Enable verbose Lindroid DRM/KGSL trace logs (0=off, 1=on)");

bool drm_lindroid_is_msm_card0(struct drm_device *dev)
{
	return dev && dev->driver && dev->driver->name &&
	       (!strcmp(dev->driver->name, "msm") || !strcmp(dev->driver->name, "msm_drm"));
}
EXPORT_SYMBOL(drm_lindroid_is_msm_card0);

bool drm_lindroid_container_owns_card0(struct drm_device *dev)
{
	return lindroid_card0_master != 0 && drm_lindroid_is_msm_card0(dev);
}
EXPORT_SYMBOL(drm_lindroid_container_owns_card0);

bool drm_lindroid_in_container(void)
{
	return task_active_pid_ns(current) != &init_pid_ns;
}
EXPORT_SYMBOL(drm_lindroid_in_container);

int drm_getmagic(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
	struct drm_auth *auth = data;
	int ret = 0;

	drm_lindroid_wait_handoff_ready(dev);
	mutex_lock(&dev->master_mutex);
	if (!file_priv->magic) {
		ret = idr_alloc(&file_priv->master->magic_map, file_priv,
				1, 0, GFP_KERNEL);
		if (ret >= 0)
			file_priv->magic = ret;
	}
	auth->magic = file_priv->magic;
	mutex_unlock(&dev->master_mutex);

	DRM_DEBUG("%u\n", auth->magic);

	return ret < 0 ? ret : 0;
}

int drm_authmagic(struct drm_device *dev, void *data,
		  struct drm_file *file_priv)
{
	struct drm_auth *auth = data;
	struct drm_file *file;

	DRM_DEBUG("%u\n", auth->magic);

	mutex_lock(&dev->master_mutex);
	file = idr_find(&file_priv->master->magic_map, auth->magic);
	if (file) {
		file->authenticated = 1;
		idr_replace(&file_priv->master->magic_map, NULL, auth->magic);
	} else if (drm_lindroid_is_msm_card0(dev) && drm_lindroid_in_container()) {
		file_priv->authenticated = 1;
		mutex_unlock(&dev->master_mutex);
		return 0;
	}
	mutex_unlock(&dev->master_mutex);

	return file ? 0 : -EINVAL;
}

struct drm_master *drm_master_create(struct drm_device *dev)
{
	struct drm_master *master;

	master = kzalloc(sizeof(*master), GFP_KERNEL);
	if (!master)
		return NULL;

	kref_init(&master->refcount);
	drm_master_legacy_init(master);
	idr_init(&master->magic_map);
	master->dev = dev;

	/* initialize the tree of output resource lessees */
	INIT_LIST_HEAD(&master->lessees);
	INIT_LIST_HEAD(&master->lessee_list);
	idr_init(&master->leases);
	idr_init(&master->lessee_idr);

	return master;
}

static void drm_set_master(struct drm_device *dev, struct drm_file *fpriv,
			   bool new_master)
{
	dev->master = drm_master_get(fpriv->master);
	if (dev->driver->master_set)
		dev->driver->master_set(dev, fpriv, new_master);

	fpriv->was_master = true;
}

static int drm_new_set_master(struct drm_device *dev, struct drm_file *fpriv)
{
	struct drm_master *old_master;

	lockdep_assert_held_once(&dev->master_mutex);

	WARN_ON(fpriv->is_master);
	old_master = fpriv->master;
	fpriv->master = drm_master_create(dev);
	if (!fpriv->master) {
		fpriv->master = old_master;
		return -ENOMEM;
	}

	fpriv->is_master = 1;
	fpriv->authenticated = 1;

	drm_set_master(dev, fpriv, true);

	if (old_master)
		drm_master_put(&old_master);

	return 0;
}

/*
 * In the olden days the SET/DROP_MASTER ioctls used to return EACCES when
 * CAP_SYS_ADMIN was not set. This was used to prevent rogue applications
 * from becoming master and/or failing to release it.
 *
 * At the same time, the first client (for a given VT) is _always_ master.
 * Thus in order for the ioctls to succeed, one had to _explicitly_ run the
 * application as root or flip the setuid bit.
 *
 * If the CAP_SYS_ADMIN was missing, no other client could become master...
 * EVER :-( Leading to a) the graphics session dying badly or b) a completely
 * locked session.
 *
 *
 * As some point systemd-logind was introduced to orchestrate and delegate
 * master as applicable. It does so by opening the fd and passing it to users
 * while in itself logind a) does the set/drop master per users' request and
 * b)  * implicitly drops master on VT switch.
 *
 * Even though logind looks like the future, there are a few issues:
 *  - some platforms don't have equivalent (Android, CrOS, some BSDs) so
 * root is required _solely_ for SET/DROP MASTER.
 *  - applications may not be updated to use it,
 *  - any client which fails to drop master* can DoS the application using
 * logind, to a varying degree.
 *
 * * Either due missing CAP_SYS_ADMIN or simply not calling DROP_MASTER.
 *
 *
 * Here we implement the next best thing:
 *  - ensure the logind style of fd passing works unchanged, and
 *  - allow a client to drop/set master, iff it is/was master at a given point
 * in time.
 *
 * Note: DROP_MASTER cannot be free for all, as an arbitrator user could:
 *  - DoS/crash the arbitrator - details would be implementation specific
 *  - open the node, become master implicitly and cause issues
 *
 * As a result this fixes the following when using root-less build w/o logind
 * - startx
 * - weston
 * - various compositors based on wlroots
 */
static int
drm_master_check_perm(struct drm_device *dev, struct drm_file *file_priv)
{
	if (drm_lindroid_container_owns_card0(dev) && drm_lindroid_in_container())
		return 0;

	if (file_priv->pid == task_pid(current) && file_priv->was_master)
		return 0;

	if (!capable(CAP_SYS_ADMIN))
		return -EACCES;

	return 0;
}

int drm_setmaster_ioctl(struct drm_device *dev, void *data,
			struct drm_file *file_priv)
{
	int ret;

	mutex_lock(&dev->master_mutex);

	ret = drm_master_check_perm(dev, file_priv);
	if (ret)
		goto out_unlock;

	if (drm_is_current_master(file_priv))
		goto out_unlock;

	if (dev->master) {
		if (drm_lindroid_is_msm_card0(dev) &&
		    ((drm_lindroid_container_owns_card0(dev) && drm_lindroid_in_container()) ||
		     (!drm_lindroid_container_owns_card0(dev) && !drm_lindroid_in_container()))) {
			if (!saved_card0_master) {
				saved_card0_master = drm_master_get(dev->master);
				saved_card0_dev = dev;
			}
			LINDROID_LOG("drm_auth: setmaster_ioctl swapping master pid=%d in_cont=%d saved=%p\n", current->pid, drm_lindroid_in_container(), saved_card0_master);
			drm_master_put(&dev->master);
		} else {
			ret = -EBUSY;
			goto out_unlock;
		}
	}

	if (!file_priv->master) {
		ret = -EINVAL;
		goto out_unlock;
	}

	if (!file_priv->is_master) {
		ret = drm_new_set_master(dev, file_priv);
		goto out_unlock;
	}

	if (file_priv->master->lessor != NULL) {
		DRM_DEBUG_LEASE("Attempt to set lessee %d as master\n", file_priv->master->lessee_id);
		ret = -EINVAL;
		goto out_unlock;
	}

	drm_set_master(dev, file_priv, false);
out_unlock:
	mutex_unlock(&dev->master_mutex);
	return ret;
}

static void drm_drop_master(struct drm_device *dev,
			    struct drm_file *fpriv)
{
	if (dev->driver->master_drop)
		dev->driver->master_drop(dev, fpriv);
	drm_master_put(&dev->master);
	drm_lindroid_restore_saved_master(dev);
}

int drm_dropmaster_ioctl(struct drm_device *dev, void *data,
			 struct drm_file *file_priv)
{
	int ret;

	mutex_lock(&dev->master_mutex);

	ret = drm_master_check_perm(dev, file_priv);
	if (ret)
		goto out_unlock;

	if (!drm_is_current_master(file_priv)) {
		ret = -EINVAL;
		goto out_unlock;
	}

	if (!dev->master) {
		ret = -EINVAL;
		goto out_unlock;
	}

	if (file_priv->master->lessor != NULL) {
		DRM_DEBUG_LEASE("Attempt to drop lessee %d as master\n", file_priv->master->lessee_id);
		ret = -EINVAL;
		goto out_unlock;
	}

	drm_drop_master(dev, file_priv);
out_unlock:
	mutex_unlock(&dev->master_mutex);
	return ret;
}

int drm_master_open(struct drm_file *file_priv)
{
	struct drm_device *dev = file_priv->minor->dev;
	int ret = 0;

	/* if there is no current master make this fd it, but do not create
	 * any master object for render clients */
	mutex_lock(&dev->master_mutex);
	if (!dev->master) {
		ret = drm_new_set_master(dev, file_priv);
	} else if (drm_lindroid_container_owns_card0(dev) && drm_lindroid_in_container()) {
		lindroid_card0_dev = dev;
		if (!saved_card0_master) {
			saved_card0_master = drm_master_get(dev->master);
			saved_card0_dev = dev;
		}
		drm_master_put(&dev->master);
		ret = drm_new_set_master(dev, file_priv);
	} else if (drm_lindroid_is_msm_card0(dev)) {
		lindroid_card0_dev = dev;
		file_priv->authenticated = 1;
		file_priv->master = drm_master_create(dev);
		if (!file_priv->master)
			ret = -ENOMEM;
	} else {
		file_priv->master = drm_master_get(dev->master);
	}
	mutex_unlock(&dev->master_mutex);

	return ret;
}

void drm_master_release(struct drm_file *file_priv)
{
	struct drm_device *dev = file_priv->minor->dev;
	struct drm_master *master;

	mutex_lock(&dev->master_mutex);
	master = file_priv->master;
	if (file_priv->magic)
		idr_remove(&file_priv->master->magic_map, file_priv->magic);

	if (!drm_is_current_master(file_priv))
		goto out;

	drm_legacy_lock_master_cleanup(dev, master);

	if (dev->master == file_priv->master)
		drm_drop_master(dev, file_priv);
out:
	if (drm_core_check_feature(dev, DRIVER_MODESET) && file_priv->is_master) {
		/* Revoke any leases held by this or lessees, but only if
		 * this is the "real" master
		 */
		drm_lease_revoke(master);
	}

	/* drop the master reference held by the file priv */
	if (file_priv->master)
		drm_master_put(&file_priv->master);
	mutex_unlock(&dev->master_mutex);
}

/**
 * drm_is_current_master - checks whether @priv is the current master
 * @fpriv: DRM file private
 *
 * Checks whether @fpriv is current master on its device. This decides whether a
 * client is allowed to run DRM_MASTER IOCTLs.
 *
 * Most of the modern IOCTL which require DRM_MASTER are for kernel modesetting
 * - the current master is assumed to own the non-shareable display hardware.
 */
bool drm_is_current_master(struct drm_file *fpriv)
{
	return fpriv->is_master && drm_lease_owner(fpriv->master) == fpriv->minor->dev->master;
}
EXPORT_SYMBOL(drm_is_current_master);

/**
 * drm_master_get - reference a master pointer
 * @master: &struct drm_master
 *
 * Increments the reference count of @master and returns a pointer to @master.
 */
struct drm_master *drm_master_get(struct drm_master *master)
{
	kref_get(&master->refcount);
	return master;
}
EXPORT_SYMBOL(drm_master_get);

static void drm_master_destroy(struct kref *kref)
{
	struct drm_master *master = container_of(kref, struct drm_master, refcount);
	struct drm_device *dev = master->dev;

	if (drm_core_check_feature(dev, DRIVER_MODESET))
		drm_lease_destroy(master);

	drm_legacy_master_rmmaps(dev, master);

	idr_destroy(&master->magic_map);
	idr_destroy(&master->leases);
	idr_destroy(&master->lessee_idr);

	kfree(master->unique);
	kfree(master);
}

/**
 * drm_master_put - unreference and clear a master pointer
 * @master: pointer to a pointer of &struct drm_master
 *
 * This decrements the &drm_master behind @master and sets it to NULL.
 */
void drm_master_put(struct drm_master **master)
{
	kref_put(&(*master)->refcount, drm_master_destroy);
	*master = NULL;
}
EXPORT_SYMBOL(drm_master_put);

/* Used by drm_client and drm_fb_helper */
bool drm_master_internal_acquire(struct drm_device *dev)
{
	mutex_lock(&dev->master_mutex);
	if (dev->master) {
		mutex_unlock(&dev->master_mutex);
		return false;
	}

	return true;
}
EXPORT_SYMBOL(drm_master_internal_acquire);

/* Used by drm_client and drm_fb_helper */
void drm_master_internal_release(struct drm_device *dev)
{
	mutex_unlock(&dev->master_mutex);
}
EXPORT_SYMBOL(drm_master_internal_release);
