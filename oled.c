#define _DEFAULT_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int g_debug = 0;
static volatile sig_atomic_t g_running = 1;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static int read_file_str(const char *path, char *buf, size_t size) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    if (!fgets(buf, (int)size, f)) {
        fclose(f);
        return -1;
    }
    fclose(f);
    buf[strcspn(buf, "\r\n")] = '\0';
    return 0;
}

static int read_file_ll(const char *path, long long *out) {
    char buf[128];
    if (read_file_str(path, buf, sizeof(buf)) != 0) return -1;
    char *end = NULL;
    errno = 0;
    long long val = strtoll(buf, &end, 10);
    if (errno != 0 || end == buf) return -1;
    *out = val;
    return 0;
}

static int get_cpu_freq_mhz(long *freq_mhz) {
    long long khz = 0;
    if (read_file_ll("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", &khz) == 0) {
        *freq_mhz = (long)(khz / 1000LL);
        return 0;
    }

    FILE *f = fopen("/proc/cpuinfo", "r");
    if (!f) return -1;
    char line[256];
    double mhz = 0.0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "cpu MHz", 7) == 0) {
            char *colon = strchr(line, ':');
            if (colon && sscanf(colon + 1, "%lf", &mhz) == 1) {
                fclose(f);
                *freq_mhz = (long)(mhz + 0.5);
                return 0;
            }
        }
    }
    fclose(f);
    return -1;
}

static int scan_hwmon_max_temp(const char *target_chip, int *best_temp, char *used_src, size_t src_sz) {
    DIR *dir = opendir("/sys/class/hwmon");
    if (!dir) return -1;

    int found = 0;
    int max_c = -273;
    struct dirent *ent;

    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') continue;

        char name_path[600];
        char chip_name[128] = {0};
        snprintf(name_path, sizeof(name_path), "/sys/class/hwmon/%s/name", ent->d_name);
        (void)read_file_str(name_path, chip_name, sizeof(chip_name));

        if (target_chip != NULL && strcmp(chip_name, target_chip) != 0) {
            continue;
        }
        if (target_chip == NULL &&
            (strcmp(chip_name, "amdgpu") == 0 || strcmp(chip_name, "nouveau") == 0)) {
            continue;
            }

            for (int idx = 1; idx <= 8; idx++) {
                char tpath[640];
                long long mdeg = 0;
                snprintf(tpath, sizeof(tpath), "/sys/class/hwmon/%s/temp%d_input", ent->d_name, idx);
                if (read_file_ll(tpath, &mdeg) == 0) {
                    int c = (int)(mdeg / 1000LL);
                    if (c > 0 && c < 130 && (!found || c > max_c)) {
                        max_c = c;
                        found = 1;
                        if (used_src && src_sz > 0) {
                            snprintf(used_src, src_sz, "%s (%s) temp%d", ent->d_name, chip_name, idx);
                        }
                    }
                }
            }
    }

    closedir(dir);
    if (found) {
        *best_temp = max_c;
        return 0;
    }
    return -1;
}

static int get_cpu_temp_c(int *temp_c) {
    char src[160] = {0};
    const char *preferred[] = { "coretemp", "k10temp", "zenpower" };

    for (size_t i = 0; i < sizeof(preferred) / sizeof(preferred[0]); i++) {
        if (scan_hwmon_max_temp(preferred[i], temp_c, src, sizeof(src)) == 0) {
            if (g_debug) fprintf(stderr, "[DEBUG] CPU temp from %s: %dC\n", src, *temp_c);
            return 0;
        }
    }

    if (scan_hwmon_max_temp(NULL, temp_c, src, sizeof(src)) == 0) {
        if (g_debug) fprintf(stderr, "[DEBUG] CPU temp fallback hwmon %s: %dC\n", src, *temp_c);
        return 0;
    }

    DIR *tdir = opendir("/sys/class/thermal");
    if (tdir) {
        struct dirent *ent;
        int found = 0;
        int max_c = -273;
        while ((ent = readdir(tdir)) != NULL) {
            if (strncmp(ent->d_name, "thermal_zone", 12) != 0) continue;
            char tpath[640];
            long long mdeg = 0;
            snprintf(tpath, sizeof(tpath), "/sys/class/thermal/%s/temp", ent->d_name);
            if (read_file_ll(tpath, &mdeg) == 0) {
                int c = (int)(mdeg / 1000LL);
                if (c > 0 && c < 130 && (!found || c > max_c)) {
                    max_c = c;
                    found = 1;
                    snprintf(src, sizeof(src), "%s", ent->d_name);
                }
            }
        }
        closedir(tdir);
        if (found) {
            *temp_c = max_c;
            if (g_debug) fprintf(stderr, "[DEBUG] CPU temp fallback thermal %s: %dC\n", src, *temp_c);
            return 0;
        }
    }

    if (g_debug) fprintf(stderr, "[DEBUG] CPU temp sensor not found\n");
    return -1;
}

static int query_nvidia_single(const char *query_field, double *out_val, char *raw_buf, size_t raw_sz) {
    char cmd[256];
    snprintf(cmd, sizeof(cmd),
             "nvidia-smi --query-gpu=%s --format=csv,noheader,nounits 2>/dev/null",
             query_field);

    FILE *fp = popen(cmd, "r");
    if (!fp) return -1;

    char line[128];
    if (!fgets(line, sizeof(line), fp)) {
        pclose(fp);
        return -1;
    }
    pclose(fp);

    line[strcspn(line, "\r\n")] = '\0';
    if (raw_buf && raw_sz > 0) {
        snprintf(raw_buf, raw_sz, "%s", line);
    }

    char *end = NULL;
    errno = 0;
    double val = strtod(line, &end);
    if (errno != 0 || end == line) return -1;

    *out_val = val;
    return 0;
}

static int get_nvidia_stats(int *gpu_temp_c, double *vram_gb) {
    double temp_d = 0.0;
    double vram_mib = 0.0;
    char raw_temp[64] = {0};
    char raw_vram[64] = {0};

    int ok_temp = (query_nvidia_single("temperature.gpu", &temp_d, raw_temp, sizeof(raw_temp)) == 0);
    int ok_vram = (query_nvidia_single("memory.used", &vram_mib, raw_vram, sizeof(raw_vram)) == 0);

    if (!ok_temp && !ok_vram) {
        if (g_debug) {
            fprintf(stderr, "[DEBUG] NVIDIA query failed (temp='%s', vram='%s')\n", raw_temp, raw_vram);
        }
        return -1;
    }

    if (ok_temp) {
        *gpu_temp_c = (int)(temp_d + (temp_d >= 0 ? 0.5 : -0.5));
    }
    if (ok_vram) {
        *vram_gb = vram_mib / 1024.0;
    }

    if (g_debug) {
        fprintf(stderr, "[DEBUG] NVIDIA raw_temp='%s' (%dC), raw_vram='%s' (%.2fGB)\n",
                raw_temp, *gpu_temp_c, raw_vram, *vram_gb);
    }
    return 0;
}

static int get_ram_used_gb(double *ram_gb) {
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return -1;

    char key[64];
    long long val_kb = 0;
    char unit[32];
    long long mem_total_kb = -1;
    long long mem_avail_kb = -1;

    while (fscanf(f, "%63s %lld %31s", key, &val_kb, unit) == 3) {
        if (strcmp(key, "MemTotal:") == 0) mem_total_kb = val_kb;
        else if (strcmp(key, "MemAvailable:") == 0) mem_avail_kb = val_kb;
        if (mem_total_kb >= 0 && mem_avail_kb >= 0) break;
    }
    fclose(f);

    if (mem_total_kb <= 0 || mem_avail_kb < 0) return -1;
    long long used_kb = mem_total_kb - mem_avail_kb;
    if (used_kb < 0) used_kb = 0;
    *ram_gb = (double)used_kb / (1024.0 * 1024.0);
    return 0;
}

static int open_serial(const char *dev, speed_t baud) {
    int fd = open(dev, O_WRONLY | O_NOCTTY);
    if (fd < 0) {
        perror("open serial");
        return -1;
    }

    struct termios tty;
    memset(&tty, 0, sizeof(tty));
    if (tcgetattr(fd, &tty) != 0) {
        perror("tcgetattr");
        close(fd);
        return -1;
    }

    cfsetospeed(&tty, baud);
    cfsetispeed(&tty, baud);

    tty.c_cflag &= ~PARENB;
    tty.c_cflag &= ~CSTOPB;
    tty.c_cflag &= ~CSIZE;
    tty.c_cflag |= CS8;
    tty.c_cflag &= ~CRTSCTS;
    tty.c_cflag |= CREAD | CLOCAL;

    tty.c_lflag &= ~(ICANON | ECHO | ECHOE | ISIG);
    tty.c_iflag &= ~(IXON | IXOFF | IXANY | IGNBRK | BRKINT | ICRNL | INLCR);
    tty.c_oflag &= ~OPOST;

    if (tcsetattr(fd, TCSANOW, &tty) != 0) {
        perror("tcsetattr");
        close(fd);
        return -1;
    }

    return fd;
}

static int open_first_available_serial(const char *explicit_port, speed_t baud,
                                       char *chosen_path, size_t chosen_sz) {
    if (explicit_port != NULL) {
        int fd = open_serial(explicit_port, baud);
        if (fd >= 0 && chosen_path && chosen_sz > 0) {
            snprintf(chosen_path, chosen_sz, "%s", explicit_port);
        }
        return fd;
    }

    const char *candidates[] = {
        "/dev/ttyACM0",
        "/dev/ttyUSB0",
        "/dev/ttyACM1",
        "/dev/ttyUSB1"
    };
    size_t n_cand = sizeof(candidates) / sizeof(candidates[0]);

    for (size_t i = 0; i < n_cand; i++) {
        if (access(candidates[i], W_OK) == 0) {
            int fd = open_serial(candidates[i], baud);
            if (fd >= 0) {
                if (chosen_path && chosen_sz > 0) {
                    snprintf(chosen_path, chosen_sz, "%s", candidates[i]);
                }
                return fd;
            }
        }
    }

    fprintf(stderr, "No writable serial port found among ttyACM0..1 / ttyUSB0..1\n");
    return -1;
                                       }

                                       static ssize_t write_all(int fd, const char *buf, size_t count) {
                                           size_t total = 0;
                                           while (total < count && g_running) {
                                               ssize_t n = write(fd, buf + total, count - total);
                                               if (n < 0) {
                                                   if (errno == EINTR) continue;
                                                   return -1;
                                               }
                                               if (n == 0) break;
                                               total += (size_t)n;
                                           }
                                           return (ssize_t)total;
                                       }

                                       int main(int argc, char **argv) {
                                           const char *port = NULL;

                                           for (int i = 1; i < argc; i++) {
                                               if (strcmp(argv[i], "--debug") == 0) {
                                                   g_debug = 1;
                                               } else if (argv[i][0] == '-') {
                                                   fprintf(stderr, "Unknown option: %s\n", argv[i]);
                                                   fprintf(stderr, "Usage: %s [/dev/ttyACM0|/dev/ttyUSB0] [--debug]\n", argv[0]);
                                                   return 1;
                                               } else {
                                                   port = argv[i];
                                               }
                                           }

                                           struct sigaction sa;
                                           memset(&sa, 0, sizeof(sa));
                                           sa.sa_handler = handle_signal;
                                           sigemptyset(&sa.sa_mask);
                                           sigaction(SIGINT, &sa, NULL);
                                           sigaction(SIGTERM, &sa, NULL);

                                           char active_port[128] = {0};
                                           int fd = open_first_available_serial(port, B115200, active_port, sizeof(active_port));
                                           if (fd < 0) {
                                               fprintf(stderr, "Usage: %s [/dev/ttyACM0|/dev/ttyUSB0] [--debug]\n", argv[0]);
                                               return 1;
                                           }
                                           if (g_debug) {
                                               fprintf(stderr, "[DEBUG] Connected to %s\n", active_port);
                                           }

                                           const struct timespec startup_delay = { .tv_sec = 1, .tv_nsec = 500000000L };
                                           nanosleep(&startup_delay, NULL);

                                           const struct timespec interval = { .tv_sec = 0, .tv_nsec = 500000000L };

                                           while (g_running) {
                                               long cpu_mhz = 0;
                                               int cpu_c = 0;
                                               int gpu_c = 0;
                                               double vram_gb = 0.0;
                                               double ram_gb = 0.0;

                                               char s_cpu_freq[24] = "--";
                                               char s_cpu_temp[24] = "--";
                                               char s_gpu_temp[24] = "--";
                                               char s_vram[24]     = "--";
                                               char s_ram[24]      = "--";

                                               if (get_cpu_freq_mhz(&cpu_mhz) == 0) {
                                                   snprintf(s_cpu_freq, sizeof(s_cpu_freq), "%ld", cpu_mhz);
                                               }

                                               if (get_cpu_temp_c(&cpu_c) == 0) {
                                                   snprintf(s_cpu_temp, sizeof(s_cpu_temp), "%d", cpu_c);
                                               }

                                               if (get_nvidia_stats(&gpu_c, &vram_gb) == 0) {
                                                   if (gpu_c > 0 && gpu_c < 130) {
                                                       snprintf(s_gpu_temp, sizeof(s_gpu_temp), "%d", gpu_c);
                                                   }
                                                   if (vram_gb >= 0.0) {
                                                       snprintf(s_vram, sizeof(s_vram), "%.1fGB", vram_gb);
                                                   }
                                               }

                                               if (get_ram_used_gb(&ram_gb) == 0) {
                                                   snprintf(s_ram, sizeof(s_ram), "%.1fGB", ram_gb);
                                               }

                                               char line[128];
                                               int len = snprintf(line, sizeof(line), "%s;%s;%s;%s;%s\n",
                                                                  s_cpu_freq, s_cpu_temp, s_gpu_temp, s_vram, s_ram);
                                               if (len > 0) {
                                                   ssize_t w = write_all(fd, line, (size_t)len);
                                                   if (w < 0 && g_running) {
                                                       perror("write serial");
                                                       break;
                                                   }
                                                   if (g_debug) {
                                                       fprintf(stderr, "[DEBUG] TX (%zd bytes): %s", w, line);
                                                   }
                                               }

                                               struct timespec rem = interval;
                                               while (g_running && nanosleep(&rem, &rem) == -1 && errno == EINTR) {
                                               }
                                           }

                                           close(fd);
                                           if (g_debug) {
                                               fprintf(stderr, "[DEBUG] Clean exit, serial closed.\n");
                                           }
                                           return 0;
                                       }
