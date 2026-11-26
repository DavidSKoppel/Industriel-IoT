/* SPDX-License-Identifier: LicenseRef-Nordic-5-Clause */

#ifndef DEVICE_LOG_H_
#define DEVICE_LOG_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Wire event IDs shared with the QuestDB subscriber. */
enum device_log_event {
	DEVICE_LOG_BOOT = 1,
	DEVICE_LOG_SENSOR_ERROR,
	DEVICE_LOG_MQTT_ERROR,
	DEVICE_LOG_BATCH_SENT,
	DEVICE_LOG_SAMPLE_DROPPED,
	DEVICE_LOG_OVERFLOW,
};

void device_log_record(enum device_log_event event, int32_t value);
size_t device_log_encode(char *buffer, size_t capacity);
void device_log_complete(bool acknowledged);

#endif
