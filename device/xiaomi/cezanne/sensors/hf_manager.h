/*
 * The SCP sensor hub's /dev/hf_manager (the BSP's sensor/2.0 hf_manager, Arch
 * port mainline/scp/sensor/hf_sensor_io.h): one command per write(), which
 * returns 0 (not the size) when the hub took it, -1 otherwise; read()
 * returns whole events and does not block (poll() for POLLIN). Sensor types
 * are Android's (1 accelerometer ... 8 proximity), plus MediaTek / Xiaomi
 * ones from 55 up (81 = the rear light sensor). Each client has its own
 * enable / rate requests; the hub runs a sensor at the fastest one.
 */
#pragma once

#include <stdint.h>

enum {
    HF_MANAGER_SENSOR_DISABLE = 0,
    HF_MANAGER_SENSOR_ENABLE = 1,
    HF_MANAGER_SENSOR_FLUSH = 2,
    HF_MANAGER_SENSOR_CONFIG_CALI = 4,
};

/* hf_manager_event.action */
enum {
    HF_MANAGER_DATA_ACTION = 0,
};

struct hf_manager_cmd {
    uint8_t sensor_type;
    uint8_t action;
    int64_t delay;   /* sampling period, ns */
    int64_t latency; /* ns */
    int32_t data[12];
} __attribute__((packed));

struct hf_manager_event {
    int64_t timestamp; /* CLOCK_BOOTTIME ns: the hub is synced to it */
    uint8_t sensor_type;
    uint8_t accuracy;
    uint8_t action;
    uint8_t reserved;
    int32_t word[6];
} __attribute__((packed));

#ifdef __cplusplus
static_assert(sizeof(struct hf_manager_cmd) == 66, "hf_manager_cmd");
static_assert(sizeof(struct hf_manager_event) == 36, "hf_manager_event");
#else
_Static_assert(sizeof(struct hf_manager_cmd) == 66, "hf_manager_cmd");
_Static_assert(sizeof(struct hf_manager_event) == 36, "hf_manager_event");
#endif
