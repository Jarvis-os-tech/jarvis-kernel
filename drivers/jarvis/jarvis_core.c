// SPDX-License-Identifier: GPL-2.0
/*
 * JARVIS AI Kernel Integration Driver - Core
 *
 * Exposes /dev/jarvis as a misc character device.  Kernel subsystems enqueue
 * structured queries via jarvis_post_query(); the AI daemon reads them with
 * read(), posts responses with JARVIS_IOC_RESPOND, and polls for new work
 * with poll()/select().
 *
 * Ring buffer layout
 * ------------------
 * We maintain two KFIFO ring buffers (lockless on the hot path):
 *   query_fifo  — kernel writers, single daemon reader
 *   pending_ids — parallel queue of query IDs that have been read out but
 *                 not yet answered (for response matching)
 *
 * Security
 * --------
 * Members of the jarvis group may open /dev/jarvis (O_RDWR); access is
 * enforced by udev device ownership (GROUP=jarvis MODE=0660) so no
 * capability is required at the VFS layer.
 * Kernel-internal callers use jarvis_post_query() directly.
 *
 * Copyright (c) 2025 JARVISos Contributors
 */
#define pr_fmt(fmt) "jarvis: " fmt

#include <linux/module.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/poll.h>
#include <linux/kfifo.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/atomic.h>
#include <linux/ktime.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/sysfs.h>
#include <linux/device.h>
#include <linux/vmalloc.h>

#include <linux/jarvis.h>
#include <uapi/linux/jarvis.h>
#include "jarvis_dibs.h"
#include "jarvis_sysmon.h"
#include "jarvis_policy.h"
#include "jarvis_keys.h"

/* Internal query slot stored in the ring buffer */
struct jarvis_qslot {
	struct jarvis_query q;
};

/* Response waiting for a caller blocked on jarvis_query_sync() */
struct jarvis_pending {
	u64 id;
	struct completion done;
	struct jarvis_response *resp; /* allocated by RESPOND, freed by waiter */
	int err;
	struct list_head node;
};

/* -----------------------------------------------------------------------
 * Driver-wide state
 * --------------------------------------------------------------------- */

#define QUERY_FIFO_SIZE   32   /* max outstanding kernel→AI queries */

/* One KFIFO entry = one full jarvis_qslot (copy-based, simple, safe) */
DEFINE_KFIFO(query_fifo, struct jarvis_qslot, QUERY_FIFO_SIZE);

static DECLARE_WAIT_QUEUE_HEAD(query_wq);
static DEFINE_SPINLOCK(fifo_lock);

/* AI daemon file state — concurrent opens permitted, one active broker fd */
static DEFINE_MUTEX(daemon_lock);
static struct file *daemon_filp;
static bool daemon_connected;

/* Daemon-reported state */
static atomic_t jarvis_state    = ATOMIC_INIT(JARVIS_STATE_OFFLINE);
static atomic_t jarvis_provider = ATOMIC_INIT(JARVIS_PROVIDER_NONE);
static char     jarvis_model[JARVIS_MODEL_NAME_LEN];
static DEFINE_SPINLOCK(model_lock);

/* Pending responses (kernel callers blocked waiting for AI reply) */
static LIST_HEAD(pending_list);
static DEFINE_SPINLOCK(pending_lock);

/* Monotonically increasing query ID */
static atomic64_t next_query_id = ATOMIC64_INIT(1);

static const char *jarvis_provider_name(u32 provider)
{
	switch (provider) {
	case JARVIS_PROVIDER_NONE:          return "none";
	case JARVIS_PROVIDER_OLLAMA:        return "ollama";
	case JARVIS_PROVIDER_CLAUDE:        return "claude";
	case JARVIS_PROVIDER_OPENAI:        return "openai";
	case JARVIS_PROVIDER_OPENAI_COMPAT: return "openai_compat";
	default:                            return "unknown";
	}
}

static int jarvis_claim_daemon(struct file *filp, bool require_write)
{
	bool newly_connected = false;

	if (require_write && !(filp->f_mode & FMODE_WRITE))
		return -EACCES;

	if (READ_ONCE(daemon_filp) == filp)
		return 0;

	mutex_lock(&daemon_lock);
	if (daemon_filp && daemon_filp != filp) {
		mutex_unlock(&daemon_lock);
		return -EBUSY;
	}
	if (daemon_filp != filp) {
		daemon_filp = filp;
		WRITE_ONCE(daemon_connected, true);
		if (atomic_read(&jarvis_state) == JARVIS_STATE_OFFLINE)
			atomic_set(&jarvis_state, JARVIS_STATE_IDLE);
		newly_connected = true;
	}
	mutex_unlock(&daemon_lock);

	if (newly_connected)
		pr_info("AI daemon connected\n");
	return 0;
}

static void jarvis_abort_pending(int err)
{
	struct jarvis_pending *pend, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&pending_lock, flags);
	list_for_each_entry_safe(pend, tmp, &pending_list, node) {
		list_del_init(&pend->node);
		pend->err = err;
		complete(&pend->done);
	}
	spin_unlock_irqrestore(&pending_lock, flags);
}

/* -----------------------------------------------------------------------
 * Public kernel API
 * --------------------------------------------------------------------- */

/**
 * jarvis_post_query - submit a query to the AI daemon (fire-and-forget)
 * @type:  one of enum jarvis_query_type
 * @data:  query payload (NUL-terminated string or binary blob)
 * @len:   number of bytes in @data (must be ≤ JARVIS_MAX_QUERY_LEN)
 *
 * Returns 0 on success, -ENODEV if no daemon is connected, -ENOSPC if the
 * ring buffer is full, -EINVAL on bad arguments.
 *
 * Safe to call from interrupt context (uses spin_lock_irqsave internally).
 */
int jarvis_post_query(enum jarvis_query_type type, const void *data, u32 len)
{
	struct jarvis_qslot *slot;
	unsigned long flags;
	int rc;

	if (!data || len == 0 || len > JARVIS_MAX_QUERY_LEN)
		return -EINVAL;

	if (!READ_ONCE(daemon_connected))
		return -ENODEV;

	/* Heap-allocated: jarvis_qslot is too large (~4 KiB) for the stack. */
	slot = kzalloc(sizeof(*slot), GFP_ATOMIC);
	if (!slot)
		return -ENOMEM;

	slot->q.id        = atomic64_fetch_add(1, &next_query_id);
	slot->q.type      = type;
	slot->q.len       = len;
	slot->q.timestamp = ktime_get_ns();
	memcpy(slot->q.data, data, len);

	spin_lock_irqsave(&fifo_lock, flags);
	rc = kfifo_in(&query_fifo, slot, 1) ? 0 : -ENOSPC;
	spin_unlock_irqrestore(&fifo_lock, flags);

	if (!rc)
		wake_up_interruptible(&query_wq);

	kfree(slot);
	return rc;
}
EXPORT_SYMBOL_GPL(jarvis_post_query);

/**
 * jarvis_query_sync - submit a query and block until the AI replies
 * @type:    query type
 * @data:    payload
 * @len:     payload length
 * @resp:    output — filled with the AI response on success
 * @timeout: wait timeout in jiffies (0 = wait forever)
 *
 * Returns 0 on success, -ETIME on timeout, or a negative error code.
 * Must NOT be called from interrupt context.
 */
int jarvis_query_sync(enum jarvis_query_type type, const void *data, u32 len,
		      struct jarvis_response *resp, unsigned long timeout)
{
	struct jarvis_pending *pend;
	struct jarvis_response *kresp = NULL;
	struct jarvis_qslot *slot;
	unsigned long flags;
	long rem;
	int rc;

	if (!data || len == 0 || len > JARVIS_MAX_QUERY_LEN || !resp)
		return -EINVAL;

	if (!READ_ONCE(daemon_connected))
		return -ENODEV;

	pend = kzalloc(sizeof(*pend), GFP_KERNEL);
	if (!pend)
		return -ENOMEM;

	/* Heap-allocated: jarvis_qslot is ~4 KiB, too large for the kernel stack. */
	slot = kzalloc(sizeof(*slot), GFP_KERNEL);
	if (!slot) {
		kfree(pend);
		return -ENOMEM;
	}

	init_completion(&pend->done);
	INIT_LIST_HEAD(&pend->node);
	pend->id = atomic64_fetch_add(1, &next_query_id);

	slot->q.id        = pend->id;
	slot->q.type      = type;
	slot->q.len       = len;
	slot->q.timestamp = ktime_get_ns();
	memcpy(slot->q.data, data, len);

	spin_lock_irqsave(&pending_lock, flags);
	if (!READ_ONCE(daemon_connected)) {
		spin_unlock_irqrestore(&pending_lock, flags);
		kfree(slot);
		kfree(pend);
		return -ENODEV;
	}
	list_add_tail(&pend->node, &pending_list);
	spin_unlock_irqrestore(&pending_lock, flags);

	spin_lock_irqsave(&fifo_lock, flags);
	rc = kfifo_in(&query_fifo, slot, 1) ? 0 : -ENOSPC;
	spin_unlock_irqrestore(&fifo_lock, flags);
	kfree(slot);

	if (rc) {
		spin_lock_irqsave(&pending_lock, flags);
		if (!list_empty(&pend->node))
			list_del_init(&pend->node);
		kresp = pend->resp;
		pend->resp = NULL;
		spin_unlock_irqrestore(&pending_lock, flags);
		kvfree(kresp);
		kfree(pend);
		return rc;
	}

	wake_up_interruptible(&query_wq);

	if (timeout)
		rem = wait_for_completion_interruptible_timeout(&pend->done, timeout);
	else
		rem = wait_for_completion_interruptible(&pend->done);

	spin_lock_irqsave(&pending_lock, flags);
	if (!list_empty(&pend->node)) {
		list_del_init(&pend->node);
		rc = (rem < 0) ? (int)rem : -ETIME;
	} else if (pend->err) {
		rc = pend->err;
	} else if (pend->resp) {
		rc = 0;
	} else {
		rc = -EIO;
	}
	kresp = pend->resp;
	pend->resp = NULL;
	spin_unlock_irqrestore(&pending_lock, flags);

	if (rc == 0 && kresp) {
		resp->id     = kresp->id;
		resp->status = kresp->status;
		resp->flags  = kresp->flags;
		resp->len    = min_t(u32, kresp->len, JARVIS_MAX_RESP_LEN);
		if (resp->len)
			memcpy(resp->data, kresp->data, resp->len);
		if (resp->len < JARVIS_MAX_RESP_LEN)
			memset(resp->data + resp->len, 0,
			       JARVIS_MAX_RESP_LEN - resp->len);
	}

	kvfree(kresp);
	kfree(pend);
	return rc;
}
EXPORT_SYMBOL_GPL(jarvis_query_sync);

/* -----------------------------------------------------------------------
 * File operations
 * --------------------------------------------------------------------- */

static int jarvis_open(struct inode *inode, struct file *filp)
{
	/*
	 * Concurrent opens are permitted for telemetry (STATUS, SYSMON) and
	 * policy checks; exclusive daemon ownership is claimed lazily on
	 * read()/poll() or daemon-control ioctls.
	 */
	return 0;
}

static int jarvis_release(struct inode *inode, struct file *filp)
{
	unsigned long flags;
	bool was_daemon = false;

	mutex_lock(&daemon_lock);
	if (daemon_filp == filp) {
		daemon_filp = NULL;
		WRITE_ONCE(daemon_connected, false);
		atomic_set(&jarvis_state, JARVIS_STATE_OFFLINE);
		was_daemon = true;
	}
	mutex_unlock(&daemon_lock);

	if (!was_daemon)
		return 0;

	spin_lock_irqsave(&fifo_lock, flags);
	kfifo_reset(&query_fifo);
	spin_unlock_irqrestore(&fifo_lock, flags);

	jarvis_abort_pending(-ENODEV);
	jarvis_dibs_release_all();

	pr_info("AI daemon disconnected\n");
	return 0;
}

/*
 * read() — the daemon pulls one query at a time.
 * Blocks until a query is available (or O_NONBLOCK returns -EAGAIN).
 */
static ssize_t jarvis_read(struct file *filp, char __user *ubuf,
			   size_t count, loff_t *pos)
{
	struct jarvis_qslot *slot;
	unsigned long flags;
	unsigned int copied;
	bool have_data;
	ssize_t ret;

	if (count < sizeof(slot->q))
		return -EINVAL;

	ret = jarvis_claim_daemon(filp, false);
	if (ret)
		return ret;

	for (;;) {
		spin_lock_irqsave(&fifo_lock, flags);
		have_data = !kfifo_is_empty(&query_fifo);
		spin_unlock_irqrestore(&fifo_lock, flags);

		if (have_data)
			break;
		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;

		ret = wait_event_interruptible(query_wq, ({
			bool empty;
			spin_lock_irqsave(&fifo_lock, flags);
			empty = kfifo_is_empty(&query_fifo);
			spin_unlock_irqrestore(&fifo_lock, flags);
			!empty;
		}));
		if (ret)
			return ret;
	}

	/* Heap-allocated only after queue has data (~4 KiB). */
	slot = kmalloc(sizeof(*slot), GFP_KERNEL);
	if (!slot)
		return -ENOMEM;

	spin_lock_irqsave(&fifo_lock, flags);
	copied = kfifo_get(&query_fifo, slot);
	spin_unlock_irqrestore(&fifo_lock, flags);

	if (!copied)
		ret = -EAGAIN;
	else if (copy_to_user(ubuf, &slot->q, sizeof(slot->q)))
		ret = -EFAULT;
	else
		ret = sizeof(slot->q);

	kfree(slot);
	return ret;
}

static __poll_t jarvis_poll(struct file *filp, poll_table *wait)
{
	unsigned long flags;
	bool have_data;

	if (READ_ONCE(daemon_filp) && READ_ONCE(daemon_filp) != filp)
		return EPOLLERR | EPOLLHUP;

	poll_wait(filp, &query_wq, wait);

	spin_lock_irqsave(&fifo_lock, flags);
	have_data = !kfifo_is_empty(&query_fifo);
	spin_unlock_irqrestore(&fifo_lock, flags);

	return have_data ? (EPOLLIN | EPOLLRDNORM) : 0;
}

static long jarvis_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	void __user *uarg = (void __user *)arg;
	unsigned long flags;
	int rc = 0;

	switch (cmd) {

	case JARVIS_IOC_STATUS: {
		struct jarvis_status st = {};
		st.state    = atomic_read(&jarvis_state);
		st.provider = atomic_read(&jarvis_provider);
		strscpy(st.provider_name, jarvis_provider_name(st.provider),
			sizeof(st.provider_name));
		spin_lock_irqsave(&fifo_lock, flags);
		st.pending_queries = kfifo_len(&query_fifo);
		spin_unlock_irqrestore(&fifo_lock, flags);
		spin_lock_irqsave(&model_lock, flags);
		strscpy(st.model_name, jarvis_model, sizeof(st.model_name));
		st.model_loaded = (jarvis_model[0] != '\0') ? 1 : 0;
		spin_unlock_irqrestore(&model_lock, flags);
		if (copy_to_user(uarg, &st, sizeof(st)))
			return -EFAULT;
		break;
	}

	case JARVIS_IOC_SET_STATE: {
		__u32 state;
		rc = jarvis_claim_daemon(filp, true);
		if (rc)
			return rc;
		if (copy_from_user(&state, uarg, sizeof(state)))
			return -EFAULT;
		if (state > JARVIS_STATE_ERROR)
			return -EINVAL;
		atomic_set(&jarvis_state, state);
		pr_debug("daemon state → %u\n", state);
		break;
	}

	case JARVIS_IOC_SET_MODEL: {
		char name[JARVIS_MODEL_NAME_LEN] = {};
		bool changed;

		rc = jarvis_claim_daemon(filp, true);
		if (rc)
			return rc;
		if (copy_from_user(name, uarg, sizeof(name) - 1))
			return -EFAULT;
		spin_lock_irqsave(&model_lock, flags);
		changed = (strcmp(jarvis_model, name) != 0);
		if (changed)
			strscpy(jarvis_model, name, sizeof(jarvis_model));
		spin_unlock_irqrestore(&model_lock, flags);
		if (changed)
			pr_debug("AI model: %s\n", name);
		break;
	}

	case JARVIS_IOC_RESPOND: {
		struct jarvis_respond_ioc ioc;
		struct jarvis_response *resp;
		struct jarvis_pending *pend;
		size_t alloc_sz;
		bool found = false;

		rc = jarvis_claim_daemon(filp, true);
		if (rc)
			return rc;
		if (copy_from_user(&ioc, uarg, sizeof(ioc)))
			return -EFAULT;
		if (ioc.len > JARVIS_MAX_RESP_LEN)
			return -EINVAL;

		alloc_sz = offsetof(struct jarvis_response, data) + ioc.len;
		resp = kvzalloc(alloc_sz, GFP_KERNEL);
		if (!resp)
			return -ENOMEM;

		resp->id     = ioc.id;
		resp->status = ioc.status;
		resp->flags  = ioc.flags;
		resp->len    = ioc.len;

		if (ioc.len && copy_from_user(resp->data,
					      (void __user *)(uintptr_t)ioc.data_ptr,
					      ioc.len)) {
			kvfree(resp);
			return -EFAULT;
		}

		spin_lock_irqsave(&pending_lock, flags);
		list_for_each_entry(pend, &pending_list, node) {
			if (pend->id == resp->id) {
				pend->resp = resp;
				pend->err  = 0;
				list_del_init(&pend->node);
				complete(&pend->done);
				found = true;
				break;
			}
		}
		spin_unlock_irqrestore(&pending_lock, flags);

		if (!found) {
			pr_debug("response for unknown query id %llu\n",
				 (unsigned long long)resp->id);
			kvfree(resp);
		}
		break;
	}

	case JARVIS_IOC_FLUSH: {
		rc = jarvis_claim_daemon(filp, true);
		if (rc)
			return rc;
		spin_lock_irqsave(&fifo_lock, flags);
		kfifo_reset(&query_fifo);
		spin_unlock_irqrestore(&fifo_lock, flags);
		jarvis_abort_pending(-ECONNRESET);
		pr_debug("query queue flushed\n");
		break;
	}

	case JARVIS_IOC_SET_PROVIDER: {
		__u32 provider;
		rc = jarvis_claim_daemon(filp, true);
		if (rc)
			return rc;
		if (copy_from_user(&provider, uarg, sizeof(provider)))
			return -EFAULT;
		if (provider > JARVIS_PROVIDER_OPENAI_COMPAT)
			return -EINVAL;
		/* stored alongside state for sysfs/status reporting */
		atomic_set(&jarvis_provider, provider);
		pr_debug("LLM provider → %u\n", provider);
		break;
	}

	/* Sysmon ioctl */
	case JARVIS_IOC_SYSMON: {
		struct jarvis_sysmon sm;
		jarvis_sysmon_sample(&sm);
		if (copy_to_user(uarg, &sm, sizeof(sm)))
			return -EFAULT;
		break;
	}

	/* Policy ioctls */
	case JARVIS_IOC_POLICY_ADD:
	case JARVIS_IOC_POLICY_DEL:
	case JARVIS_IOC_POLICY_CHECK:
	case JARVIS_IOC_POLICY_RESET:
		rc = jarvis_policy_ioctl(cmd, uarg);
		break;

	/* Key ioctls */
	case JARVIS_IOC_KEY_STORE:
	case JARVIS_IOC_KEY_GET:
	case JARVIS_IOC_KEY_DEL:
		rc = jarvis_keys_ioctl(cmd, uarg);
		break;

	/* DIBS ioctls */
	case JARVIS_IOC_DIBS_REG:
	case JARVIS_IOC_DIBS_UNREG:
		rc = jarvis_claim_daemon(filp, true);
		if (rc)
			return rc;
		rc = jarvis_dibs_ioctl(cmd, uarg);
		break;

	default:
		return -ENOTTY;
	}

	return rc;
}

/* -----------------------------------------------------------------------
 * sysfs attributes
 * --------------------------------------------------------------------- */
#if defined(CONFIG_JARVIS_SYSFS_METRICS) || defined(CONFIG_JARVIS_SYSMON)

static ssize_t state_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	static const char * const names[] = {
		[JARVIS_STATE_OFFLINE]    = "offline",
		[JARVIS_STATE_IDLE]       = "idle",
		[JARVIS_STATE_PROCESSING] = "processing",
		[JARVIS_STATE_ERROR]      = "error",
	};
	unsigned int s = atomic_read(&jarvis_state);
	if (s >= ARRAY_SIZE(names) || !names[s])
		return sysfs_emit(buf, "unknown\n");
	return sysfs_emit(buf, "%s\n", names[s]);
}
static DEVICE_ATTR_RO(state);

static ssize_t model_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	unsigned long flags;
	char name[JARVIS_MODEL_NAME_LEN];

	spin_lock_irqsave(&model_lock, flags);
	strscpy(name, jarvis_model, sizeof(name));
	spin_unlock_irqrestore(&model_lock, flags);

	return sysfs_emit(buf, "%s\n", name[0] ? name : "(none)");
}
static DEVICE_ATTR_RO(model);

static ssize_t pending_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	unsigned long flags;
	unsigned int n;

	spin_lock_irqsave(&fifo_lock, flags);
	n = kfifo_len(&query_fifo);
	spin_unlock_irqrestore(&fifo_lock, flags);

	return sysfs_emit(buf, "%u\n", n);
}
static DEVICE_ATTR_RO(pending);

static struct attribute *jarvis_dev_attrs[] = {
	&dev_attr_state.attr,
	&dev_attr_model.attr,
	&dev_attr_pending.attr,
	NULL,
};
ATTRIBUTE_GROUPS(jarvis_dev);

#endif /* CONFIG_JARVIS_SYSFS_METRICS || CONFIG_JARVIS_SYSMON */

/* -----------------------------------------------------------------------
 * Misc device registration
 * --------------------------------------------------------------------- */

static const struct file_operations jarvis_fops = {
	.owner          = THIS_MODULE,
	.open           = jarvis_open,
	.release        = jarvis_release,
	.read           = jarvis_read,
	.poll           = jarvis_poll,
	.unlocked_ioctl = jarvis_ioctl,
	.compat_ioctl   = jarvis_ioctl,
};

static struct miscdevice jarvis_misc = {
	.minor  = MISC_DYNAMIC_MINOR,
	.name   = "jarvis",
	.fops   = &jarvis_fops,
	.mode   = 0600,
#if defined(CONFIG_JARVIS_SYSFS_METRICS) || defined(CONFIG_JARVIS_SYSMON)
	.groups = jarvis_dev_groups,
#endif
};

/* -----------------------------------------------------------------------
 * Module init / exit
 * --------------------------------------------------------------------- */

static int __init jarvis_init(void)
{
	int rc;

	/* 1. Initialize security policy table BEFORE exposing /dev/jarvis */
	rc = jarvis_policy_load_defaults();
	if (rc) {
		pr_err("failed to initialize default policy table: %d\n", rc);
		return rc;
	}

	/* 2. Secure key storage & DIBS client */
	rc = jarvis_keys_init();
	if (rc)
		pr_warn("keys init failed (%d) — API keys must be env-based\n", rc);

	rc = jarvis_dibs_init();
	if (rc)
		pr_info("DIBS init failed (%d) — zero-copy path disabled\n", rc);

	/* 3. Expose /dev/jarvis only after core state is ready */
	rc = misc_register(&jarvis_misc);
	if (rc) {
		pr_err("failed to register misc device: %d\n", rc);
		jarvis_dibs_exit();
		jarvis_keys_exit();
		jarvis_policy_exit(NULL);
		return rc;
	}

	/* 4. Sysfs attribute groups on the registered misc device */
	rc = jarvis_policy_sysfs_init(jarvis_misc.this_device);
	if (rc)
		pr_warn("policy sysfs init failed (%d)\n", rc);

	rc = jarvis_sysmon_init(jarvis_misc.this_device);
	if (rc)
		pr_warn("sysmon init failed (%d) — hardware metrics unavailable\n", rc);

	pr_info("linux-jarvisos: JARVIS AI integration driver loaded (/dev/jarvis)\n");
	return 0;
}

static void __exit jarvis_exit(void)
{
	jarvis_dibs_exit();
	jarvis_sysmon_exit(jarvis_misc.this_device);
	jarvis_policy_exit(jarvis_misc.this_device);
	jarvis_keys_exit();
	misc_deregister(&jarvis_misc);
	pr_info("JARVIS driver unloaded\n");
}

module_init(jarvis_init);
module_exit(jarvis_exit);

MODULE_AUTHOR("JARVISos Contributors");
MODULE_DESCRIPTION("JARVIS AI kernel integration driver");
MODULE_LICENSE("GPL");
