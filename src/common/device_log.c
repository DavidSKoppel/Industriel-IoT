/* SPDX-License-Identifier: LicenseRef-Nordic-5-Clause */

#include <date_time.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/printk.h>

#include "device_log.h"

struct log_entry {
	int64_t uptime_ms;
	enum device_log_event event;
	int32_t value;
};

K_MSGQ_DEFINE(device_logs, sizeof(struct log_entry), 16, 8);
static atomic_t dropped_logs;
static unsigned int pending_count;
static atomic_val_t pending_dropped;

void device_log_record(enum device_log_event event, int32_t value)
{
	struct log_entry entry = { k_uptime_get(), event, value };

	if (k_msgq_put(&device_logs, &entry, K_NO_WAIT) != 0) {
		atomic_inc(&dropped_logs);
	}
}

static int encode_entry(char *out, size_t capacity, const struct log_entry *entry)
{
	int64_t time_ms = entry->uptime_ms;

	if (!date_time_is_valid() || date_time_uptime_to_unix_time_ms(&time_ms) != 0) {
		time_ms = 0;
	}
	return snprintk(out, capacity, "%u,%lld,%lld,%d\n", (unsigned int)entry->event,
			(long long)time_ms, (long long)entry->uptime_ms, (int)entry->value);
}

/* The transport thread is the sole reader. Entries remain queued until PUBACK. */
size_t device_log_encode(char *buffer, size_t capacity)
{
	size_t size = 3;
	unsigned int count = k_msgq_num_used_get(&device_logs);
	struct log_entry entry;

	pending_count = 0;
	pending_dropped = 0;
	if (capacity <= size) {
		return 0;
	}
	memcpy(buffer, "v1\n", size);

	atomic_val_t dropped = atomic_get(&dropped_logs);
	if (dropped > 0) {
		entry = (struct log_entry){ k_uptime_get(), DEVICE_LOG_OVERFLOW, dropped };
		int len = encode_entry(buffer + size, capacity - size, &entry);

		if (len > 0 && (size_t)len < capacity - size) {
			size += len;
			pending_dropped = dropped;
		}
	}
	while (pending_count < count && k_msgq_peek_at(&device_logs, &entry, pending_count) == 0) {
		int len = encode_entry(buffer + size, capacity - size, &entry);

		if (len <= 0 || (size_t)len >= capacity - size) {
			break;
		}
		size += len;
		pending_count++;
	}
	return pending_count || pending_dropped ? size : 0;
}

void device_log_complete(bool acknowledged)
{
	if (acknowledged) {
		struct log_entry entry;

		for (unsigned int i = 0; i < pending_count; i++) {
			(void)k_msgq_get(&device_logs, &entry, K_NO_WAIT);
		}
		atomic_sub(&dropped_logs, pending_dropped);
	}
	pending_count = 0;
	pending_dropped = 0;
}
