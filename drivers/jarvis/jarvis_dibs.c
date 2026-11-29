// SPDX-License-Identifier: GPL-2.0
/*
 * JARVIS AI Kernel Integration Driver - DIBS client
 *
 * Registers JARVIS as a DIBS (Direct Internal Buffer Sharing) client so the
 * AI daemon can register pre-allocated DMBs (Direct Memory Buffers) for
 * zero-copy transfer of large inference payloads.
 *
 * Usage model
 * -----------
 * 1. The AI daemon registers a DMB via JARVIS_IOC_DIBS_REG, providing its
 *    DIBS token and buffer length.  The driver stores it in a slot table and
 *    returns the slot index.
 *
 * 2. When a kernel caller wants to supply a large blob to the AI it can call
 *    jarvis_dibs_write_slot(slot, data, len) to DMA the data directly into
 *    the pre-registered DMB buffer, avoiding a user-copy.
 *
 * 3. The daemon reads from the DMB via its own memory-mapped view and signals
 *    completion back through the normal JARVIS_IOC_RESPOND path.
 *
 * Copyright (c) 2025 JARVISos Contributors
 */
#define pr_fmt(fmt) "jarvis-dibs: " fmt

#include <linux/module.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/dibs.h>
#include <linux/uaccess.h>

#include <uapi/linux/jarvis.h>
#include "jarvis_dibs.h"

#define JARVIS_DIBS_MAX_SLOTS   8
#define JARVIS_DIBS_MAX_LEN     (16U * 1024U * 1024U)

struct jarvis_dmb_slot {
	bool             used;
	struct dibs_dev *dev;
	struct dibs_dmb  dmb;
};

static struct jarvis_dmb_slot slots[JARVIS_DIBS_MAX_SLOTS];
static struct dibs_dev *active_dibs_dev;
static DEFINE_MUTEX(dibs_mutex);
static struct dibs_client jarvis_dibs_client;

static void release_slot_locked(int slot)
{
	struct dibs_dev *dev = slots[slot].dev;

	if (slots[slot].used && dev && slots[slot].dmb.cpu_addr &&
	    dev->ops && dev->ops->unregister_dmb) {
		dev->ops->unregister_dmb(dev, &slots[slot].dmb);
	}
	memset(&slots[slot], 0, sizeof(slots[slot]));
}

/* -----------------------------------------------------------------------
 * DIBS client callbacks
 * --------------------------------------------------------------------- */

static void jarvis_dibs_add_dev(struct dibs_dev *dibs)
{
	mutex_lock(&dibs_mutex);
	if (!active_dibs_dev)
		active_dibs_dev = dibs;
	mutex_unlock(&dibs_mutex);

	pr_debug("DIBS device added: fabric 0x%04x\n",
		 dibs->ops->get_fabric_id(dibs));
}

static void jarvis_dibs_del_dev(struct dibs_dev *dibs)
{
	int i;

	mutex_lock(&dibs_mutex);
	for (i = 0; i < JARVIS_DIBS_MAX_SLOTS; i++) {
		if (slots[i].used && slots[i].dev == dibs)
			release_slot_locked(i);
	}
	if (active_dibs_dev == dibs)
		active_dibs_dev = NULL;
	mutex_unlock(&dibs_mutex);

	pr_debug("DIBS device removed\n");
}

static const struct dibs_client_ops jarvis_dibs_ops = {
	.add_dev = jarvis_dibs_add_dev,
	.del_dev = jarvis_dibs_del_dev,
};

static struct dibs_client jarvis_dibs_client = {
	.name = "jarvis",
	.ops  = &jarvis_dibs_ops,
};

/* -----------------------------------------------------------------------
 * Slot management (called from jarvis_core.c ioctl handler)
 * --------------------------------------------------------------------- */

long jarvis_dibs_ioctl(unsigned int cmd, void __user *uarg)
{
	int rc = 0;

	switch (cmd) {

	case JARVIS_IOC_DIBS_REG: {
		struct jarvis_dibs_reg reg;
		int slot = -1;
		int i;

		if (copy_from_user(&reg, uarg, sizeof(reg)))
			return -EFAULT;
		if (reg.dmb_len == 0 || reg.dmb_len > JARVIS_DIBS_MAX_LEN)
			return -EINVAL;

		mutex_lock(&dibs_mutex);
		if (!active_dibs_dev || !active_dibs_dev->ops ||
		    !active_dibs_dev->ops->register_dmb) {
			mutex_unlock(&dibs_mutex);
			return -ENODEV;
		}

		for (i = 0; i < JARVIS_DIBS_MAX_SLOTS; i++) {
			if (!slots[i].used) {
				slot = i;
				break;
			}
		}
		if (slot < 0) {
			mutex_unlock(&dibs_mutex);
			return -ENOSPC;
		}

		memset(&slots[slot], 0, sizeof(slots[slot]));
		slots[slot].dmb.dmb_len = reg.dmb_len;
		slots[slot].dmb.rgid    = active_dibs_dev->gid;

		rc = active_dibs_dev->ops->register_dmb(active_dibs_dev,
							&slots[slot].dmb,
							&jarvis_dibs_client);
		if (rc) {
			memset(&slots[slot], 0, sizeof(slots[slot]));
			mutex_unlock(&dibs_mutex);
			return rc;
		}

		slots[slot].used = true;
		slots[slot].dev  = active_dibs_dev;
		reg.dmb_tok      = slots[slot].dmb.dmb_tok;
		reg.slot         = (u32)slot;
		mutex_unlock(&dibs_mutex);

		if (copy_to_user(uarg, &reg, sizeof(reg))) {
			mutex_lock(&dibs_mutex);
			if (slots[slot].used &&
			    slots[slot].dmb.dmb_tok == reg.dmb_tok)
				release_slot_locked(slot);
			mutex_unlock(&dibs_mutex);
			return -EFAULT;
		}

		pr_debug("registered DMB tok=%llu len=%u → slot %d\n",
			 (unsigned long long)reg.dmb_tok, reg.dmb_len, slot);
		break;
	}

	case JARVIS_IOC_DIBS_UNREG: {
		__u32 slot;

		if (copy_from_user(&slot, uarg, sizeof(slot)))
			return -EFAULT;

		if (slot >= JARVIS_DIBS_MAX_SLOTS)
			return -EINVAL;

		mutex_lock(&dibs_mutex);
		if (!slots[slot].used) {
			mutex_unlock(&dibs_mutex);
			return -ENOENT;
		}
		release_slot_locked(slot);
		mutex_unlock(&dibs_mutex);

		pr_debug("unregistered slot %u\n", slot);
		break;
	}

	default:
		rc = -ENOTTY;
	}

	return rc;
}

/**
 * jarvis_dibs_write_slot - copy data into a pre-registered DMB (zero-copy path)
 * @slot:  slot index returned by JARVIS_IOC_DIBS_REG
 * @data:  source kernel buffer
 * @len:   bytes to copy (must be ≤ slot dmb_len)
 *
 * Returns 0 on success, negative error code on failure.
 * Sleeps on dibs_mutex; do not call from atomic context.
 */
int jarvis_dibs_write_slot(unsigned int slot, const void *data, u32 len)
{
	int rc = 0;

	if (slot >= JARVIS_DIBS_MAX_SLOTS || !data || len == 0)
		return -EINVAL;

	mutex_lock(&dibs_mutex);
	if (!slots[slot].used) {
		rc = -ENOENT;
	} else if (!slots[slot].dmb.cpu_addr) {
		rc = -ENXIO;
	} else if (len > slots[slot].dmb.dmb_len) {
		rc = -ENOSPC;
	} else {
		memcpy(slots[slot].dmb.cpu_addr, data, len);
	}
	mutex_unlock(&dibs_mutex);

	return rc;
}
EXPORT_SYMBOL_GPL(jarvis_dibs_write_slot);

void jarvis_dibs_release_all(void)
{
	int i;

	mutex_lock(&dibs_mutex);
	for (i = 0; i < JARVIS_DIBS_MAX_SLOTS; i++) {
		if (slots[i].used)
			release_slot_locked(i);
	}
	mutex_unlock(&dibs_mutex);
}

/* -----------------------------------------------------------------------
 * Init / exit
 * --------------------------------------------------------------------- */

int jarvis_dibs_init(void)
{
	int rc;

	mutex_lock(&dibs_mutex);
	memset(slots, 0, sizeof(slots));
	active_dibs_dev = NULL;
	mutex_unlock(&dibs_mutex);

	rc = dibs_register_client(&jarvis_dibs_client);
	if (rc) {
		pr_err("failed to register as DIBS client: %d\n", rc);
		return rc;
	}

	pr_info("registered as DIBS client (max %d slots)\n",
		JARVIS_DIBS_MAX_SLOTS);
	return 0;
}

void jarvis_dibs_exit(void)
{
	jarvis_dibs_release_all();
	dibs_unregister_client(&jarvis_dibs_client);
	mutex_lock(&dibs_mutex);
	active_dibs_dev = NULL;
	mutex_unlock(&dibs_mutex);
	pr_info("unregistered DIBS client\n");
}
