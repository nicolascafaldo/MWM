#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef WLR_USE_UNSTABLE
#define WLR_USE_UNSTABLE
#endif

#include <errno.h>
#include "mwm_internal.h"

struct vol_probe_ctx {
  struct modernwm_server *server;
  int slot;
  int fd;
  struct wl_event_source *src;
  char buf[256];
  size_t len;
};

static void release_probe_ctx(struct vol_probe_ctx *ctx) {
  if (!ctx) return;
  if (ctx->server && ctx->slot >= 0 && ctx->slot < 3 &&
      ctx->server->metric_probes[ctx->slot] == ctx) {
    ctx->server->metric_probes[ctx->slot] = NULL;
  }
  if (ctx->src) {
    wl_event_source_remove(ctx->src);
    ctx->src = NULL;
  }
  if (ctx->fd >= 0) {
    close(ctx->fd);
    ctx->fd = -1;
  }
  free(ctx);
}

void cleanup_metric_probes(struct modernwm_server *server) {
  if (!server) return;
  for (int i = 0; i < 3; i++) {
    if (server->metric_probes[i]) {
      struct vol_probe_ctx *ctx = (struct vol_probe_ctx *)server->metric_probes[i];
      server->metric_probes[i] = NULL;
      release_probe_ctx(ctx);
    }
  }
}

/* Blocking waitpid that retries on EINTR. */
static pid_t waitpid_retry(pid_t pid, int *status, int options) {
  pid_t r;
  do { r = waitpid(pid, status, options); } while (r < 0 && errno == EINTR);
  return r;
}

static int vol_probe_readable(int fd, uint32_t mask, void *data) {
  struct vol_probe_ctx *ctx = data;
  if (mask & WL_EVENT_READABLE) {
    /* When buffer is full, drain and discard excess without losing ctx. */
    if (ctx->len + 1 >= sizeof(ctx->buf)) {
      char scratch[256];
      ssize_t dn = read(fd, scratch, sizeof(scratch));
      if (dn < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
      if (dn > 0) return 0; /* keep draining */
      /* fall through to parse on EOF */
    } else {
      ssize_t n = read(fd, ctx->buf + ctx->len, sizeof(ctx->buf) - 1 - ctx->len);
      if (n < 0) {
        if (errno == EAGAIN || errno == EINTR) return 0; /* try again, don't free */
        /* error: parse what we have */
      } else if (n > 0) {
        ctx->len += (size_t)n;
        ctx->buf[ctx->len] = '\0';
        return 0;
      }
    }
  }
  ctx->buf[ctx->len] = '\0';
  /* Parse wpctl ("Volume: 0.72 [MUTED]") or pactl ("... /  72% / ...") */
  const char *v = strstr(ctx->buf, "Volume:");
  if (v) {
    double f = strtod(v + 7, NULL);
    if (f >= 0.0 && f <= 2.0) {
      ctx->server->metrics.vol_pct = (int)llround(f * 100.0);
      ctx->server->metrics.has_vol = true;
    } else {
      const char *pct = strchr(v, '%');
      if (pct) {
        const char *p = pct;
        while (p > v && isdigit((unsigned char)p[-1])) p--;
        ctx->server->metrics.vol_pct = atoi(p);
        ctx->server->metrics.has_vol = true;
      }
    }
    ctx->server->metrics.vol_muted = (strstr(ctx->buf, "MUTED") != NULL ||
                                      strstr(ctx->buf, "yes") != NULL);
    ctx->server->hud_last_render_sec = 0;
  }
  release_probe_ctx(ctx);
  return 0;
}

static void trigger_volume_probe_async(struct modernwm_server *server) {
  if (!server->event_loop || server->metric_probes[0] != NULL) return;
  int pipefd[2];
  if (pipe2(pipefd, O_CLOEXEC) != 0) return;
  pid_t pid = fork();
  if (pid < 0) {
    close(pipefd[0]);
    close(pipefd[1]);
    return;
  }
  if (pid == 0) {
    setsid();
    pid_t pid2 = fork();
    if (pid2 == 0) {
      close(pipefd[0]);
      dup2(pipefd[1], STDOUT_FILENO);
      close(pipefd[1]);
      int devnull = open("/dev/null", O_WRONLY);
      if (devnull >= 0) {
        dup2(devnull, STDERR_FILENO);
        close(devnull);
      }
      execl("/bin/sh", "/bin/sh", "-c",
            "wpctl get-volume @DEFAULT_AUDIO_SINK@ 2>/dev/null || "
            "pactl get-sink-volume @DEFAULT_SINK@ 2>/dev/null",
            (void *)NULL);
      _exit(127);
    }
    _exit(0);
  }
  waitpid_retry(pid, NULL, 0);
  close(pipefd[1]);
  fcntl(pipefd[0], F_SETFL, O_NONBLOCK);
  struct vol_probe_ctx *ctx = calloc(1, sizeof(*ctx));
  if (!ctx) {
    close(pipefd[0]);
    return;
  }
  ctx->server = server;
  ctx->slot = 0;
  ctx->fd = pipefd[0];
  ctx->src = wl_event_loop_add_fd(server->event_loop, pipefd[0],
                                  WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR,
                                  vol_probe_readable, ctx);
  if (!ctx->src) {
    close(pipefd[0]);
    free(ctx);
  } else {
    server->metric_probes[0] = ctx;
  }
}

static int gpu_probe_readable(int fd, uint32_t mask, void *data) {
  struct vol_probe_ctx *ctx = data;
  if (mask & WL_EVENT_READABLE) {
    /* When buffer is full, drain and discard excess without losing ctx. */
    if (ctx->len + 1 >= sizeof(ctx->buf)) {
      char scratch[256];
      ssize_t dn = read(fd, scratch, sizeof(scratch));
      if (dn < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
      if (dn > 0) return 0; /* keep draining */
      /* fall through to parse on EOF */
    } else {
      ssize_t n = read(fd, ctx->buf + ctx->len, sizeof(ctx->buf) - 1 - ctx->len);
      if (n < 0) {
        if (errno == EAGAIN || errno == EINTR) return 0; /* try again, don't free */
        /* error: parse what we have */
      } else if (n > 0) {
        ctx->len += (size_t)n;
        ctx->buf[ctx->len] = '\0';
        return 0;
      }
    }
  }
  ctx->buf[ctx->len] = '\0';
  char *endp = NULL;
  long pct = strtol(ctx->buf, &endp, 10);
  if (endp != ctx->buf && pct >= 0 && pct <= 100) {
    ctx->server->metrics.gpu_pct = (int)pct;
    ctx->server->metrics.has_gpu = true;
    ctx->server->hud_last_render_sec = 0;
  }
  release_probe_ctx(ctx);
  return 0;
}

static void trigger_gpu_probe_async(struct modernwm_server *server) {
  if (!server->event_loop || server->metric_probes[1] != NULL) return;
  if (access("/dev/nvidia0", F_OK) != 0 || access("/usr/bin/nvidia-smi", X_OK) != 0) {
    return;
  }
  int pipefd[2];
  if (pipe2(pipefd, O_CLOEXEC) != 0) return;
  pid_t pid = fork();
  if (pid < 0) {
    close(pipefd[0]);
    close(pipefd[1]);
    return;
  }
  if (pid == 0) {
    setsid();
    pid_t pid2 = fork();
    if (pid2 == 0) {
      close(pipefd[0]);
      dup2(pipefd[1], STDOUT_FILENO);
      close(pipefd[1]);
      int devnull = open("/dev/null", O_WRONLY);
      if (devnull >= 0) {
        dup2(devnull, STDERR_FILENO);
        close(devnull);
      }
      execl("/bin/sh", "/bin/sh", "-c",
            "nvidia-smi --query-gpu=utilization.gpu --format=csv,noheader,nounits 2>/dev/null | head -n1",
            (void *)NULL);
      _exit(127);
    }
    _exit(0);
  }
  waitpid_retry(pid, NULL, 0);
  close(pipefd[1]);
  fcntl(pipefd[0], F_SETFL, O_NONBLOCK);
  struct vol_probe_ctx *ctx = calloc(1, sizeof(*ctx));
  if (!ctx) {
    close(pipefd[0]);
    return;
  }
  ctx->server = server;
  ctx->slot = 1;
  ctx->fd = pipefd[0];
  ctx->src = wl_event_loop_add_fd(server->event_loop, pipefd[0],
                                  WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR,
                                  gpu_probe_readable, ctx);
  if (!ctx->src) {
    close(pipefd[0]);
    free(ctx);
  } else {
    server->metric_probes[1] = ctx;
  }
}

static int wifi_probe_readable(int fd, uint32_t mask, void *data) {
  struct vol_probe_ctx *ctx = data;
  if (mask & WL_EVENT_READABLE) {
    /* When buffer is full, drain and discard excess without losing ctx. */
    if (ctx->len + 1 >= sizeof(ctx->buf)) {
      char scratch[256];
      ssize_t dn = read(fd, scratch, sizeof(scratch));
      if (dn < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
      if (dn > 0) return 0; /* keep draining */
      /* fall through to parse on EOF */
    } else {
      ssize_t n = read(fd, ctx->buf + ctx->len, sizeof(ctx->buf) - 1 - ctx->len);
      if (n < 0) {
        if (errno == EAGAIN || errno == EINTR) return 0; /* try again, don't free */
        /* error: parse what we have */
      } else if (n > 0) {
        ctx->len += (size_t)n;
        ctx->buf[ctx->len] = '\0';
        return 0;
      }
    }
  }
  ctx->buf[ctx->len] = '\0';
  char *nl = strpbrk(ctx->buf, "\r\n");
  if (nl) *nl = '\0';
  char *s = ctx->buf;
  while (*s == ' ' || *s == '\t') s++;
  if (*s) {
    snprintf(ctx->server->metrics.net_ssid,
             sizeof(ctx->server->metrics.net_ssid), "%.47s", s);
    ctx->server->tooltip_dirty = true;
  }
  release_probe_ctx(ctx);
  return 0;
}

static void trigger_wifi_probe_async(struct modernwm_server *server) {
  if (!server->event_loop || server->metric_probes[2] != NULL) return;
  int pipefd[2];
  if (pipe2(pipefd, O_CLOEXEC) != 0) return;
  pid_t pid = fork();
  if (pid < 0) {
    close(pipefd[0]);
    close(pipefd[1]);
    return;
  }
  if (pid == 0) {
    setsid();
    pid_t pid2 = fork();
    if (pid2 == 0) {
      close(pipefd[0]);
      dup2(pipefd[1], STDOUT_FILENO);
      close(pipefd[1]);
      int devnull = open("/dev/null", O_WRONLY);
      if (devnull >= 0) {
        dup2(devnull, STDERR_FILENO);
        close(devnull);
      }
      execl("/bin/sh", "/bin/sh", "-c",
            "if command -v nmcli >/dev/null 2>&1; then "
            "nmcli -t -f active,ssid dev wifi 2>/dev/null | sed -n 's/^yes://p' | head -n1; "
            "elif command -v iwgetid >/dev/null 2>&1; then iwgetid -r 2>/dev/null; fi",
            (void *)NULL);
      _exit(127);
    }
    _exit(0);
  }
  waitpid_retry(pid, NULL, 0);
  close(pipefd[1]);
  fcntl(pipefd[0], F_SETFL, O_NONBLOCK);
  struct vol_probe_ctx *ctx = calloc(1, sizeof(*ctx));
  if (!ctx) {
    close(pipefd[0]);
    return;
  }
  ctx->server = server;
  ctx->slot = 2;
  ctx->fd = pipefd[0];
  ctx->src = wl_event_loop_add_fd(server->event_loop, pipefd[0],
                                  WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR,
                                  wifi_probe_readable, ctx);
  if (!ctx->src) {
    close(pipefd[0]);
    free(ctx);
  } else {
    server->metric_probes[2] = ctx;
  }
}

void toggle_volume_mute(struct modernwm_server *server) {
  spawn_command("wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle 2>/dev/null || "
                "pactl set-sink-mute @DEFAULT_SINK@ toggle 2>/dev/null");
  server->metrics.vol_muted = !server->metrics.vol_muted;
  server->metrics.last_vol_poll_ms = get_monotonic_ms() - 4700;
  server->tooltip_dirty = true;
  wake_compositor_loop(server);
}

void adjust_volume_step(struct modernwm_server *server, int delta_pct) {
  char cmd[192];
  if (delta_pct >= 0) {
    snprintf(cmd, sizeof(cmd),
             "wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SINK@ %d%%+ 2>/dev/null || "
             "pactl set-sink-volume @DEFAULT_SINK@ +%d%% 2>/dev/null",
             delta_pct, delta_pct);
  } else {
    int ad = -delta_pct;
    snprintf(cmd, sizeof(cmd),
             "wpctl set-volume @DEFAULT_AUDIO_SINK@ %d%%- 2>/dev/null || "
             "pactl set-sink-volume @DEFAULT_SINK@ -%d%% 2>/dev/null",
             ad, ad);
  }
  spawn_command(cmd);
  int np = server->metrics.vol_pct + delta_pct;
  if (np < 0) np = 0;
  if (np > 100) np = 100;
  server->metrics.vol_pct = np;
  server->metrics.has_vol = true;
  server->metrics.last_vol_poll_ms = get_monotonic_ms() - 4700;
  server->hud_last_render_sec = 0;
  server->tooltip_dirty = true;
  wake_compositor_loop(server);
}

void poll_system_metrics(struct modernwm_server *server) {
  long long now_ms = get_monotonic_ms();
  time_t now_t = time(NULL);
  struct tm tm_now;
  if (localtime_r(&now_t, &tm_now)) {
    strftime(server->metrics.clock_str, sizeof(server->metrics.clock_str),
             "%H:%M:%S", &tm_now);
  }

  if (!server->status_bar_enabled || server->external_mbar_mapped) {
    return;
  }
  if (now_ms - server->metrics.last_poll_ms < 1000LL) {
    return;
  }
  server->metrics.last_poll_ms = now_ms;

  /* MPRIS2 media status for the built-in HUD media pill (rate-limited to ~2s). */
  if (server->status_bar_show_media &&
      now_ms - server->metrics.last_media_poll_ms >= 2000LL) {
    server->metrics.last_media_poll_ms = now_ms;
    char mtitle[128] = {0};
    bool mplaying = false;
    MwmErr merr = mwm_mpris_get_status(mtitle, sizeof(mtitle), &mplaying);
    if (merr == MWM_OK) {
      bool changed = strcmp(server->metrics.media_title, mtitle) != 0 ||
                     server->metrics.media_playing != mplaying;
      if (mtitle[0]) {
        modernwm_safe_copy(server->metrics.media_title,
                           sizeof(server->metrics.media_title), mtitle);
      } else {
        server->metrics.media_title[0] = '\0';
      }
      server->metrics.media_playing = mplaying;
      if (changed) {
        server->tooltip_dirty = true;
        server->hud_last_render_sec = 0;
        wake_compositor_loop(server);
      }
    } else if (server->metrics.media_title[0] || server->metrics.media_playing) {
      server->metrics.media_title[0] = '\0';
      server->metrics.media_playing = false;
      server->tooltip_dirty = true;
      server->hud_last_render_sec = 0;
      wake_compositor_loop(server);
    }
  }

  /* /proc/stat aggregate CPU% and per-core CPU% */
  FILE *fp = fopen("/proc/stat", "r");
  if (fp) {
    char line[256];
    int max_core_seen = -1;
    while (fgets(line, sizeof(line), fp)) {
      if (strncmp(line, "cpu ", 4) == 0) {
        unsigned long long u=0, n=0, s=0, id=0, io=0, irq=0, sirq=0, st=0;
        if (sscanf(line + 4, "%llu %llu %llu %llu %llu %llu %llu %llu",
                   &u, &n, &s, &id, &io, &irq, &sirq, &st) >= 4) {
          uint64_t total = u + n + s + id + io + irq + sirq + st;
          uint64_t idle = id + io;
          if (server->metrics.prev_cpu_total > 0 && total > server->metrics.prev_cpu_total) {
            uint64_t dt = total - server->metrics.prev_cpu_total;
            uint64_t didle = idle >= server->metrics.prev_cpu_idle
                                 ? idle - server->metrics.prev_cpu_idle : 0;
            if (didle > dt) didle = dt; /* clamp idle<=total, avoid underflow */
            int pct = (int)llround(((double)(dt - didle) / (double)dt) * 100.0);
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
            server->metrics.cpu_pct = pct;
          }
          server->metrics.prev_cpu_total = total;
          server->metrics.prev_cpu_idle = idle;
        }
      } else if (strncmp(line, "cpu", 3) == 0 && isdigit((unsigned char)line[3])) {
        char *endp = NULL;
        long cidx = strtol(line + 3, &endp, 10);
        if (cidx >= 0 && cidx < MODERNWM_MAX_CPU_CORES && endp && *endp == ' ') {
          unsigned long long u=0, n=0, s=0, id=0, io=0, irq=0, sirq=0, st=0;
          if (sscanf(endp + 1, "%llu %llu %llu %llu %llu %llu %llu %llu",
                     &u, &n, &s, &id, &io, &irq, &sirq, &st) >= 4) {
            uint64_t total = u + n + s + id + io + irq + sirq + st;
            uint64_t idle = id + io;
            if (server->metrics.prev_core_total[cidx] > 0 &&
                total > server->metrics.prev_core_total[cidx]) {
              uint64_t dt = total - server->metrics.prev_core_total[cidx];
              uint64_t didle = idle >= server->metrics.prev_core_idle[cidx]
                                   ? idle - server->metrics.prev_core_idle[cidx] : 0;
              if (didle > dt) didle = dt; /* clamp idle<=total, avoid underflow */
              int pct = (int)llround(((double)(dt - didle) / (double)dt) * 100.0);
              if (pct < 0) pct = 0;
              if (pct > 100) pct = 100;
              server->metrics.core_pct[cidx] = pct;
            }
            server->metrics.prev_core_total[cidx] = total;
            server->metrics.prev_core_idle[cidx] = idle;
            if ((int)cidx > max_core_seen) max_core_seen = (int)cidx;
          }
        }
      } else if (strncmp(line, "intr ", 5) == 0 || strncmp(line, "ctxt ", 5) == 0) {
        break;
      }
    }
    fclose(fp);
    if (max_core_seen >= 0) {
      server->metrics.cpu_core_count = max_core_seen + 1;
    }
  }

  /* Per-core CPU frequency & hwmon temp: only poll when CPU tooltip is hovered or uninitialized */
  bool cpu_detail_needed = (server->hud_hover_action == MODERNWM_HUD_ACT_CPU_MEM) ||
                           (server->metrics.cpu_avg_mhz == 0);
  int n_cores = server->metrics.cpu_core_count;
  if (cpu_detail_needed && n_cores > 0) {
    int sum_mhz = 0, cnt_mhz = 0;
    for (int ci = 0; ci < n_cores; ci++) {
      char fpath[160];
      snprintf(fpath, sizeof(fpath),
               "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", ci);
      FILE *ffp = fopen(fpath, "r");
      if (ffp) {
        unsigned long long khz = 0;
        if (fscanf(ffp, "%llu", &khz) == 1 && khz > 0) {
          server->metrics.core_mhz[ci] = (int)(khz / 1000ULL);
          sum_mhz += server->metrics.core_mhz[ci];
          cnt_mhz++;
        }
        fclose(ffp);
      }
    }
    if (cnt_mhz == 0) {
      FILE *cfp = fopen("/proc/cpuinfo", "r");
      if (cfp) {
        char cline[256];
        int ci = -1;
        while (fgets(cline, sizeof(cline), cfp)) {
          int proc = -1;
          double mhz = 0.0;
          if (sscanf(cline, "processor : %d", &proc) == 1) {
            ci = proc;
          } else if (ci >= 0 && ci < MODERNWM_MAX_CPU_CORES &&
                     sscanf(cline, "cpu MHz : %lf", &mhz) == 1 && mhz > 0.0) {
            server->metrics.core_mhz[ci] = (int)llround(mhz);
            sum_mhz += server->metrics.core_mhz[ci];
            cnt_mhz++;
          }
        }
        fclose(cfp);
      }
    }
    if (cnt_mhz > 0) {
      server->metrics.cpu_avg_mhz = sum_mhz / cnt_mhz;
    }
  }

  /* CPU package temperature via hwmon (k10temp / coretemp / zenpower / acpitz) */
  if (cpu_detail_needed) {
    server->metrics.cpu_temp_c = 0;
    DIR *hmdir = opendir("/sys/class/hwmon");
    if (hmdir) {
      struct dirent *ent;
      while ((ent = readdir(hmdir)) != NULL) {
        if (strncmp(ent->d_name, "hwmon", 5) != 0) continue;
        char hpath[320], hname[64] = "";
        snprintf(hpath, sizeof(hpath), "/sys/class/hwmon/%s/name", ent->d_name);
        FILE *nfp = fopen(hpath, "r");
        if (!nfp) continue;
        if (fgets(hname, sizeof(hname), nfp)) {
          char *nl = strpbrk(hname, "\r\n");
          if (nl) *nl = '\0';
        }
        fclose(nfp);
        bool is_cpu_hwmon = (strcmp(hname, "k10temp") == 0 ||
                             strcmp(hname, "coretemp") == 0 ||
                             strcmp(hname, "zenpower") == 0 ||
                             strcmp(hname, "acpitz") == 0);
        if (!is_cpu_hwmon) continue;
        snprintf(hpath, sizeof(hpath), "/sys/class/hwmon/%s/temp1_input", ent->d_name);
        FILE *tfp = fopen(hpath, "r");
        if (tfp) {
          long mdeg = 0;
          if (fscanf(tfp, "%ld", &mdeg) == 1 && mdeg > 0 && mdeg < 150000) {
            server->metrics.cpu_temp_c = (int)(mdeg / 1000L);
            fclose(tfp);
            break;
          }
          fclose(tfp);
        }
      }
      closedir(hmdir);
    }
  }

  /* /proc/loadavg and /proc/uptime */
  fp = fopen("/proc/loadavg", "r");
  if (fp) {
    double l1 = 0.0;
    if (fscanf(fp, "%lf", &l1) == 1) server->metrics.load_avg_1 = l1;
    fclose(fp);
  }
  fp = fopen("/proc/uptime", "r");
  if (fp) {
    double up = 0.0;
    if (fscanf(fp, "%lf", &up) == 1) server->metrics.uptime_sec = up;
    fclose(fp);
  }

  /* /proc/meminfo (RAM & Swap) */
  fp = fopen("/proc/meminfo", "r");
  if (fp) {
    unsigned long long total_kb = 0, avail_kb = 0, swap_tot_kb = 0, swap_free_kb = 0;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
      if (sscanf(line, "MemTotal: %llu kB", &total_kb) == 1) continue;
      if (sscanf(line, "MemAvailable: %llu kB", &avail_kb) == 1) continue;
      if (sscanf(line, "SwapTotal: %llu kB", &swap_tot_kb) == 1) continue;
      if (sscanf(line, "SwapFree: %llu kB", &swap_free_kb) == 1) break;
    }
    fclose(fp);
    if (total_kb > 0) {
      server->metrics.mem_total_gb = (double)total_kb / (1024.0 * 1024.0);
      unsigned long long used_kb = total_kb > avail_kb ? total_kb - avail_kb : 0;
      server->metrics.mem_used_gb = (double)used_kb / (1024.0 * 1024.0);
    }
    server->metrics.mem_swap_total_gb = (double)swap_tot_kb / (1024.0 * 1024.0);
    unsigned long long sw_used_kb = swap_tot_kb > swap_free_kb ? swap_tot_kb - swap_free_kb : 0;
    server->metrics.mem_swap_used_gb = (double)sw_used_kb / (1024.0 * 1024.0);
  }

  /* /sys/class/power_supply/BATN */
  server->metrics.has_battery = false;
  server->metrics.bat_power_dw = -1;
  server->metrics.bat_rem_min = -1;
  DIR *pdir = opendir("/sys/class/power_supply");
  if (pdir) {
    struct dirent *ent;
    while ((ent = readdir(pdir)) != NULL) {
      if (strncmp(ent->d_name, "BAT", 3) != 0) continue;
      char cpath[320];
      snprintf(cpath, sizeof(cpath), "/sys/class/power_supply/%s/capacity", ent->d_name);
      FILE *bfp = fopen(cpath, "r");
      if (bfp) {
        int cap = 0;
        if (fscanf(bfp, "%d", &cap) == 1) {
          server->metrics.has_battery = true;
          server->metrics.bat_pct = cap;
        }
        fclose(bfp);
      }
      snprintf(cpath, sizeof(cpath), "/sys/class/power_supply/%s/status", ent->d_name);
      bool bat_discharging = false;
      bfp = fopen(cpath, "r");
      if (bfp) {
        char st[32] = "";
        if (fgets(st, sizeof(st), bfp)) {
          server->metrics.bat_charging = (strncmp(st, "Charging", 8) == 0);
          bat_discharging = (strncmp(st, "Discharging", 11) == 0);
        }
        fclose(bfp);
      }
      if (server->metrics.has_battery) {
        unsigned long long p_uw = 0, en_uwh = 0, volt_uv = 0, curr_ua = 0, chg_uah = 0;
        snprintf(cpath, sizeof(cpath), "/sys/class/power_supply/%s/power_now", ent->d_name);
        if ((bfp = fopen(cpath, "r")) != NULL) {
          if (fscanf(bfp, "%llu", &p_uw) != 1) p_uw = 0;
          fclose(bfp);
        }
        if (p_uw == 0) {
          snprintf(cpath, sizeof(cpath), "/sys/class/power_supply/%s/current_now", ent->d_name);
          if ((bfp = fopen(cpath, "r")) != NULL) {
            if (fscanf(bfp, "%llu", &curr_ua) != 1) curr_ua = 0;
            fclose(bfp);
          }
          snprintf(cpath, sizeof(cpath), "/sys/class/power_supply/%s/voltage_now", ent->d_name);
          if ((bfp = fopen(cpath, "r")) != NULL) {
            if (fscanf(bfp, "%llu", &volt_uv) != 1) volt_uv = 0;
            fclose(bfp);
          }
          if (curr_ua > 0 && volt_uv > 0) {
            p_uw = (curr_ua / 1000ULL) * (volt_uv / 1000ULL);
          }
        }
        if (p_uw > 0) {
          server->metrics.bat_power_dw = (int)(p_uw / 100000ULL);
          snprintf(cpath, sizeof(cpath), "/sys/class/power_supply/%s/energy_now", ent->d_name);
          if ((bfp = fopen(cpath, "r")) != NULL) {
            if (fscanf(bfp, "%llu", &en_uwh) != 1) en_uwh = 0;
            fclose(bfp);
          }
          if (en_uwh == 0 && volt_uv > 0) {
            snprintf(cpath, sizeof(cpath), "/sys/class/power_supply/%s/charge_now", ent->d_name);
            if ((bfp = fopen(cpath, "r")) != NULL) {
              if (fscanf(bfp, "%llu", &chg_uah) == 1 && chg_uah > 0) {
                en_uwh = (chg_uah / 1000ULL) * (volt_uv / 1000ULL);
              }
              fclose(bfp);
            }
          }
          if (en_uwh > 0 && bat_discharging) {
            server->metrics.bat_rem_min = (int)((en_uwh * 60ULL) / p_uw);
          }
        }
        break;
      }
    }
    closedir(pdir);
  }

  /* /sys/class/net/<iface>/operstate + Wi-Fi signal + link speed + IPv4 */
  server->metrics.net_up = false;
  server->metrics.net_is_wifi = false;
  server->metrics.net_signal_pct = 0;
  server->metrics.net_signal_dbm = 0;
  server->metrics.net_speed_mbps = 0;
  server->metrics.net_iface[0] = '\0';
  server->metrics.net_ipv4[0] = '\0';
  DIR *ndir = opendir("/sys/class/net");
  if (ndir) {
    struct dirent *ent;
    while ((ent = readdir(ndir)) != NULL) {
      if (ent->d_name[0] == '.' || strcmp(ent->d_name, "lo") == 0) continue;
      char npath[320];
      snprintf(npath, sizeof(npath), "/sys/class/net/%s/operstate", ent->d_name);
      FILE *nfp = fopen(npath, "r");
      if (nfp) {
        char state[32] = "";
        if (fgets(state, sizeof(state), nfp) && strncmp(state, "up", 2) == 0) {
          server->metrics.net_up = true;
          snprintf(server->metrics.net_iface, sizeof(server->metrics.net_iface),
                   "%.18s", ent->d_name);
          snprintf(npath, sizeof(npath), "/sys/class/net/%s/wireless", ent->d_name);
          struct stat wst;
          server->metrics.net_is_wifi = (stat(npath, &wst) == 0);
          if (!server->metrics.net_is_wifi) {
            snprintf(npath, sizeof(npath), "/sys/class/net/%s/speed", ent->d_name);
            FILE *sfp = fopen(npath, "r");
            if (sfp) {
              int sp = 0;
              if (fscanf(sfp, "%d", &sp) == 1 && sp > 0) {
                server->metrics.net_speed_mbps = sp;
              }
              fclose(sfp);
            }
          }
          fclose(nfp);
          break;
        }
        fclose(nfp);
      }
    }
    closedir(ndir);
  }
  if (!server->metrics.net_up || !server->metrics.net_is_wifi) {
    server->metrics.net_ssid[0] = '\0';
  }
  if (server->metrics.net_up && server->metrics.net_iface[0]) {
    struct ifaddrs *ifap = NULL;
    if (getifaddrs(&ifap) == 0) {
      for (struct ifaddrs *ifa = ifap; ifa != NULL; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if (strcmp(ifa->ifa_name, server->metrics.net_iface) == 0) {
          const struct sockaddr_in *sin = (const struct sockaddr_in *)ifa->ifa_addr;
          inet_ntop(AF_INET, &sin->sin_addr, server->metrics.net_ipv4,
                    sizeof(server->metrics.net_ipv4));
          break;
        }
      }
      freeifaddrs(ifap);
    }
    if (server->metrics.net_is_wifi) {
      FILE *wfp = fopen("/proc/net/wireless", "r");
      if (wfp) {
        char wline[256];
        while (fgets(wline, sizeof(wline), wfp)) {
          char *col = strchr(wline, ':');
          if (!col) continue;
          *col = '\0';
          char *ifname = wline;
          while (*ifname == ' ' || *ifname == '\t') ifname++;
          if (strcmp(ifname, server->metrics.net_iface) == 0) {
            int status = 0;
            double link_q = 0.0, level_dbm = 0.0;
            if (sscanf(col + 1, "%d %lf %lf", &status, &link_q, &level_dbm) >= 3) {
              int pct = (int)llround((link_q / 70.0) * 100.0);
              if (pct < 0) pct = 0;
              if (pct > 100) pct = 100;
              server->metrics.net_signal_pct = pct;
              server->metrics.net_signal_dbm = (int)llround(level_dbm);
            }
            break;
          }
        }
        fclose(wfp);
      }
      if (now_ms - server->metrics.last_net_probe_ms >= 5000LL) {
        server->metrics.last_net_probe_ms = now_ms;
        trigger_wifi_probe_async(server);
      }
    }
  }

  /* GPU utilization% across amdgpu, radeon, Intel, NVIDIA (throttled to avoid SMU wake spikes) */
  bool gpu_hovered = (server->hud_hover_action == MODERNWM_HUD_ACT_GPU);
  long long gpu_interval = gpu_hovered ? 1000LL : 2000LL;
  if (server->status_bar_show_gpu &&
      (server->last_gpu_sysfs_ms == 0 || (now_ms - server->last_gpu_sysfs_ms) >= gpu_interval)) {
    server->last_gpu_sysfs_ms = now_ms;
    int best_gpu_prio = 0;
    int best_gpu_pct = 0;
    char best_gpu_vendor[32] = "";
    int best_gpu_sclk_mhz = 0;
    int best_gpu_temp_c = 0;
    int best_gpu_power_dw = -1;
    unsigned long long best_vram_used_mb = 0;
    unsigned long long best_vram_total_mb = 0;

    DIR *gdir = opendir("/sys/class/drm");
    if (gdir) {
      struct dirent *ent;
      while ((ent = readdir(gdir)) != NULL) {
        if (strncmp(ent->d_name, "card", 4) != 0 || strchr(ent->d_name, '-') != NULL) continue;
        if (!isdigit((unsigned char)ent->d_name[4])) continue;

        char gpath[1024];
        snprintf(gpath, sizeof(gpath), "/sys/class/drm/%s/device/vendor", ent->d_name);
        FILE *vfp = fopen(gpath, "r");
        if (!vfp) continue;
        unsigned int vendor_id = 0;
        if (fscanf(vfp, "%x", &vendor_id) != 1) vendor_id = 0;
        fclose(vfp);
        if (vendor_id == 0) continue;

        const char *vname = (vendor_id == 0x1002u) ? "AMD RADEON"
                          : ((vendor_id == 0x8086u) ? "INTEL GPU"
                          : ((vendor_id == 0x10deu) ? "NVIDIA GPU" : "GPU"));

        snprintf(gpath, sizeof(gpath), "/sys/class/drm/%s/device/power/runtime_status", ent->d_name);
        FILE *rfp = fopen(gpath, "r");
        if (rfp) {
          char rstat[32] = "";
          bool is_susp = (fgets(rstat, sizeof(rstat), rfp) && strncmp(rstat, "suspended", 9) == 0);
          fclose(rfp);
          if (is_susp) {
            if (best_gpu_prio < 1) {
              best_gpu_prio = 1;
              best_gpu_pct = 0;
              snprintf(best_gpu_vendor, sizeof(best_gpu_vendor), "%s", vname);
            }
            continue;
          }
        }

        int card_prio = 0;
        int card_pct = 0;
        int card_sclk_mhz = 0;
        int card_temp_c = 0;
        int card_power_dw = -1;
        unsigned long long card_vram_used_mb = 0;
        unsigned long long card_vram_total_mb = 0;

        const char *busy_paths[3] = {
            "/sys/class/drm/%s/device/gpu_busy_percent",
            "/sys/class/drm/%s/device/utilization",
            "/sys/class/drm/%s/device/busy_percent",
        };
        for (int bi = 0; bi < 3; bi++) {
          snprintf(gpath, sizeof(gpath), busy_paths[bi], ent->d_name);
          FILE *gfp = fopen(gpath, "r");
          if (gfp) {
            int gp = -1;
            if (fscanf(gfp, "%d", &gp) == 1 && gp >= 0 && gp <= 100) {
              card_prio = 4;
              card_pct = gp;
            }
            fclose(gfp);
            if (card_prio >= 4) break;
          }
        }

        if (card_prio == 0 && vendor_id == 0x1002u) {
          snprintf(gpath, sizeof(gpath), "/sys/class/drm/%s/device/mem_busy_percent", ent->d_name);
          FILE *mfp = fopen(gpath, "r");
          if (mfp) {
            int gp = -1;
            if (fscanf(mfp, "%d", &gp) == 1 && gp >= 0 && gp <= 100) {
              card_prio = 3;
              card_pct = gp;
            }
            fclose(mfp);
          }
        }

        if (card_prio == 0 && vendor_id == 0x1002u) {
          int card_num = atoi(ent->d_name + 4);
          const char *pm_names[2] = {"amdgpu_pm_info", "radeon_pm_info"};
          for (int pi = 0; pi < 2 && card_prio == 0; pi++) {
            snprintf(gpath, sizeof(gpath), "/sys/kernel/debug/dri/%d/%s", card_num, pm_names[pi]);
            FILE *pfp = fopen(gpath, "r");
            if (pfp) {
              char pline[256];
              while (fgets(pline, sizeof(pline), pfp)) {
                int gp = -1;
                if (sscanf(pline, " GPU Load: %d %%", &gp) == 1 ||
                    sscanf(pline, "GPU Load: %d%%", &gp) == 1) {
                  if (gp >= 0 && gp <= 100) {
                    card_prio = 3;
                    card_pct = gp;
                    break;
                  }
                }
              }
              fclose(pfp);
            }
          }
        }

        /* Only query heavy SMU/DPM/VRAM/hwmon telemetry when hovered or needed as fallback */
        bool need_detail = gpu_hovered || (card_prio == 0);

        if (vendor_id == 0x1002u && need_detail) {
          snprintf(gpath, sizeof(gpath), "/sys/class/drm/%s/device/pp_dpm_sclk", ent->d_name);
          FILE *dfp = fopen(gpath, "r");
          if (dfp) {
            char dline[160];
            int min_mhz = 0, max_mhz = 0, cur_mhz = 0;
            int min_idx = -1, max_idx = -1, cur_idx = -1;
            while (fgets(dline, sizeof(dline), dfp)) {
              int idx = -1, mhz = 0;
              if (sscanf(dline, " %d: %d", &idx, &mhz) == 2 && mhz > 0) {
                if (min_mhz == 0 || mhz < min_mhz) min_mhz = mhz;
                if (mhz > max_mhz) max_mhz = mhz;
                if (min_idx < 0 || idx < min_idx) min_idx = idx;
                if (idx > max_idx) max_idx = idx;
                if (strchr(dline, '*') != NULL) {
                  cur_mhz = mhz;
                  cur_idx = idx;
                }
              }
            }
            fclose(dfp);
            if (cur_mhz > 0) card_sclk_mhz = cur_mhz;
            if (card_prio == 0) {
              if (cur_mhz > 0 && max_mhz > min_mhz) {
                int gp = (int)llround(((double)(cur_mhz - min_mhz) / (double)(max_mhz - min_mhz)) * 100.0);
                card_prio = 2;
                card_pct = gp < 0 ? 0 : (gp > 100 ? 100 : gp);
              } else if (cur_idx >= 0 && max_idx > min_idx) {
                int gp = (int)llround(((double)(cur_idx - min_idx) / (double)(max_idx - min_idx)) * 100.0);
                card_prio = 2;
                card_pct = gp < 0 ? 0 : (gp > 100 ? 100 : gp);
              } else if (cur_mhz > 0) {
                card_prio = 2;
                card_pct = 0;
              }
            }
          }

          if (gpu_hovered) {
            snprintf(gpath, sizeof(gpath), "/sys/class/drm/%s/device/mem_info_vram_total", ent->d_name);
            FILE *vtfp = fopen(gpath, "r");
            if (vtfp) {
              unsigned long long vb = 0;
              if (fscanf(vtfp, "%llu", &vb) == 1 && vb > 0) {
                card_vram_total_mb = vb / (1024ULL * 1024ULL);
              }
              fclose(vtfp);
            }
            snprintf(gpath, sizeof(gpath), "/sys/class/drm/%s/device/mem_info_vram_used", ent->d_name);
            FILE *vufp = fopen(gpath, "r");
            if (vufp) {
              unsigned long long vb = 0;
              if (fscanf(vufp, "%llu", &vb) == 1) {
                card_vram_used_mb = vb / (1024ULL * 1024ULL);
              }
              fclose(vufp);
            }
          }
        }

        if (need_detail) {
          char hwdir_path[384];
          snprintf(hwdir_path, sizeof(hwdir_path), "/sys/class/drm/%s/device/hwmon", ent->d_name);
          DIR *hdir = opendir(hwdir_path);
          if (hdir) {
            struct dirent *hent;
            while ((hent = readdir(hdir)) != NULL) {
              if (strncmp(hent->d_name, "hwmon", 5) != 0) continue;
              if (gpu_hovered) {
                snprintf(gpath, sizeof(gpath), "%s/%s/temp1_input", hwdir_path, hent->d_name);
                FILE *tfp = fopen(gpath, "r");
                if (tfp) {
                  long mdeg = 0;
                  if (fscanf(tfp, "%ld", &mdeg) == 1 && mdeg > 0 && mdeg < 150000) {
                    card_temp_c = (int)(mdeg / 1000L);
                  }
                  fclose(tfp);
                }
                snprintf(gpath, sizeof(gpath), "%s/%s/power1_average", hwdir_path, hent->d_name);
                FILE *pfp = fopen(gpath, "r");
                if (!pfp) {
                  snprintf(gpath, sizeof(gpath), "%s/%s/power1_input", hwdir_path, hent->d_name);
                  pfp = fopen(gpath, "r");
                }
                if (pfp) {
                  unsigned long long uw = 0;
                  if (fscanf(pfp, "%llu", &uw) == 1 && uw > 0) {
                    card_power_dw = (int)(uw / 100000ULL);
                  }
                  fclose(pfp);
                }
              }
              if (gpu_hovered || (card_prio == 0 && vendor_id == 0x1002u)) {
                snprintf(gpath, sizeof(gpath), "%s/%s/freq1_input", hwdir_path, hent->d_name);
                FILE *ffp = fopen(gpath, "r");
                if (ffp) {
                  unsigned long long cur_hz = 0, min_hz = 0, max_hz = 0;
                  bool got_cur = (fscanf(ffp, "%llu", &cur_hz) == 1 && cur_hz > 0);
                  fclose(ffp);
                  if (got_cur) {
                    if (card_sclk_mhz == 0) card_sclk_mhz = (int)(cur_hz / 1000000ULL);
                    if (card_prio == 0 && vendor_id == 0x1002u) {
                      snprintf(gpath, sizeof(gpath), "%s/%s/freq1_min", hwdir_path, hent->d_name);
                      FILE *minfp = fopen(gpath, "r");
                      if (minfp) {
                        if (fscanf(minfp, "%llu", &min_hz) != 1) min_hz = 0;
                        fclose(minfp);
                      }
                      snprintf(gpath, sizeof(gpath), "%s/%s/freq1_max", hwdir_path, hent->d_name);
                      FILE *maxfp = fopen(gpath, "r");
                      if (maxfp) {
                        if (fscanf(maxfp, "%llu", &max_hz) != 1) max_hz = 0;
                        fclose(maxfp);
                      }
                      if (server->metrics.gpu_sclk_min_hz == 0 || cur_hz < server->metrics.gpu_sclk_min_hz) {
                        server->metrics.gpu_sclk_min_hz = cur_hz;
                      }
                      if (cur_hz > server->metrics.gpu_sclk_max_hz) {
                        server->metrics.gpu_sclk_max_hz = cur_hz;
                      }
                      if (min_hz == 0) min_hz = server->metrics.gpu_sclk_min_hz;
                      if (max_hz == 0) max_hz = server->metrics.gpu_sclk_max_hz;
                      if (max_hz > min_hz) {
                        int gp = (int)llround(((double)(cur_hz - min_hz) / (double)(max_hz - min_hz)) * 100.0);
                        card_pct = gp < 0 ? 0 : (gp > 100 ? 100 : gp);
                      } else {
                        card_pct = 0;
                      }
                      card_prio = 2;
                    }
                  }
                }
              }
              break;
            }
            closedir(hdir);
          }
        }

        if (vendor_id == 0x8086u && need_detail) {
          snprintf(gpath, sizeof(gpath), "/sys/class/drm/%s/gt_cur_freq_mhz", ent->d_name);
          FILE *cfp = fopen(gpath, "r");
          if (!cfp) {
            snprintf(gpath, sizeof(gpath), "/sys/class/drm/%s/gt/gt0/rps_cur_freq_mhz", ent->d_name);
            cfp = fopen(gpath, "r");
          }
          if (cfp) {
            int cur_mhz = 0, max_mhz = 0, min_mhz = 0;
            bool got_cur = (fscanf(cfp, "%d", &cur_mhz) == 1);
            fclose(cfp);
            if (got_cur && cur_mhz > 0 && card_sclk_mhz == 0) card_sclk_mhz = cur_mhz;
            if (card_prio == 0) {
              snprintf(gpath, sizeof(gpath), "/sys/class/drm/%s/gt_max_freq_mhz", ent->d_name);
              FILE *mfp = fopen(gpath, "r");
              if (!mfp) {
                snprintf(gpath, sizeof(gpath), "/sys/class/drm/%s/gt/gt0/rps_max_freq_mhz", ent->d_name);
                mfp = fopen(gpath, "r");
              }
              if (mfp) {
                if (fscanf(mfp, "%d", &max_mhz) != 1) max_mhz = 0;
                fclose(mfp);
              }
              snprintf(gpath, sizeof(gpath), "/sys/class/drm/%s/gt_RPn_freq_mhz", ent->d_name);
              FILE *nfp = fopen(gpath, "r");
              if (nfp) {
                if (fscanf(nfp, "%d", &min_mhz) != 1) min_mhz = 0;
                fclose(nfp);
              }
              if (got_cur && max_mhz > min_mhz) {
                int gp = (int)llround(((double)(cur_mhz - min_mhz) / (double)(max_mhz - min_mhz)) * 100.0);
                card_prio = 2;
                card_pct = gp < 0 ? 0 : (gp > 100 ? 100 : gp);
              }
            }
          }
        }

        if (card_prio > best_gpu_prio || (card_prio == best_gpu_prio && card_pct > best_gpu_pct)) {
          best_gpu_prio = card_prio;
          best_gpu_pct = card_pct;
          snprintf(best_gpu_vendor, sizeof(best_gpu_vendor), "%s", vname);
          best_gpu_sclk_mhz = card_sclk_mhz;
          best_gpu_temp_c = card_temp_c;
          best_gpu_power_dw = card_power_dw;
          best_vram_used_mb = card_vram_used_mb;
          best_vram_total_mb = card_vram_total_mb;
        }
      }
      closedir(gdir);
    }
    if (best_gpu_prio > 0) {
      server->metrics.gpu_pct = best_gpu_pct;
      server->metrics.has_gpu = true;
      snprintf(server->metrics.gpu_vendor_name, sizeof(server->metrics.gpu_vendor_name),
               "%s", best_gpu_vendor);
      if (gpu_hovered || best_gpu_sclk_mhz > 0) {
        server->metrics.gpu_sclk_mhz = best_gpu_sclk_mhz;
      }
      if (gpu_hovered) {
        server->metrics.gpu_temp_c = best_gpu_temp_c;
        server->metrics.gpu_power_dw = best_gpu_power_dw;
        server->metrics.gpu_vram_used_mb = best_vram_used_mb;
        server->metrics.gpu_vram_total_mb = best_vram_total_mb;
      }
    }
    if (best_gpu_prio < 2 && (now_ms - server->metrics.last_gpu_poll_ms >= 5000LL)) {
      server->metrics.last_gpu_poll_ms = now_ms;
      trigger_gpu_probe_async(server);
    }
  }

  if (server->status_bar_enabled && server->status_bar_show_bluetooth) {
    bool bt_present = false;
    bool bt_powered = false;
    DIR *bdir = opendir("/sys/class/bluetooth");
    if (bdir) {
      struct dirent *ent;
      while ((ent = readdir(bdir)) != NULL) {
        if (strncmp(ent->d_name, "hci", 3) == 0) {
          bt_present = true;
          bt_powered = true;
          break;
        }
      }
      closedir(bdir);
    }
    if (bt_present) {
      DIR *rdir = opendir("/sys/class/rfkill");
      if (rdir) {
        struct dirent *ent;
        while ((ent = readdir(rdir)) != NULL) {
          if (strncmp(ent->d_name, "rfkill", 6) != 0) continue;
          char rpath[320], rtype[32] = "";
          snprintf(rpath, sizeof(rpath), "/sys/class/rfkill/%s/type", ent->d_name);
          FILE *tfp = fopen(rpath, "r");
          if (!tfp) continue;
          bool is_bt = (fgets(rtype, sizeof(rtype), tfp) && strncmp(rtype, "bluetooth", 9) == 0);
          fclose(tfp);
          if (is_bt) {
            int soft = 0, hard = 0;
            snprintf(rpath, sizeof(rpath), "/sys/class/rfkill/%s/soft", ent->d_name);
            FILE *sfp = fopen(rpath, "r");
            if (sfp) { if (fscanf(sfp, "%d", &soft) != 1) soft = 0; fclose(sfp); }
            snprintf(rpath, sizeof(rpath), "/sys/class/rfkill/%s/hard", ent->d_name);
            FILE *hfp = fopen(rpath, "r");
            if (hfp) { if (fscanf(hfp, "%d", &hard) != 1) hard = 0; fclose(hfp); }
            bt_powered = (soft == 0 && hard == 0);
            break;
          }
        }
        closedir(rdir);
      }
    }
    server->metrics.bt_present = bt_present;
    server->metrics.bt_powered = bt_powered;
  }

  if (server->status_bar_enabled && server->status_bar_show_volume &&
      (now_ms - server->metrics.last_vol_poll_ms >= 5000LL)) {
    server->metrics.last_vol_poll_ms = now_ms;
    trigger_volume_probe_async(server);
  }
}

