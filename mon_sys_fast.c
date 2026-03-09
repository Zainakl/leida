#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <limits.h>

#include <nvml.h>

#define MAX_SENSOR_FDS 32
#define SAMPLE_MS 100

typedef struct {
    double cpu_temp_c;  int cpu_ok;
    double mem_temp_c;  int mem_ok;
    double gpu_temp_c;  int gpu_ok;
    double disk_temp_c; int disk_ok;

    double gpu_power_w; int gpu_power_ok;

    double vram_used_mb;  int vram_used_ok;
    double vram_total_mb; int vram_total_ok;

    int ac_online; int ac_ok;
    int bat_capacity; int bat_ok;
    double bat_voltage_v; int bat_v_ok;
    double bat_power_w;   int bat_p_ok;
} metrics_t;

typedef struct {
    int fd;
    char path[PATH_MAX];
} fd_ref_t;

typedef struct {
    fd_ref_t cpu_temp[MAX_SENSOR_FDS];
    int cpu_temp_n;

    fd_ref_t mem_temp[MAX_SENSOR_FDS];
    int mem_temp_n;

    fd_ref_t gpu_temp[MAX_SENSOR_FDS];
    int gpu_temp_n;

    fd_ref_t disk_temp[MAX_SENSOR_FDS];
    int disk_temp_n;

    fd_ref_t gpu_power[MAX_SENSOR_FDS];
    int gpu_power_n;

    int vram_used_fd;
    int vram_total_fd;

    int ac_online_fd;
    int bat_capacity_fd;
    int bat_voltage_fd;
    int bat_power_fd;
    int bat_current_fd;
} monitor_ctx_t;

typedef struct {
    int ok;
    nvmlDevice_t dev;
    char name[128];
} nvml_ctx_t;

static nvml_ctx_t g_nvml = {0};

/* -------------------- utils -------------------- */

static int starts_with(const char *s, const char *pfx) {
    return strncmp(s, pfx, strlen(pfx)) == 0;
}

static int path_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static void join_path(char *dst, size_t dstlen, const char *a, const char *b) {
    snprintf(dst, dstlen, "%s/%s", a, b);
}

static int open_ro(const char *path) {
    return open(path, O_RDONLY | O_CLOEXEC);
}

static int read_text_once(const char *path, char *buf, size_t buflen) {
    int fd = open_ro(path);
    if (fd < 0) return -1;

    ssize_t n = pread(fd, buf, buflen - 1, 0);
    close(fd);
    if (n <= 0) return -1;

    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
                     buf[n - 1] == ' ' || buf[n - 1] == '\t')) {
        buf[n - 1] = '\0';
        --n;
    }
    return 0;
}

static int parse_ll(const char *buf, long long *out) {
    char *end = NULL;
    errno = 0;
    long long v = strtoll(buf, &end, 10);
    if (errno != 0 || end == buf) return -1;
    *out = v;
    return 0;
}

static int read_ll_fd(int fd, long long *out) {
    char buf[128];
    ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0) return -1;
    buf[n] = '\0';
    return parse_ll(buf, out);
}

static void add_fd_ref(fd_ref_t *arr, int *n, const char *path) {
    if (*n >= MAX_SENSOR_FDS) return;
    int fd = open_ro(path);
    if (fd < 0) return;

    arr[*n].fd = fd;
    snprintf(arr[*n].path, sizeof(arr[*n].path), "%s", path);
    (*n)++;
}

static void close_fd_if_valid(int *fd) {
    if (*fd >= 0) {
        close(*fd);
        *fd = -1;
    }
}

static void reset_metrics(metrics_t *m) {
    memset(m, 0, sizeof(*m));
    m->ac_online = -1;
    m->bat_capacity = -1;
}

static void try_update_max(double val, double *dst, int *ok) {
    if (!(*ok) || val > *dst) {
        *dst = val;
        *ok = 1;
    }
}

/* -------------------- discover sysfs -------------------- */

static void discover_hwmon(monitor_ctx_t *ctx) {
    const char *base = "/sys/class/hwmon";
    DIR *d = opendir(base);
    if (!d) return;

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!starts_with(de->d_name, "hwmon")) continue;

        char hdir[PATH_MAX];
        char name_path[PATH_MAX];
        char name[128];

        join_path(hdir, sizeof(hdir), base, de->d_name);
        join_path(name_path, sizeof(name_path), hdir, "name");

        if (read_text_once(name_path, name, sizeof(name)) != 0) continue;

        int is_cpu = (!strcasecmp(name, "coretemp") || !strcasecmp(name, "k10temp"));
        int is_gpu = (!strcasecmp(name, "amdgpu") || !strcasecmp(name, "i915") ||
                      !strcasecmp(name, "nouveau") || !strcasecmp(name, "nvidia"));
        int is_disk = (!strcasecmp(name, "nvme") || !strcasecmp(name, "drivetemp"));
        int is_mem = (!strcasecmp(name, "spd5118") || !strcasecmp(name, "jc42") ||
                      strstr(name, "dimm") != NULL);

        DIR *hd = opendir(hdir);
        if (!hd) continue;

        struct dirent *fe;
        while ((fe = readdir(hd)) != NULL) {
            if (fe->d_name[0] == '.') continue;

            char fpath[PATH_MAX];
            join_path(fpath, sizeof(fpath), hdir, fe->d_name);

            if (starts_with(fe->d_name, "temp") && strstr(fe->d_name, "_input")) {
                if (is_cpu) add_fd_ref(ctx->cpu_temp, &ctx->cpu_temp_n, fpath);
                else if (is_gpu) add_fd_ref(ctx->gpu_temp, &ctx->gpu_temp_n, fpath);
                else if (is_disk) add_fd_ref(ctx->disk_temp, &ctx->disk_temp_n, fpath);
                else if (is_mem) add_fd_ref(ctx->mem_temp, &ctx->mem_temp_n, fpath);
            }

            if (starts_with(fe->d_name, "power") &&
                (strstr(fe->d_name, "_average") || strstr(fe->d_name, "_input"))) {
                if (is_gpu) add_fd_ref(ctx->gpu_power, &ctx->gpu_power_n, fpath);
            }
        }

        closedir(hd);
    }

    closedir(d);
}

static void discover_drm(monitor_ctx_t *ctx) {
    const char *base = "/sys/class/drm";
    DIR *d = opendir(base);
    if (!d) return;

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!starts_with(de->d_name, "card")) continue;
        if (strchr(de->d_name, '-') != NULL) continue;

        char devdir[PATH_MAX];
        char used_path[PATH_MAX];
        char total_path[PATH_MAX];

        snprintf(devdir, sizeof(devdir), "%s/%s/device", base, de->d_name);
        snprintf(used_path, sizeof(used_path), "%s/mem_info_vram_used", devdir);
        snprintf(total_path, sizeof(total_path), "%s/mem_info_vram_total", devdir);

        if (path_exists(used_path) && path_exists(total_path)) {
            ctx->vram_used_fd = open_ro(used_path);
            ctx->vram_total_fd = open_ro(total_path);
            break;
        }
    }

    closedir(d);
}

static void discover_power_supply(monitor_ctx_t *ctx) {
    const char *base = "/sys/class/power_supply";
    DIR *d = opendir(base);
    if (!d) return;

    struct dirent *de;
    int got_bat = 0;

    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;

        char pdir[PATH_MAX];
        char type_path[PATH_MAX];
        char type[128];

        join_path(pdir, sizeof(pdir), base, de->d_name);
        join_path(type_path, sizeof(type_path), pdir, "type");

        if (read_text_once(type_path, type, sizeof(type)) != 0) continue;

        if (!strcasecmp(type, "Mains")) {
            char online_path[PATH_MAX];
            join_path(online_path, sizeof(online_path), pdir, "online");
            if (path_exists(online_path) && ctx->ac_online_fd < 0) {
                ctx->ac_online_fd = open_ro(online_path);
            }
        }

        if (!strcasecmp(type, "Battery") && !got_bat) {
            got_bat = 1;
            char path[PATH_MAX];

            join_path(path, sizeof(path), pdir, "capacity");
            if (path_exists(path)) ctx->bat_capacity_fd = open_ro(path);

            join_path(path, sizeof(path), pdir, "voltage_now");
            if (path_exists(path)) ctx->bat_voltage_fd = open_ro(path);

            join_path(path, sizeof(path), pdir, "power_now");
            if (path_exists(path)) ctx->bat_power_fd = open_ro(path);

            join_path(path, sizeof(path), pdir, "current_now");
            if (path_exists(path)) ctx->bat_current_fd = open_ro(path);
        }
    }

    closedir(d);
}

static void monitor_init(monitor_ctx_t *ctx) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->vram_used_fd = -1;
    ctx->vram_total_fd = -1;
    ctx->ac_online_fd = -1;
    ctx->bat_capacity_fd = -1;
    ctx->bat_voltage_fd = -1;
    ctx->bat_power_fd = -1;
    ctx->bat_current_fd = -1;

    discover_hwmon(ctx);
    discover_drm(ctx);
    discover_power_supply(ctx);
}

static void monitor_destroy(monitor_ctx_t *ctx) {
    int i;
    for (i = 0; i < ctx->cpu_temp_n; ++i) close_fd_if_valid(&ctx->cpu_temp[i].fd);
    for (i = 0; i < ctx->mem_temp_n; ++i) close_fd_if_valid(&ctx->mem_temp[i].fd);
    for (i = 0; i < ctx->gpu_temp_n; ++i) close_fd_if_valid(&ctx->gpu_temp[i].fd);
    for (i = 0; i < ctx->disk_temp_n; ++i) close_fd_if_valid(&ctx->disk_temp[i].fd);
    for (i = 0; i < ctx->gpu_power_n; ++i) close_fd_if_valid(&ctx->gpu_power[i].fd);

    close_fd_if_valid(&ctx->vram_used_fd);
    close_fd_if_valid(&ctx->vram_total_fd);
    close_fd_if_valid(&ctx->ac_online_fd);
    close_fd_if_valid(&ctx->bat_capacity_fd);
    close_fd_if_valid(&ctx->bat_voltage_fd);
    close_fd_if_valid(&ctx->bat_power_fd);
    close_fd_if_valid(&ctx->bat_current_fd);
}

/* -------------------- NVML -------------------- */

static int nvml_init_first_gpu(void) {
    nvmlReturn_t r;
    unsigned int count = 0;

    r = nvmlInit();
    if (r != NVML_SUCCESS) {
        fprintf(stderr, "nvmlInit failed: %s\n", nvmlErrorString(r));
        return -1;
    }

    r = nvmlDeviceGetCount_v2(&count);
    if (r != NVML_SUCCESS || count == 0) {
        fprintf(stderr, "nvmlDeviceGetCount_v2 failed or no GPU: %s\n", nvmlErrorString(r));
        nvmlShutdown();
        return -1;
    }

    r = nvmlDeviceGetHandleByIndex_v2(0, &g_nvml.dev);
    if (r != NVML_SUCCESS) {
        fprintf(stderr, "nvmlDeviceGetHandleByIndex_v2 failed: %s\n", nvmlErrorString(r));
        nvmlShutdown();
        return -1;
    }

    g_nvml.name[0] = '\0';
    r = nvmlDeviceGetName(g_nvml.dev, g_nvml.name, sizeof(g_nvml.name));
    if (r != NVML_SUCCESS) {
        snprintf(g_nvml.name, sizeof(g_nvml.name), "NVIDIA GPU");
    }

    g_nvml.ok = 1;
    return 0;
}

static void nvml_deinit_all(void) {
    if (g_nvml.ok) {
        nvmlShutdown();
        g_nvml.ok = 0;
    }
}

static void sample_gpu_nvml(metrics_t *m) {
    if (!g_nvml.ok) return;

    nvmlReturn_t r;
    unsigned int temp = 0;
    unsigned int power_mw = 0;
    nvmlMemory_t mem;

    r = nvmlDeviceGetTemperature(g_nvml.dev, NVML_TEMPERATURE_GPU, &temp);
    if (r == NVML_SUCCESS) {
        m->gpu_ok = 1;
        m->gpu_temp_c = (double)temp;
    }

    r = nvmlDeviceGetPowerUsage(g_nvml.dev, &power_mw);
    if (r == NVML_SUCCESS) {
        m->gpu_power_ok = 1;
        m->gpu_power_w = (double)power_mw / 1000.0; /* mW -> W */
    }

    r = nvmlDeviceGetMemoryInfo(g_nvml.dev, &mem);
    if (r == NVML_SUCCESS) {
        m->vram_used_ok = 1;
        m->vram_total_ok = 1;
        m->vram_used_mb = (double)mem.used / (1024.0 * 1024.0);
        m->vram_total_mb = (double)mem.total / (1024.0 * 1024.0);
    }
}

/* -------------------- sampling -------------------- */

static void sample_temp_group(fd_ref_t *arr, int n, double *dst, int *ok) {
    for (int i = 0; i < n; ++i) {
        long long milli;
        if (read_ll_fd(arr[i].fd, &milli) == 0) {
            try_update_max((double)milli / 1000.0, dst, ok);
        }
    }
}

static void sample_power_group(fd_ref_t *arr, int n, double *dst, int *ok) {
    for (int i = 0; i < n; ++i) {
        long long microw;
        if (read_ll_fd(arr[i].fd, &microw) == 0) {
            try_update_max((double)microw / 1000000.0, dst, ok);
        }
    }
}

static void sample_sysfs_all(const monitor_ctx_t *ctx, metrics_t *m) {
    sample_temp_group((fd_ref_t *)ctx->cpu_temp,  ctx->cpu_temp_n,  &m->cpu_temp_c,  &m->cpu_ok);
    sample_temp_group((fd_ref_t *)ctx->mem_temp,  ctx->mem_temp_n,  &m->mem_temp_c,  &m->mem_ok);
    sample_temp_group((fd_ref_t *)ctx->gpu_temp,  ctx->gpu_temp_n,  &m->gpu_temp_c,  &m->gpu_ok);
    sample_temp_group((fd_ref_t *)ctx->disk_temp, ctx->disk_temp_n, &m->disk_temp_c, &m->disk_ok);
    sample_power_group((fd_ref_t *)ctx->gpu_power, ctx->gpu_power_n, &m->gpu_power_w, &m->gpu_power_ok);

    long long v;

    if (ctx->vram_used_fd >= 0 && ctx->vram_total_fd >= 0) {
        long long used_b, total_b;
        if (read_ll_fd(ctx->vram_used_fd, &used_b) == 0 &&
            read_ll_fd(ctx->vram_total_fd, &total_b) == 0) {
            m->vram_used_mb = (double)used_b / (1024.0 * 1024.0);
            m->vram_total_mb = (double)total_b / (1024.0 * 1024.0);
            m->vram_used_ok = 1;
            m->vram_total_ok = 1;
        }
    }

    if (ctx->ac_online_fd >= 0 && read_ll_fd(ctx->ac_online_fd, &v) == 0) {
        m->ac_ok = 1;
        m->ac_online = (v == 1) ? 1 : 0;
    }

    if (ctx->bat_capacity_fd >= 0 && read_ll_fd(ctx->bat_capacity_fd, &v) == 0) {
        m->bat_ok = 1;
        m->bat_capacity = (int)v;
    }

    if (ctx->bat_voltage_fd >= 0 && read_ll_fd(ctx->bat_voltage_fd, &v) == 0) {
        m->bat_v_ok = 1;
        m->bat_voltage_v = (double)v / 1000000.0;
    }

    if (ctx->bat_power_fd >= 0 && read_ll_fd(ctx->bat_power_fd, &v) == 0) {
        m->bat_p_ok = 1;
        m->bat_power_w = (double)v / 1000000.0;
    } else if (m->bat_v_ok && ctx->bat_current_fd >= 0 && read_ll_fd(ctx->bat_current_fd, &v) == 0) {
        m->bat_p_ok = 1;
        m->bat_power_w = m->bat_voltage_v * ((double)v / 1000000.0);
    }
}

/* -------------------- output -------------------- */

static void print_one_line(const metrics_t *m) {
    struct timespec tspec;
    clock_gettime(CLOCK_REALTIME, &tspec);

    struct tm tm;
    localtime_r(&tspec.tv_sec, &tm);

    printf("[%02d:%02d:%02d.%03ld] ",
           tm.tm_hour, tm.tm_min, tm.tm_sec, tspec.tv_nsec / 1000000L);

    if (m->cpu_ok) printf("CPU:%.1fC ", m->cpu_temp_c); else printf("CPU:N/A ");
    if (m->mem_ok) printf("MEM:%.1fC ", m->mem_temp_c); else printf("MEM:N/A ");
    if (m->gpu_ok) printf("GPU:%.1fC ", m->gpu_temp_c); else printf("GPU:N/A ");
    if (m->gpu_power_ok) printf("GPUP:%.2fW ", m->gpu_power_w); else printf("GPUP:N/A ");

    if (m->vram_used_ok && m->vram_total_ok && m->vram_total_mb > 0.0) {
        double pct = (m->vram_used_mb / m->vram_total_mb) * 100.0;
        printf("VRAM:%.0f/%.0fMB(%.0f%%) ", m->vram_used_mb, m->vram_total_mb, pct);
    } else {
        printf("VRAM:N/A ");
    }

    if (m->disk_ok) printf("DISK:%.1fC ", m->disk_temp_c); else printf("DISK:N/A ");
    if (m->ac_ok) printf("AC:%s ", m->ac_online ? "ON" : "OFF"); else printf("AC:N/A ");
    if (m->bat_ok) printf("BAT:%d%% ", m->bat_capacity); else printf("BAT:N/A ");
    if (m->bat_v_ok) printf("BV:%.2fV ", m->bat_voltage_v); else printf("BV:N/A ");
    if (m->bat_p_ok) printf("BP:%.2fW", m->bat_power_w); else printf("BP:N/A");

    printf("\n");
    fflush(stdout);
}

/* -------------------- timing -------------------- */

static void ts_add_ms(struct timespec *ts, long ms) {
    ts->tv_nsec += (ms % 1000) * 1000000L;
    ts->tv_sec  += ms / 1000;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

/* -------------------- main -------------------- */

int main(void) {
    monitor_ctx_t ctx;
    monitor_init(&ctx);

    if (nvml_init_first_gpu() == 0) {
        fprintf(stderr, "NVML GPU ready: %s\n", g_nvml.name);
    } else {
        fprintf(stderr, "NVML unavailable, GPU values may be N/A unless sysfs exposes them.\n");
    }

    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);

    for (;;) {
        metrics_t m;
        reset_metrics(&m);

        /* CPU/MEM/DISK/BAT from sysfs */
        sample_sysfs_all(&ctx, &m);

        /* NVIDIA GPU from NVML */
        sample_gpu_nvml(&m);

        print_one_line(&m);

        ts_add_ms(&next, SAMPLE_MS);
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
    }

    nvml_deinit_all();
    monitor_destroy(&ctx);
    return 0;
}
