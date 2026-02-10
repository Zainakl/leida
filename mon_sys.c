#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <time.h>

/* ------------------ 小工具 ------------------ */

static int read_text_file(const char *path, char *buf, size_t buflen) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    if (!fgets(buf, (int)buflen, f)) {
        fclose(f);
        return -1;
    }
    fclose(f);

    size_t n = strlen(buf);
    while (n > 0 && (buf[n-1] == '\n' || buf[n-1] == '\r')) {
        buf[n-1] = '\0';
        n--;
    }
    return 0;
}

static int read_ll_file(const char *path, long long *out) {
    char buf[256];
    if (read_text_file(path, buf, sizeof(buf)) != 0) return -1;
    char *end = NULL;
    errno = 0;
    long long v = strtoll(buf, &end, 10);
    if (errno != 0 || end == buf) return -1;
    *out = v;
    return 0;
}

static int path_exists(const char *path) {
    struct stat st;
    return (stat(path, &st) == 0);
}

static void join_path(char *dst, size_t dstlen, const char *a, const char *b) {
    snprintf(dst, dstlen, "%s/%s", a, b);
}

static int starts_with(const char *s, const char *pfx) {
    return strncmp(s, pfx, strlen(pfx)) == 0;
}

/* ------------------ 结构体 ------------------ */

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

/* ------------------ 1) hwmon 扫描 ------------------ */

static void scan_hwmon(metrics_t *m) {
    const char *base = "/sys/class/hwmon";
    DIR *d = opendir(base);
    if (!d) return;

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!starts_with(de->d_name, "hwmon")) continue;

        char hdir[512];
        join_path(hdir, sizeof(hdir), base, de->d_name);

        char name_path[512], name[128];
        join_path(name_path, sizeof(name_path), hdir, "name");
        if (read_text_file(name_path, name, sizeof(name)) != 0) continue;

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

            /* temp*_input : 毫摄氏度 */
            if (starts_with(fe->d_name, "temp") && strstr(fe->d_name, "_input")) {
                char fpath[512];
                join_path(fpath, sizeof(fpath), hdir, fe->d_name);

                long long milli;
                if (read_ll_file(fpath, &milli) == 0) {
                    double c = (double)milli / 1000.0;

                    if (is_cpu) try_update_max(c, &m->cpu_temp_c, &m->cpu_ok);
                    else if (is_gpu) try_update_max(c, &m->gpu_temp_c, &m->gpu_ok);
                    else if (is_disk) try_update_max(c, &m->disk_temp_c, &m->disk_ok);
                    else if (is_mem) try_update_max(c, &m->mem_temp_c, &m->mem_ok);
                }
            }

            /* power*_average/power*_input : 微瓦 */
            if (starts_with(fe->d_name, "power") &&
                (strstr(fe->d_name, "_average") || strstr(fe->d_name, "_input"))) {

                char fpath[512];
                join_path(fpath, sizeof(fpath), hdir, fe->d_name);

                long long microw;
                if (read_ll_file(fpath, &microw) == 0) {
                    double w = (double)microw / 1000000.0;
                    if (is_gpu) try_update_max(w, &m->gpu_power_w, &m->gpu_power_ok);
                }
            }
        }

        closedir(hd);
    }

    closedir(d);
}

/* ------------------ 2) AMDGPU VRAM 使用率 ------------------ */

static void scan_vram_amdgpu(metrics_t *m) {
    const char *base = "/sys/class/drm";
    DIR *d = opendir(base);
    if (!d) return;

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!starts_with(de->d_name, "card")) continue;
        if (strchr(de->d_name, '-') != NULL) continue; // card0-DP-1 这种不是设备

        char devdir[512];
        snprintf(devdir, sizeof(devdir), "%s/%s/device", base, de->d_name);

        char used_path[512], total_path[512];
        snprintf(used_path, sizeof(used_path), "%s/mem_info_vram_used", devdir);
        snprintf(total_path, sizeof(total_path), "%s/mem_info_vram_total", devdir);

        if (!path_exists(used_path) || !path_exists(total_path)) continue;

        long long used_b, total_b;
        if (read_ll_file(used_path, &used_b) == 0 &&
            read_ll_file(total_path, &total_b) == 0) {

            m->vram_used_mb = (double)used_b / (1024.0 * 1024.0);
            m->vram_total_mb = (double)total_b / (1024.0 * 1024.0);
            m->vram_used_ok = 1;
            m->vram_total_ok = 1;
            break;
        }
    }

    closedir(d);
}

/* ------------------ 3) 电源/电池 ------------------ */

static void scan_power_supply(metrics_t *m) {
    const char *base = "/sys/class/power_supply";
    DIR *d = opendir(base);
    if (!d) return;

    struct dirent *de;
    int got_bat = 0;

    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;

        char pdir[512];
        join_path(pdir, sizeof(pdir), base, de->d_name);

        char type_path[512], type[128];
        join_path(type_path, sizeof(type_path), pdir, "type");
        if (read_text_file(type_path, type, sizeof(type)) != 0) continue;

        if (!strcasecmp(type, "Mains")) {
            char online_path[512];
            join_path(online_path, sizeof(online_path), pdir, "online");
            long long v;
            if (read_ll_file(online_path, &v) == 0) {
                m->ac_ok = 1;
                m->ac_online = (v == 1) ? 1 : 0;
            }
        }

        if (!strcasecmp(type, "Battery")) {
            if (got_bat) continue;
            got_bat = 1;

            long long cap;
            char cap_path[512];
            join_path(cap_path, sizeof(cap_path), pdir, "capacity");
            if (read_ll_file(cap_path, &cap) == 0) {
                m->bat_ok = 1;
                m->bat_capacity = (int)cap;
            }

            long long uv;
            char v_path[512];
            join_path(v_path, sizeof(v_path), pdir, "voltage_now");
            if (read_ll_file(v_path, &uv) == 0) {
                m->bat_v_ok = 1;
                m->bat_voltage_v = (double)uv / 1000000.0;
            }

            long long uw;
            char p_path[512];
            join_path(p_path, sizeof(p_path), pdir, "power_now");
            if (read_ll_file(p_path, &uw) == 0) {
                m->bat_p_ok = 1;
                m->bat_power_w = (double)uw / 1000000.0;
            }

            // 如果 power_now 没有，尝试 current_now
            if (!m->bat_p_ok && m->bat_v_ok) {
                long long ua;
                char c_path[512];
                join_path(c_path, sizeof(c_path), pdir, "current_now");
                if (read_ll_file(c_path, &ua) == 0) {
                    double cur_a = (double)ua / 1000000.0;
                    m->bat_p_ok = 1;
                    m->bat_power_w = m->bat_voltage_v * cur_a;
                }
            }
        }
    }

    closedir(d);
}

/* ------------------ 4) NVIDIA fallback: nvidia-smi ------------------
   如果 sysfs 没拿到 GPU 温度/功耗/显存，就用 nvidia-smi 兜底。
*/
static void scan_nvidia_smi(metrics_t *m) {
    // 如果已经拿到了就不跑
    if (m->gpu_ok && m->gpu_power_ok && m->vram_used_ok) return;

    // 判断命令是否存在
    if (system("command -v nvidia-smi > /dev/null 2>&1") != 0) return;

    // 输出：temp, power, used, total
    const char *cmd =
        "nvidia-smi --query-gpu=temperature.gpu,power.draw,memory.used,memory.total "
        "--format=csv,noheader,nounits 2>/dev/null";

    FILE *fp = popen(cmd, "r");
    if (!fp) return;

    char line[256];
    if (!fgets(line, sizeof(line), fp)) {
        pclose(fp);
        return;
    }
    pclose(fp);

    // line example: "45, 25.33, 123, 4096"
    double temp = 0.0, power = 0.0, used = 0.0, total = 0.0;
    if (sscanf(line, " %lf , %lf , %lf , %lf", &temp, &power, &used, &total) == 4) {
        if (!m->gpu_ok) { m->gpu_ok = 1; m->gpu_temp_c = temp; }
        if (!m->gpu_power_ok) { m->gpu_power_ok = 1; m->gpu_power_w = power; }
        if (!m->vram_used_ok) { m->vram_used_ok = 1; m->vram_used_mb = used; }
        if (!m->vram_total_ok) { m->vram_total_ok = 1; m->vram_total_mb = total; }
    }
}

/* ------------------ 输出（单行） ------------------ */

static void print_one_line(const metrics_t *m) {
    // 时间戳
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);

    char ts[64];
    strftime(ts, sizeof(ts), "%H:%M:%S", &tm);

    printf("[%s] ", ts);

    if (m->cpu_ok) printf("CPU:%.1fC ", m->cpu_temp_c);
    else printf("CPU:N/A ");

    if (m->mem_ok) printf("MEM:%.1fC ", m->mem_temp_c);
    else printf("MEM:N/A ");

    if (m->gpu_ok) printf("GPU:%.1fC ", m->gpu_temp_c);
    else printf("GPU:N/A ");

    if (m->gpu_power_ok) printf("GPUP:%.1fW ", m->gpu_power_w);
    else printf("GPUP:N/A ");

    if (m->vram_used_ok && m->vram_total_ok && m->vram_total_mb > 0.0) {
        double pct = (m->vram_used_mb / m->vram_total_mb) * 100.0;
        printf("VRAM:%.0f/%.0fMB(%.0f%%) ", m->vram_used_mb, m->vram_total_mb, pct);
    } else {
        printf("VRAM:N/A ");
    }

    if (m->disk_ok) printf("DISK:%.1fC ", m->disk_temp_c);
    else printf("DISK:N/A ");

    if (m->ac_ok) printf("AC:%s ", m->ac_online ? "ON" : "OFF");
    else printf("AC:N/A ");

    if (m->bat_ok) printf("BAT:%d%% ", m->bat_capacity);
    else printf("BAT:N/A ");

    if (m->bat_v_ok) printf("BV:%.2fV ", m->bat_voltage_v);
    else printf("BV:N/A ");

    if (m->bat_p_ok) printf("BP:%.2fW", m->bat_power_w);
    else printf("BP:N/A");

    printf("\n");
    fflush(stdout);
}

/* ------------------ main ------------------ */

int main(void) {
    printf("mon_sys: sampling every 1 second (sysfs first, nvidia-smi fallback)\n");
    printf("Press Ctrl+C to stop.\n\n");

    while (1) {
        metrics_t m;
        reset_metrics(&m);

        scan_hwmon(&m);
        scan_vram_amdgpu(&m);
        scan_power_supply(&m);

        // sysfs 拿不到就用 nvidia-smi 兜底
        scan_nvidia_smi(&m);

        print_one_line(&m);

        sleep(1);
    }

    return 0;
}

