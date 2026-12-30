/*
 * Copyright (c) 2018, LG Eletronics. All rights reserved.
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 */

#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/spinlock.h>

#include "lge_vfps.h"

#define VFPS_NATIVE 60

static DEFINE_SPINLOCK(vfps_lock);
static atomic64_t frames = ATOMIC64_INIT(0);
static unsigned int target_fps = VFPS_NATIVE;
static unsigned int bucket;
static unsigned long skipped;

/* Called with the primary encoder's spinlock held. */
bool lge_vfps_check_internal(void)
{
	unsigned long flags;
	bool skip = false;

	if (READ_ONCE(target_fps) == VFPS_NATIVE)
		return false;

	spin_lock_irqsave(&vfps_lock, flags);
	bucket += target_fps;
	if (bucket >= VFPS_NATIVE) {
		bucket -= VFPS_NATIVE;
	} else {
		skipped++;
		skip = true;
	}
	spin_unlock_irqrestore(&vfps_lock, flags);
	return skip;
}

/* Count real commits instead of keeping a pointer to a DRM encoder. */
void lge_vfps_frame(void)
{
	atomic64_inc(&frames);
}

static ssize_t vfps_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	unsigned long flags, count;
	unsigned int fps, phase;
	bool enabled;

	spin_lock_irqsave(&vfps_lock, flags);
	fps = target_fps;
	phase = bucket;
	count = skipped;
	spin_unlock_irqrestore(&vfps_lock, flags);

	enabled = fps < VFPS_NATIVE;
	return scnprintf(buf, PAGE_SIZE,
		"enable=%d\nweight=%u\nvalue=%u\nbucket=%u\ncount=%lu\n",
		enabled, enabled ? 1U << 16 : 0,
		enabled ? (VFPS_NATIVE << 16) / fps : 0,
		enabled ? (phase << 16) / fps : 0, count);
}

static ssize_t vfps_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t size)
{
	unsigned long flags;
	unsigned int fps;
	int ret;

	ret = kstrtouint(buf, 10, &fps);
	if (ret)
		return ret;
	if (!fps || fps >= VFPS_NATIVE)
		fps = VFPS_NATIVE;

	spin_lock_irqsave(&vfps_lock, flags);
	if (fps != target_fps) {
		WRITE_ONCE(target_fps, fps);
		/* Deliver the first vblank after a rate change. */
		bucket = VFPS_NATIVE - fps;
	}
	if (fps == VFPS_NATIVE)
		skipped = 0;
	spin_unlock_irqrestore(&vfps_lock, flags);
	return size;
}

static ssize_t vfps_ratio_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%u %u\n", READ_ONCE(target_fps),
			 VFPS_NATIVE);
}

static ssize_t vfps_fcnt_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%lld\n", atomic64_xchg(&frames, 0));
}

static DEVICE_ATTR(vfps, 0644, vfps_show, vfps_store);
static DEVICE_ATTR(vfps_ratio, 0444, vfps_ratio_show, NULL);
static DEVICE_ATTR(vfps_fcnt, 0444, vfps_fcnt_show, NULL);

static struct attribute *vfps_fs_attrs[] = {
	&dev_attr_vfps.attr,
	&dev_attr_vfps_ratio.attr,
	&dev_attr_vfps_fcnt.attr,
	NULL,
};

static struct attribute_group vfps_fs_attrs_group = {
	.attrs = vfps_fs_attrs,
};

int lge_vfps_init(void)
{
	struct class *cn;
	struct device *dev;
	int ret;

	ret = lge_prm_get_class_node(&cn);
	if (ret)
		return ret;
	dev = device_create(cn, NULL, 0, NULL, "vfps");
	if (IS_ERR(dev))
		return PTR_ERR(dev);
	ret = sysfs_create_group(&dev->kobj, &vfps_fs_attrs_group);
	if (ret)
		device_unregister(dev);
	return ret;
}
