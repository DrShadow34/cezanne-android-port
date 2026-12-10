/*
 * cezanne-sensor-cal: send the factory sensor calibration to the SCP sensor
 * hub, the way MIUI's sensor HAL does at start-up (the Arch port's
 * cezanne-sensor-cal):
 *   accelerometer acc_cali, gyroscope gyro_cali, magnetometer mag_bias +
 *   mag_cali, proximity ps_cali (thresholds), front light [0, 1000, 0...]
 *   (its scale) then als_data, rear light (type 81) lux_b_cali.
 * Without the light configuration the BU27030 reports 0 lux. The files are
 * nvcfg's sensor/<name>.json, {"name": [integers]}; nvcfg is a firmware
 * partition, mounted read-only without journal replay by init.
 * Waits up to 60 s for the hub (mtk_nanohub registered with hf_manager).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <android/log.h>

#include "hf_manager.h"

#define TAG "cezanne-sensor-cal"
#define MNT "/mnt/vendor/fw/nvcfg"
#define HF "/dev/hf_manager"

#define LOG(prio, ...) __android_log_print(ANDROID_LOG_##prio, TAG, __VA_ARGS__)

enum { ACC = 1, MAG = 2, GYRO = 4, LIGHT = 5, PROX = 8, LUX_B = 81 };

enum { ACC_CALI, GYRO_CALI, MAG_BIAS, MAG_CALI, ALS_DATA, LUX_B_CALI, PS_CALI, NFILES };
static const char *const names[NFILES] = {
    "acc_cali", "gyro_cali", "mag_bias", "mag_cali", "als_data", "lux_b_cali", "ps_cali",
};

static struct {
    int32_t v[12];
    int n; /* -1: missing or not readable */
} cal[NFILES];

/* the integers of the file's one list (values above 2^31 wrap, as on MIUI) */
static int load(const char *name, int32_t *v, int max)
{
    char path[128], buf[512], *p, *end;
    ssize_t len;
    int fd, n = 0;

    snprintf(path, sizeof(path), MNT "/sensor/%s.json", name);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        LOG(WARN, "%s: %s", path, strerror(errno));
        return -1;
    }
    len = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (len <= 0)
        return -1;
    buf[len] = 0;
    p = strchr(buf, '[');
    if (!p)
        goto bad;
    p++;
    for (;;) {
        p += strspn(p, " \t\r\n,");
        if (*p == ']')
            return n;
        if (n == max)
            goto bad;
        long long x = strtoll(p, &end, 10);
        if (end == p)
            goto bad;
        v[n++] = (int32_t)(uint32_t)x;
        p = end;
    }
bad:
    LOG(WARN, "%s: not a list of at most %d integers", path, max);
    return -1;
}

static int hub_up(void)
{
    char line[256];
    FILE *f;
    int up = 0;

    if (access(HF, F_OK))
        return 0;
    f = fopen("/proc/hf_manager", "re");
    if (!f)
        return 0;
    while (!up && fgets(line, sizeof(line), f))
        up = strstr(line, "device:mtk_nanohub") != NULL;
    fclose(f);
    return up;
}

/* a, then b (n values each), zero-filled to 12 */
static void send(int fd, uint8_t type, const int32_t *a, int na, const int32_t *b, int nb)
{
    struct hf_manager_cmd cmd = {
        .sensor_type = type,
        .action = HF_MANAGER_SENSOR_CONFIG_CALI,
    };

    memcpy(cmd.data, a, na * sizeof(*a));
    if (nb > 0)
        memcpy(cmd.data + na, b, nb * sizeof(*b));
    /* hf_manager's write() returns 0 once the hub took the command */
    if (write(fd, &cmd, sizeof(cmd)) < 0)
        LOG(ERROR, "type %u: %s", type, strerror(errno));
}

int main(void)
{
    static const int32_t light_scale[6] = { 0, 1000 };
    static const int32_t zero[4];
    int i, fd;

    for (i = 0; i < 60 && !hub_up(); i++)
        sleep(1);
    if (!hub_up()) {
        LOG(ERROR, "sensor hub not up");
        return 1;
    }

    for (i = 0; i < NFILES; i++)
        cal[i].n = -1;
    /* init's read-only mount of nvcfg (init.cezanne.rc) */
    if (access(MNT "/sensor", R_OK)) {
        LOG(ERROR, MNT "/sensor: %s", strerror(errno));
        return 1;
    }
    for (i = 0; i < NFILES; i++)
        cal[i].n = load(names[i], cal[i].v, 12);

    fd = open(HF, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        LOG(ERROR, HF ": %s", strerror(errno));
        return 1;
    }
    if (cal[ACC_CALI].n == 3)
        send(fd, ACC, cal[ACC_CALI].v, 3, zero, 1);
    if (cal[GYRO_CALI].n == 3)
        send(fd, GYRO, cal[GYRO_CALI].v, 3, NULL, 0);
    if (cal[MAG_BIAS].n == 3 && cal[MAG_CALI].n == 6)
        send(fd, MAG, cal[MAG_BIAS].v, 3, cal[MAG_CALI].v, 6);
    send(fd, LIGHT, light_scale, 6, NULL, 0);
    if (cal[ALS_DATA].n == 6)
        send(fd, LIGHT, cal[ALS_DATA].v, 6, NULL, 0);
    if (cal[LUX_B_CALI].n == 4)
        send(fd, LUX_B, cal[LUX_B_CALI].v, 4, zero, 2);
    if (cal[PS_CALI].n == 4)
        send(fd, PROX, cal[PS_CALI].v, 4, NULL, 0);
    close(fd);

    for (i = 0; i < NFILES; i++)
        if (cal[i].n < 0)
            LOG(WARN, "%s missing, sent without it", names[i]);
    LOG(INFO, "factory calibration sent");
    return 0;
}
