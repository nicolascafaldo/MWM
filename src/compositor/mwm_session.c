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

#include "mwm_internal.h"
/* Blocking waitpid that retries on EINTR. */
static pid_t waitpid_retry(pid_t pid, int *status, int options) {
  pid_t r;
  do { r = waitpid(pid, status, options); } while (r < 0 && errno == EINTR);
  return r;
}

/* Terminal flag for running a command: gnome-terminal/kgx/ptyxis use "--",
 * others use "-e". Shared across all terminal spawn paths. */
static const char *terminal_cmd_flag(const char *term) {
  if (term && (strcmp(term, "gnome-terminal") == 0 || strcmp(term, "kgx") == 0 ||
              strcmp(term, "ptyxis") == 0)) {
    return "--";
  }
  return "-e";
}

#include <sys/syscall.h>

struct wlr_surface *window_surface(const struct modernwm_window *p) {
  if (!p) return NULL;
#ifdef MODERNWM_HAS_XWAYLAND
  if (p->is_xwayland) {
    return p->xwayland_surface ? p->xwayland_surface->surface : NULL;
  }
#endif
  return (p->xdg_toplevel && p->xdg_toplevel->base) ? p->xdg_toplevel->base->surface : NULL;
}

const char *window_app_id(const struct modernwm_window *p) {
  if (!p) return "";
#ifdef MODERNWM_HAS_XWAYLAND
  if (p->is_xwayland) {
    return (p->xwayland_surface && p->xwayland_surface->class) ? p->xwayland_surface->class : "";
  }
#endif
  return (p->xdg_toplevel && p->xdg_toplevel->app_id) ? p->xdg_toplevel->app_id : "";
}

const char *window_title_str(const struct modernwm_window *p) {
  if (!p) return "";
#ifdef MODERNWM_HAS_XWAYLAND
  if (p->is_xwayland) {
    return (p->xwayland_surface && p->xwayland_surface->title) ? p->xwayland_surface->title : "";
  }
#endif
  return (p->xdg_toplevel && p->xdg_toplevel->title) ? p->xdg_toplevel->title : "";
}

void window_set_activated(struct modernwm_window *p, bool activated) {
  if (!p) return;
#ifdef MODERNWM_HAS_XWAYLAND
  if (p->is_xwayland) {
    if (p->xwayland_surface) {
      wlr_xwayland_surface_activate(p->xwayland_surface, activated);
      if (activated) {
        wlr_xwayland_surface_restack(p->xwayland_surface, NULL, XCB_STACK_MODE_ABOVE);
      }
    }
    return;
  }
#endif
  if (p->xdg_toplevel) {
    wlr_xdg_toplevel_set_activated(p->xdg_toplevel, activated);
  }
}

void window_send_close(struct modernwm_window *p) {
  if (!p) return;
#ifdef MODERNWM_HAS_XWAYLAND
  if (p->is_xwayland) {
    if (p->xwayland_surface) {
      wlr_xwayland_surface_close(p->xwayland_surface);
    }
    return;
  }
#endif
  if (p->xdg_toplevel) {
    wlr_xdg_toplevel_send_close(p->xdg_toplevel);
  }
}

void window_get_box(const struct modernwm_window *p, struct wlr_box *box) {
  memset(box, 0, sizeof(*box));
  if (!p) return;
#ifdef MODERNWM_HAS_XWAYLAND
  if (p->is_xwayland) {
    if (p->xwayland_surface && p->xwayland_surface->surface) {
      wlr_surface_get_extents(p->xwayland_surface->surface, box);
    } else if (p->xwayland_surface) {
      box->width = p->xwayland_surface->width;
      box->height = p->xwayland_surface->height;
    }
    return;
  }
#endif
  if (p->xdg_toplevel && p->xdg_toplevel->base) {
    modernwm_xdg_surface_get_geometry(p->xdg_toplevel->base, box);
  }
}

void window_update_clip(struct modernwm_window *p) {
  if (!p) return;
  bool clip_tiled = p->mapped && !p->is_override_redirect && !p->is_floating &&
                    p->server && p->server->autotile_enabled && p->has_tile_rect &&
                    p->tile_w > 0 && p->tile_h > 0;
#ifdef MODERNWM_HAS_XWAYLAND
  if (p->is_xwayland) {
    if (!p->xsurface_scene_tree) return;
    struct wlr_box clip = {
        .x = 0,
        .y = 0,
        .width = clip_tiled ? p->tile_w : 0,
        .height = clip_tiled ? p->tile_h : 0,
    };
    if (p->last_clip_active == clip_tiled &&
        (!clip_tiled || (p->last_clip_box.x == clip.x && p->last_clip_box.y == clip.y &&
                         p->last_clip_box.width == clip.width &&
                         p->last_clip_box.height == clip.height))) {
      return;
    }
    p->last_clip_active = clip_tiled;
    p->last_clip_box = clip;
    if (clip_tiled) {
      wlr_scene_subsurface_tree_set_clip(&p->xsurface_scene_tree->node, &clip);
    } else {
      wlr_scene_subsurface_tree_set_clip(&p->xsurface_scene_tree->node, NULL);
    }
    return;
  }
#endif
  if (!p->xdg_scene_tree) return;
  if (p->xdg_scene_tree->node.x != 0 || p->xdg_scene_tree->node.y != 0) {
    wlr_scene_node_set_position(&p->xdg_scene_tree->node, 0, 0);
  }
  if (clip_tiled && p->xdg_toplevel && p->xdg_toplevel->base) {
    struct wlr_box geo = {0};
    modernwm_xdg_surface_get_geometry(p->xdg_toplevel->base, &geo);
    struct wlr_box clip = {
        .x = geo.x,
        .y = geo.y,
        .width = p->tile_w,
        .height = p->tile_h,
    };
    if (p->last_clip_active &&
        p->last_clip_box.x == clip.x && p->last_clip_box.y == clip.y &&
        p->last_clip_box.width == clip.width && p->last_clip_box.height == clip.height) {
      return;
    }
    p->last_clip_active = true;
    p->last_clip_box = clip;
    struct wlr_scene_node *child;
    wl_list_for_each(child, &p->xdg_scene_tree->children, link) {
      if (child->type == WLR_SCENE_NODE_TREE) {
        wlr_scene_subsurface_tree_set_clip(child, &clip);
      }
    }
  } else {
    if (!p->last_clip_active) return;
    p->last_clip_active = false;
    p->last_clip_box = (struct wlr_box){0};
    struct wlr_scene_node *child;
    wl_list_for_each(child, &p->xdg_scene_tree->children, link) {
      if (child->type == WLR_SCENE_NODE_TREE) {
        wlr_scene_subsurface_tree_set_clip(child, NULL);
      }
    }
  }
}

uint32_t window_configure_box(struct modernwm_window *p, int x, int y, int w, int h, bool tiled) {
  if (!p) return 0;
#ifdef MODERNWM_HAS_XWAYLAND
  if (p->is_xwayland) {
    if (p->xwayland_surface) {
      if (!p->has_cfg || p->last_cfg_x != x || p->last_cfg_y != y ||
          p->last_cfg_w != w || p->last_cfg_h != h) {
        wlr_xwayland_surface_configure(p->xwayland_surface,
                                       (int16_t)x, (int16_t)y,
                                       (uint16_t)w, (uint16_t)h);
        p->last_cfg_x = x;
        p->last_cfg_y = y;
        p->last_cfg_w = w;
        p->last_cfg_h = h;
        p->last_cfg_tiled = tiled;
        p->has_cfg = true;
      }
    }
    return 0;
  }
#endif
  if (p->xdg_toplevel) {
    if (!p->has_cfg || p->last_cfg_w != w || p->last_cfg_h != h ||
        p->last_cfg_tiled != tiled) {
      wlr_xdg_toplevel_set_bounds(p->xdg_toplevel, w, h);
      wlr_xdg_toplevel_set_tiled(p->xdg_toplevel,
                                 tiled ? (WLR_EDGE_TOP | WLR_EDGE_BOTTOM |
                                          WLR_EDGE_LEFT | WLR_EDGE_RIGHT)
                                       : WLR_EDGE_NONE);
      if (tiled) {
        wlr_xdg_toplevel_set_maximized(p->xdg_toplevel, false);
      }
      uint32_t serial = wlr_xdg_toplevel_set_size(p->xdg_toplevel, w, h);
      p->last_cfg_x = x;
      p->last_cfg_y = y;
      p->last_cfg_w = w;
      p->last_cfg_h = h;
      p->last_cfg_tiled = tiled;
      p->has_cfg = true;
      return serial;
    }
  }
  return 0;
}

static void sync_output_geometry(struct modernwm_output *out) {
  if (!out || !out->server || !out->wlr_output) return;
  struct wlr_box box = {0};
  if (out->wlr_output->enabled && out->server->output_layout) {
    wlr_output_layout_get_box(out->server->output_layout, out->wlr_output, &box);
  }
  if (box.width > 0 && box.height > 0) {
    out->geometry = box;
  } else {
    memset(&out->geometry, 0, sizeof(out->geometry));
  }
  out->scale = (out->wlr_output->scale > 0.0f) ? out->wlr_output->scale : 1.0f;
}


void sync_all_outputs_geometry(struct modernwm_server *server) {
  if (!server) return;
  float max_scale = 1.0f;
  enum wl_output_transform primary_transform = WL_OUTPUT_TRANSFORM_NORMAL;
  bool have_primary = false;
  struct modernwm_output *out;
  wl_list_for_each(out, &server->outputs, link) {
    sync_output_geometry(out);
    if (out->wlr_output && out->wlr_output->enabled) {
      if (!have_primary || out->scale > max_scale) {
        primary_transform = out->wlr_output->transform;
        have_primary = true;
      }
      if (out->scale > max_scale) {
        max_scale = out->scale;
      }
    }
    if (server->cursor_mgr && out->wlr_output && out->wlr_output->enabled &&
        out->scale > 0.0f) {
      wlr_xcursor_manager_load(server->cursor_mgr, out->scale);
    }
  }
  if (server->cursor_mgr && max_scale > 1.0f) {
    wlr_xcursor_manager_load(server->cursor_mgr, max_scale);
  }

  struct wlr_box total = {0};
  if (server->output_layout) {
    wlr_output_layout_get_box(server->output_layout, NULL, &total);
  }
  if (total.width > 0 && total.height > 0) {
    server->layout_box = total;
  } else {
    server->layout_box = (struct wlr_box){.x = 0, .y = 0, .width = 1600, .height = 960};
  }
  if (server->backdrop_rect) {
    wlr_scene_node_set_position(&server->backdrop_rect->node,
                                server->layout_box.x, server->layout_box.y);
    wlr_scene_rect_set_size(server->backdrop_rect,
                            server->layout_box.width, server->layout_box.height);
  }
  if (server->lock_bg_rect) {
    wlr_scene_node_set_position(&server->lock_bg_rect->node,
                                server->layout_box.x, server->layout_box.y);
    wlr_scene_rect_set_size(server->lock_bg_rect,
                            server->layout_box.width, server->layout_box.height);
  }
  struct modernwm_lock_surface *ls;
  wl_list_for_each(ls, &server->lock_surfaces, link) {
    if (!ls->lock_surface) continue;
    struct wlr_box lb = server->layout_box;
    if (ls->lock_surface->output && server->output_layout) {
      struct wlr_box ob = {0};
      wlr_output_layout_get_box(server->output_layout, ls->lock_surface->output, &ob);
      if (ob.width > 0 && ob.height > 0) lb = ob;
    }
    if (ls->scene_tree) {
      wlr_scene_node_set_position(&ls->scene_tree->node, lb.x, lb.y);
    }
    wlr_session_lock_surface_v1_configure(ls->lock_surface,
                                          (uint32_t)(lb.width > 0 ? lb.width : 1600),
                                          (uint32_t)(lb.height > 0 ? lb.height : 960));
  }
  sync_output_manager_config(server);
#ifdef MODERNWM_HAS_XWAYLAND
  if (server->xwayland && getenv("DISPLAY")) {
    int dpi = (int)llround(96.0f * max_scale);
    if (dpi < 96) dpi = 96;
    if (dpi > 384) dpi = 384;
    const char *rgba = "rgb";
    if (primary_transform == WL_OUTPUT_TRANSFORM_90 ||
        primary_transform == WL_OUTPUT_TRANSFORM_FLIPPED_90) {
      rgba = "vrgb";
    } else if (primary_transform == WL_OUTPUT_TRANSFORM_270 ||
               primary_transform == WL_OUTPUT_TRANSFORM_FLIPPED_270) {
      rgba = "vbgr";
    } else if (primary_transform == WL_OUTPUT_TRANSFORM_180 ||
               primary_transform == WL_OUTPUT_TRANSFORM_FLIPPED) {
      rgba = "bgr";
    }
    if (dpi != server->last_xft_dpi || strcmp(rgba, server->last_xft_rgba) != 0) {
      server->last_xft_dpi = dpi;
      snprintf(server->last_xft_rgba, sizeof(server->last_xft_rgba), "%s", rgba);
      int csz = server->cursor_size > 0 ? server->cursor_size : 24;
      merge_xwayland_xrdb(dpi, rgba, csz, server->cursor_theme, false);
    }
  }
#endif
}

void sanitize_cursor_theme_name(char *dst, size_t dst_sz, const char *src) {
  if (!dst || dst_sz == 0) return;
  dst[0] = '\0';
  if (!src) return;
  size_t out = 0;
  for (size_t i = 0; src[i] != '\0' && out + 1 < dst_sz; i++) {
    unsigned char c = (unsigned char)src[i];
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-') {
      dst[out++] = (char)c;
    }
  }
  dst[out] = '\0';
}

void merge_xwayland_xrdb(int dpi, const char *rgba, int cursor_size,
                         const char *cursor_theme, bool run_xhost_root) {
  (void)run_xhost_root;
  char safe_theme[64];
  sanitize_cursor_theme_name(safe_theme, sizeof(safe_theme), cursor_theme);
  const char *safe_rgba = (rgba && rgba[0]) ? rgba : "rgb";
  if (cursor_size < 12 || cursor_size > 96) cursor_size = 24;

  char payload[320];
  int plen = 0;
  if (safe_theme[0]) {
    plen = snprintf(payload, sizeof(payload),
                    "Xft.dpi: %d\nXft.antialias: 1\nXft.hintstyle: hintslight\n"
                    "Xft.rgba: %s\nXcursor.size: %d\nXcursor.theme: %.48s\n",
                    dpi, safe_rgba, cursor_size, safe_theme);
  } else {
    plen = snprintf(payload, sizeof(payload),
                    "Xft.dpi: %d\nXft.antialias: 1\nXft.hintstyle: hintslight\n"
                    "Xft.rgba: %s\nXcursor.size: %d\n",
                    dpi, safe_rgba, cursor_size);
  }
  if (plen <= 0 || (size_t)plen >= sizeof(payload)) return;

  pid_t p = fork();
  if (p == 0) {
    setsid();
    pid_t p2 = fork();
    if (p2 == 0) {
      int devnull = open("/dev/null", O_RDWR);
      if (devnull >= 0) {
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        if (devnull > STDERR_FILENO) close(devnull);
      }
      int pfd[2];
      if (pipe2(pfd, O_CLOEXEC) == 0) {
        pid_t rp = fork();
        if (rp == 0) {
          close(pfd[1]);
          if (dup2(pfd[0], STDIN_FILENO) < 0) _exit(127);
          if (pfd[0] != STDIN_FILENO) close(pfd[0]);
          char *const rargv[] = {"xrdb", "-merge", NULL};
          execvp("xrdb", rargv);
          _exit(127);
        }
        close(pfd[0]);
        if (rp > 0) {
          size_t off = 0;
          while (off < (size_t)plen) {
            ssize_t w = write(pfd[1], payload + off, (size_t)plen - off);
            if (w < 0) {
              if (errno == EINTR) continue;
              break;
            }
            off += (size_t)w;
          }
          close(pfd[1]);
          while (waitpid(rp, NULL, 0) < 0 && errno == EINTR) {}
        } else {
          close(pfd[1]);
        }
      }
      _exit(0);
    }
    _exit(0);
  }
  if (p > 0) {
    while (waitpid(p, NULL, 0) < 0 && errno == EINTR) {}
  }
}

struct modernwm_output *get_primary_output(struct modernwm_server *server) {
  if (!server) return NULL;
  if (server->output_layout) {
    struct wlr_output *origin_out =
        wlr_output_layout_output_at(server->output_layout, 0.0, 0.0);
    if (origin_out && origin_out->enabled) {
      struct modernwm_output *out;
      wl_list_for_each(out, &server->outputs, link) {
        if (out->wlr_output == origin_out &&
            out->geometry.width > 0 && out->geometry.height > 0) {
          return out;
        }
      }
    }
  }
  struct modernwm_output *out;
  wl_list_for_each_reverse(out, &server->outputs, link) {
    if (out->wlr_output && out->wlr_output->enabled &&
        out->geometry.width > 0 && out->geometry.height > 0) {
      return out;
    }
  }
  return NULL;
}

bool get_primary_output_box(struct modernwm_server *server,
                                   struct wlr_box *box, float *scale_out) {
  struct modernwm_output *prim = get_primary_output(server);
  if (prim && prim->wlr_output && server->output_layout) {
    struct wlr_box layout_geo = {0};
    wlr_output_layout_get_box(server->output_layout, prim->wlr_output, &layout_geo);
    if (layout_geo.width > 0 && layout_geo.height > 0) {
      prim->geometry = layout_geo;
      if (box) *box = layout_geo;
      if (scale_out) {
        *scale_out = (prim->wlr_output->scale > 0.0f) ? prim->wlr_output->scale : 1.0f;
      }
      return true;
    }
  }
  if (box) {
    *box = (struct wlr_box){.x = 0, .y = 0, .width = 1600, .height = 960};
  }
  if (scale_out) *scale_out = 1.0f;
  return false;
}

const struct modernwm_output_config *find_output_config(
    const struct modernwm_server *server, const char *name) {
  if (!server || !name || !name[0]) return NULL;
  const struct modernwm_output_config *wildcard = NULL;
  for (int i = 0; i < server->output_config_count; i++) {
    const struct modernwm_output_config *cfg = &server->output_configs[i];
    if (strcmp(cfg->name, "*") == 0 || strcasecmp(cfg->name, "default") == 0) {
      wildcard = cfg;
    } else if (strcasecmp(cfg->name, name) == 0) {
      return cfg;
    }
  }
  return wildcard;
}

struct wlr_output_mode *find_matching_mode(struct wlr_output *wlr_output,
                                                  int width, int height,
                                                  int refresh_mhz) {
  if (!wlr_output || width <= 0 || height <= 0) return NULL;
  struct wlr_output_mode *best = NULL;
  struct wlr_output_mode *m;
  wl_list_for_each(m, &wlr_output->modes, link) {
    if (m->width != width || m->height != height) continue;
    if (refresh_mhz > 0) {
      if (abs(m->refresh - refresh_mhz) <= 1000) {
        return m;
      }
      if (!best || abs(m->refresh - refresh_mhz) < abs(best->refresh - refresh_mhz)) {
        best = m;
      }
    } else if (!best || m->refresh > best->refresh) {
      best = m;
    }
  }
  return best;
}


bool ci_contains(const char *hay, const char *needle) {
  if (!needle || !needle[0]) return true;
  if (!hay) return false;
  size_t nlen = strlen(needle);
  for (; *hay; hay++) {
    size_t i = 0;
    while (i < nlen && hay[i] &&
           tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i])) {
      i++;
    }
    if (i == nlen) return true;
  }
  return false;
}

long long get_monotonic_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000LL);
}

static void close_inherited_fds_from(int min_fd) {
#ifdef SYS_close_range
  if (syscall(SYS_close_range, (unsigned int)min_fd, ~0U, 0U) == 0) {
    return;
  }
#endif
  DIR *dir = opendir("/proc/self/fd");
  if (dir) {
    int dfd = dirfd(dir);
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
      if (!isdigit((unsigned char)ent->d_name[0])) continue;
      int fd = atoi(ent->d_name);
      if (fd >= min_fd && fd != dfd) {
        close(fd);
      }
    }
    closedir(dir);
    return;
  }
  long max_fd = sysconf(_SC_OPEN_MAX);
  if (max_fd < 0 || max_fd > 4096) max_fd = 4096;
  for (int fd = min_fd; fd < (int)max_fd; fd++) {
    close(fd);
  }
}

static void prepare_child_process(void) {
  close_inherited_fds_from(3);
  umask(0022);
  unsetenv("WAYLAND_SOCKET");
  sigset_t empty;
  sigemptyset(&empty);
  sigprocmask(SIG_SETMASK, &empty, NULL);
  signal(SIGPIPE, SIG_DFL);
  signal(SIGCHLD, SIG_DFL);
  signal(SIGINT, SIG_DFL);
  signal(SIGTERM, SIG_DFL);
  signal(SIGHUP, SIG_DFL);
  signal(SIGUSR1, SIG_DFL);
  signal(SIGUSR2, SIG_DFL);
}

void spawn_command(const char *cmd) {
  if (!cmd || cmd[0] == '\0') {
    return;
  }
  pid_t pid = fork();
  if (pid < 0) return;
  if (pid == 0) {
    setsid();
    pid_t pid2 = fork();
    if (pid2 == 0) {
      prepare_child_process();
      if (!mwm_cmd_needs_shell(cmd)) {
        char buf[1024];
        char *argv[64];
        int argc = mwm_tokenize_argv(cmd, buf, sizeof(buf), argv, 64);
        if (argc > 0) {
          execvp(argv[0], argv);
          _exit(127);
        }
      }
      execl("/bin/sh", "/bin/sh", "-c", cmd, (void *)NULL);
      _exit(127);
    }
    _exit(0);
  }
  waitpid_retry(pid, NULL, 0);
}

void mwm_notify_send(const char *summary, const char *body) {
  if (!summary || !summary[0]) return;
  char bin_path[512];
  if (!resolve_sibling_or_path_bin("mnotify", bin_path, sizeof(bin_path))) {
    return;
  }
  char *argv[] = {
      bin_path,
      "--send",
      (char *)summary,
      (char *)(body ? body : ""),
      "--app",
      "ModernWM",
      "--timeout",
      "3000",
      NULL,
  };
  spawn_exec_argv(bin_path, argv);
}

void mwm_notify_osd(const char *summary, const char *body, const char *sync_tag, int value_pct) {
  if (!summary || !summary[0]) return;
  char bin_path[512];
  if (!resolve_sibling_or_path_bin("mnotify", bin_path, sizeof(bin_path))) {
    return;
  }
  char val_buf[16];
  char *argv[16];
  int ac = 0;
  argv[ac++] = bin_path;
  argv[ac++] = "--send";
  argv[ac++] = (char *)summary;
  argv[ac++] = (char *)(body ? body : "");
  argv[ac++] = "--app";
  argv[ac++] = "ModernWM";
  argv[ac++] = "--timeout";
  argv[ac++] = "2000";
  if (sync_tag && sync_tag[0]) {
    argv[ac++] = "--sync";
    argv[ac++] = (char *)sync_tag;
  }
  if (value_pct >= 0) {
    if (value_pct > 100) value_pct = 100;
    snprintf(val_buf, sizeof(val_buf), "%d", value_pct);
    argv[ac++] = "--value";
    argv[ac++] = val_buf;
  }
  argv[ac] = NULL;
  spawn_exec_argv(bin_path, argv);
}

void spawn_in_active_workspace(struct modernwm_server *server, const char *cmd) {
  if (!cmd || !cmd[0]) return;
  if (!server || server->active_workspace_idx < 0 ||
      server->active_workspace_idx >= server->workspace_count) {
    spawn_command(cmd);
    return;
  }
  const struct modernwm_workspace *ws = &server->workspaces[server->active_workspace_idx];
  if (ws->sandbox.mode == MWM_SANDBOX_OFF) {
    spawn_command(cmd);
    return;
  }

  char msb_path[512];
  if (!resolve_sibling_or_path_bin("msandbox", msb_path, sizeof(msb_path))) {
    wlr_log(WLR_ERROR, "Sandboxed workspace %d active, but msandbox binary not found; refusing unsandboxed launch",
            server->active_workspace_idx + 1);
    mwm_notify_send("Sandbox Error", "msandbox binary not found; launch blocked.");
    return;
  }

  char ws_num[16];
  snprintf(ws_num, sizeof(ws_num), "%d", server->active_workspace_idx + 1);

  char *argv[96];
  int ac = 0;
  argv[ac++] = msb_path;
  argv[ac++] = "--workspace";
  argv[ac++] = ws_num;
  argv[ac++] = "--mode";
  argv[ac++] = (char *)mwm_sandbox_mode_str(ws->sandbox.mode);
  if (ws->sandbox.vault_dir[0]) {
    argv[ac++] = "--vault";
    argv[ac++] = (char *)ws->sandbox.vault_dir;
  }
  if (ws->sandbox_sock_path[0]) {
    argv[ac++] = "--wayland-sock";
    argv[ac++] = (char *)ws->sandbox_sock_path;
  }
  argv[ac++] = ws->sandbox.net_enabled ? "--net" : "--no-net";
  argv[ac++] = ws->sandbox.gpu_enabled ? "--gpu" : "--no-gpu";
  argv[ac++] = ws->sandbox.audio_enabled ? "--audio" : "--no-audio";
  argv[ac++] = "--";

  char tok_buf[1024];
  if (!mwm_cmd_needs_shell(cmd)) {
    char *cmd_argv[64];
    int cmd_ac = mwm_tokenize_argv(cmd, tok_buf, sizeof(tok_buf), cmd_argv, 64);
    if (cmd_ac > 0) {
      for (int i = 0; i < cmd_ac && ac < 95; i++) {
        argv[ac++] = cmd_argv[i];
      }
      argv[ac] = NULL;
      pid_t spid = spawn_exec_argv_tracked(msb_path, argv);
      if (spid > 0) {
        mwm_workspace_register_sandbox_pid(server, server->active_workspace_idx, spid);
      }
      return;
    }
  }
  argv[ac++] = "/bin/sh";
  argv[ac++] = "-c";
  argv[ac++] = (char *)cmd;
  argv[ac] = NULL;
  pid_t spid = spawn_exec_argv_tracked(msb_path, argv);
  if (spid > 0) {
    mwm_workspace_register_sandbox_pid(server, server->active_workspace_idx, spid);
  }
}

static void run_blocking_sh(const char *cmd) {
  if (!cmd || cmd[0] == '\0') return;
  pid_t pid = fork();
  if (pid < 0) return;
  if (pid == 0) {
    prepare_child_process();
    execl("/bin/sh", "/bin/sh", "-c", cmd, (void *)NULL);
    _exit(127);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
}

bool ensure_xdg_runtime_dir(void) {
  uid_t uid = getuid();
  const char *env_rt = getenv("XDG_RUNTIME_DIR");
  char candidate[256];

  if (env_rt && env_rt[0] == '/') {
    snprintf(candidate, sizeof(candidate), "%.255s", env_rt);
    struct stat st;
    if (stat(candidate, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == uid) {
      if ((st.st_mode & 0777) != 0700) {
        if (chmod(candidate, 0700) != 0) {
          wlr_log(WLR_ERROR, "XDG_RUNTIME_DIR '%s' has mode %04o (expected 0700)",
                  candidate, (unsigned)(st.st_mode & 0777));
        }
      }
      return true;
    }
    if (mkdir(candidate, 0700) == 0) {
      chmod(candidate, 0700);
      wlr_log(WLR_INFO, "Created missing XDG_RUNTIME_DIR=%s (0700)", candidate);
      return true;
    }
  }

  snprintf(candidate, sizeof(candidate), "/run/user/%lu", (unsigned long)uid);
  struct stat st;
  if (stat(candidate, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == uid) {
    if ((st.st_mode & 0777) != 0700) {
      chmod(candidate, 0700);
    }
    setenv("XDG_RUNTIME_DIR", candidate, 1);
    return true;
  }
  if (mkdir(candidate, 0700) == 0) {
    chmod(candidate, 0700);
    setenv("XDG_RUNTIME_DIR", candidate, 1);
    wlr_log(WLR_INFO, "Provisioned XDG_RUNTIME_DIR=%s (0700)", candidate);
    return true;
  }

  snprintf(candidate, sizeof(candidate), "/tmp/modernwm-runtime-%lu-XXXXXX",
           (unsigned long)uid);
  if (!mkdtemp(candidate)) {
    wlr_log(WLR_ERROR, "Failed to create fallback XDG_RUNTIME_DIR in /tmp: %s",
            strerror(errno));
    return false;
  }
  chmod(candidate, 0700);
  setenv("XDG_RUNTIME_DIR", candidate, 1);
  wlr_log(WLR_INFO, "Using fallback XDG_RUNTIME_DIR=%s (0700)", candidate);
  return true;
}

static void ensure_dbus_session_bus_env(void) {
  const char *dbus_addr = getenv("DBUS_SESSION_BUS_ADDRESS");
  if (dbus_addr && dbus_addr[0]) return;
  const char *xrd = getenv("XDG_RUNTIME_DIR");
  if (!xrd || !xrd[0]) return;
  char bus_path[512];
  snprintf(bus_path, sizeof(bus_path), "%.460s/bus", xrd);
  struct stat st;
  if (stat(bus_path, &st) == 0 && S_ISSOCK(st.st_mode)) {
    char addr[544];
    snprintf(addr, sizeof(addr), "unix:path=%s", bus_path);
    setenv("DBUS_SESSION_BUS_ADDRESS", addr, 1);
  }
}

void sync_session_environment(bool push_to_session) {
  if (!push_to_session) {
    /* Nested inside an active host compositor: do not overwrite host D-Bus/systemd vars */
    return;
  }
  /* Standard Wayland toolkit defaults (respect user overrides via overwrite=0) */
  setenv("MOZ_ENABLE_WAYLAND", "1", 0);
  setenv("QT_QPA_PLATFORM", "wayland;xcb", 0);
  setenv("QT_WAYLAND_DISABLE_WINDOWDECORATION", "1", 0);
  setenv("SDL_VIDEODRIVER", "wayland,x11", 0);
  setenv("ELECTRON_OZONE_PLATFORM_HINT", "auto", 0);
  setenv("GDK_BACKEND", "wayland,x11", 0);
  setenv("CLUTTER_BACKEND", "wayland", 0);
  if ((!getenv("XDG_MENU_PREFIX") || !getenv("XDG_MENU_PREFIX")[0]) &&
      access("/etc/xdg/menus/plasma-applications.menu", R_OK) == 0) {
    setenv("XDG_MENU_PREFIX", "plasma-", 1);
  }
  const char *xrd = getenv("XDG_RUNTIME_DIR");
  if ((!getenv("WAYKEY_CONTROL_SOCK") || !getenv("WAYKEY_CONTROL_SOCK")[0]) &&
      xrd && xrd[0]) {
    char wk_sock[512];
    snprintf(wk_sock, sizeof(wk_sock), "%.460s/waykey/control.sock", xrd);
    setenv("WAYKEY_CONTROL_SOCK", wk_sock, 1);
  }
  ensure_dbus_session_bus_env();
  /* Run synchronously (bounded by timeout) so D-Bus activation & systemd --user
   * receive WAYLAND_DISPLAY/DISPLAY/XDG_MENU_PREFIX BEFORE portals or daemons start. */
  run_blocking_sh(
      "TMO=''; command -v timeout >/dev/null 2>&1 && TMO='timeout 3'; "
      "if command -v dbus-update-activation-environment >/dev/null 2>&1; then "
      "$TMO dbus-update-activation-environment --systemd WAYLAND_DISPLAY DISPLAY "
      "DBUS_SESSION_BUS_ADDRESS XDG_RUNTIME_DIR XDG_DATA_DIRS XDG_MENU_PREFIX PATH "
      "XDG_CURRENT_DESKTOP XDG_SESSION_DESKTOP XDG_SESSION_TYPE "
      "XDG_SESSION_ID XDG_SEAT XDG_VTNR "
      "XCURSOR_THEME XCURSOR_SIZE MODERNWM_IPC_SOCK MODERNWM_IPC_TOKEN_FILE _JAVA_AWT_WM_NONREPARENTING "
      "SSH_AUTH_SOCK WAYKEY_CONTROL_SOCK GNOME_KEYRING_CONTROL "
      "GDK_BACKEND QT_QPA_PLATFORM QT_WAYLAND_DISABLE_WINDOWDECORATION "
      "SDL_VIDEODRIVER MOZ_ENABLE_WAYLAND ELECTRON_OZONE_PLATFORM_HINT "
      ">/dev/null 2>&1 || true; fi; "
      "if command -v systemctl >/dev/null 2>&1; then "
      "$TMO systemctl --user unset-environment XAUTHORITY >/dev/null 2>&1 || true; "
      "$TMO systemctl --user import-environment WAYLAND_DISPLAY DISPLAY "
      "DBUS_SESSION_BUS_ADDRESS XDG_RUNTIME_DIR XDG_DATA_DIRS XDG_MENU_PREFIX PATH "
      "XDG_CURRENT_DESKTOP XDG_SESSION_DESKTOP XDG_SESSION_TYPE "
      "XDG_SESSION_ID XDG_SEAT XDG_VTNR "
      "XCURSOR_THEME XCURSOR_SIZE MODERNWM_IPC_SOCK MODERNWM_IPC_TOKEN_FILE _JAVA_AWT_WM_NONREPARENTING "
      "SSH_AUTH_SOCK WAYKEY_CONTROL_SOCK GNOME_KEYRING_CONTROL "
      "GDK_BACKEND QT_QPA_PLATFORM QT_WAYLAND_DISABLE_WINDOWDECORATION "
      "SDL_VIDEODRIVER MOZ_ENABLE_WAYLAND ELECTRON_OZONE_PLATFORM_HINT "
      ">/dev/null 2>&1 || true; fi");
}

static bool portal_backend_installed(const char *name) {
  if (!name || !name[0]) return false;
  char path[256];
  snprintf(path, sizeof(path), "/usr/share/xdg-desktop-portal/portals/%s.portal", name);
  if (access(path, R_OK) == 0) return true;
  snprintf(path, sizeof(path), "/usr/local/share/xdg-desktop-portal/portals/%s.portal", name);
  return access(path, R_OK) == 0;
}

static bool portal_conf_has_broken_default_wlr(const char *conf_path) {
  FILE *fp = fopen(conf_path, "r");
  if (!fp) return false;
  bool broken = false;
  char line[256];
  while (fgets(line, sizeof(line), fp)) {
    char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (strncmp(p, "default", 7) != 0) continue;
    p += 7;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '=') continue;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    size_t len = strlen(p);
    while (len > 0 && (p[len - 1] == '\n' || p[len - 1] == '\r' ||
                       p[len - 1] == ' ' || p[len - 1] == '\t')) {
      p[--len] = '\0';
    }
    if (strcmp(p, "wlr") == 0) {
      broken = true;
      break;
    }
  }
  fclose(fp);
  return broken;
}

static void ensure_user_portal_conf(void) {
  const char *xdg_cfg = getenv("XDG_CONFIG_HOME");
  const char *home = getenv("HOME");
  char dir[512];
  if (xdg_cfg && xdg_cfg[0]) {
    snprintf(dir, sizeof(dir), "%.460s/xdg-desktop-portal", xdg_cfg);
  } else if (home && home[0]) {
    snprintf(dir, sizeof(dir), "%.460s/.config/xdg-desktop-portal", home);
  } else {
    return;
  }
  mkdir(dir, 0755);
  char conf[540];
  snprintf(conf, sizeof(conf), "%.500s/portals.conf", dir);

  bool exists = (access(conf, R_OK) == 0);
  bool needs_repair = exists && portal_conf_has_broken_default_wlr(conf);
  if (exists && !needs_repair) {
    return;
  }

  /* xdg-desktop-portal-wlr only provides ScreenCast & Screenshot; setting default=wlr
   * breaks OpenURI, FileChooser, Settings, Notification, and inter-app handoff. */
  static const char *const general_backends[] = {"kde", "gtk", "gnome", "lxqt", NULL};
  char defaults[128] = "";
  for (int i = 0; general_backends[i] != NULL; i++) {
    if (portal_backend_installed(general_backends[i])) {
      if (defaults[0]) strncat(defaults, ";", sizeof(defaults) - strlen(defaults) - 1);
      strncat(defaults, general_backends[i], sizeof(defaults) - strlen(defaults) - 1);
    }
  }
  if (!defaults[0]) {
    snprintf(defaults, sizeof(defaults), "kde;gtk;gnome");
  }
  bool has_wlr = portal_backend_installed("wlr");

  /* Atomic write: O_CREAT|O_EXCL|O_NOFOLLOW temp file + rename, no symlink
   * following, no partial/clobbered portals.conf. */
  char content[512];
  int cn = snprintf(content, sizeof(content), "[preferred]\ndefault=%s\n", defaults);
  if (cn < 0 || (size_t)cn >= sizeof(content)) return;
  size_t clen = (size_t)cn;
  if (has_wlr) {
    int wn = snprintf(content + clen, sizeof(content) - clen,
                      "org.freedesktop.impl.portal.ScreenCast=wlr\n"
                      "org.freedesktop.impl.portal.Screenshot=wlr\n");
    if (wn < 0 || (size_t)wn >= sizeof(content) - clen) return;
    clen += (size_t)wn;
  }
  if (modernwm_write_file_atomic(conf, content, clen)) {
    wlr_log(WLR_INFO, "%s XDG portal routing in %s (default=%s%s)",
            needs_repair ? "Repaired broken default=wlr" : "Provisioned",
            conf, defaults, has_wlr ? ", ScreenCast/Screenshot=wlr" : "");
  }
}

bool is_auth_or_dialog_app(const char *app_id, const char *title) {
  static const char *const k_auth_ids[] = {
      "polkit",
      "policykit",
      "lxqt-policykit",
      "hyprpolkitagent",
      "soteria",
      "pinentry",
      "gcr-prompter",
      "ssh-askpass",
      "ksshaskpass",
      "org.gnome.keyring",
      "xdg-desktop-portal",
      "org.freedesktop.impl.portal",
      "nm-connection-editor",
      "pavucontrol",
      "blueman",
      NULL,
  };
  if (app_id && app_id[0]) {
    for (int i = 0; k_auth_ids[i] != NULL; i++) {
      if (ci_contains(app_id, k_auth_ids[i])) return true;
    }
  }
  static const char *const k_auth_titles[] = {
      "authentication required",
      "authenticate",
      "unlock keyring",
      "unlock login keyring",
      "enter password to unlock",
      "pinentry",
      NULL,
  };
  if (title && title[0]) {
    for (int i = 0; k_auth_titles[i] != NULL; i++) {
      if (ci_contains(title, k_auth_titles[i])) return true;
    }
  }
  return false;
}

/* Logind session id (e.g. "9" from .../session-9.scope) for a pid, parsed
 * from its cgroup. Polkit authentication agents are registered per session,
 * so an agent process is only usable by the session it belongs to. */
static bool proc_session_id(pid_t pid, char *out, size_t out_sz) {
  if (!out || out_sz == 0) return false;
  char path[64];
  snprintf(path, sizeof(path), "/proc/%ld/cgroup", (long)pid);
  FILE *fp = fopen(path, "r");
  if (!fp) return false;
  bool found = false;
  char line[512];
  while (!found && fgets(line, sizeof(line), fp)) {
    const char *p = strstr(line, "session-");
    if (!p) continue;
    p += strlen("session-");
    char *end = NULL;
    long sid = strtol(p, &end, 10);
    if (end != p && sid > 0 && strncmp(end, ".scope", 6) == 0) {
      snprintf(out, out_sz, "%ld", sid);
      found = true;
    }
  }
  fclose(fp);
  return found;
}

enum {
  POLKIT_AGENT_NONE = 0,
  POLKIT_AGENT_SAME_SESSION,
  POLKIT_AGENT_OTHER_SESSION,
};

/* Scan /proc for an authentication agent of this uid. Returns whether one
 * runs in this compositor's session (reusable), only in another session
 * (not reusable: polkit rejects cross-session registration), or none.
 * other_waykeyd is set when the other-session agent is waykeyd, which
 * already provides the per-user Secret Service and control socket. */
static int polkit_agent_scan_for_uid(bool *other_waykeyd) {
  if (other_waykeyd) *other_waykeyd = false;
  uid_t my_uid = getuid();
  pid_t my_pid = getpid();
  char my_sid[32] = "";
  bool have_my_sid = proc_session_id(my_pid, my_sid, sizeof(my_sid));
  if (!have_my_sid) {
    const char *env_sid = getenv("XDG_SESSION_ID");
    if (env_sid && env_sid[0]) {
      snprintf(my_sid, sizeof(my_sid), "%s", env_sid);
      have_my_sid = true;
    }
  }
  int result = POLKIT_AGENT_NONE;
  DIR *dir = opendir("/proc");
  if (!dir) return result;
  struct dirent *ent;
  while ((ent = readdir(dir)) != NULL) {
    if (!isdigit((unsigned char)ent->d_name[0])) continue;
    char *endp = NULL;
    long pid_val = strtol(ent->d_name, &endp, 10);
    if (!endp || *endp != '\0' || pid_val <= 0 || (pid_t)pid_val == my_pid) continue;
    char path[96];
    snprintf(path, sizeof(path), "/proc/%ld", pid_val);
    struct stat st;
    if (stat(path, &st) != 0 || st.st_uid != my_uid) continue;
    snprintf(path, sizeof(path), "/proc/%ld/cmdline", pid_val);
    FILE *fp = fopen(path, "rb");
    if (!fp) continue;
    char cmdline[512];
    size_t n = fread(cmdline, 1, sizeof(cmdline) - 1, fp);
    fclose(fp);
    if (n == 0) continue;
    cmdline[n] = '\0';
    const char *base = strrchr(cmdline, '/');
    base = base ? (base + 1) : cmdline;
    bool is_waykeyd = strcmp(base, "waykeyd") == 0;
    if (!is_waykeyd && strcmp(base, "mpolkit") != 0 &&
        strcmp(base, "soteria") != 0 &&
        strcmp(base, "hyprpolkitagent") != 0 &&
        strcmp(base, "polkit-mate-authentication-agent-1") != 0) {
      continue;
    }
    char cand_sid[32] = "";
    bool same_session = true;
    if (have_my_sid && proc_session_id((pid_t)pid_val, cand_sid, sizeof(cand_sid))) {
      same_session = (strcmp(cand_sid, my_sid) == 0);
    }
    if (same_session) {
      result = POLKIT_AGENT_SAME_SESSION;
      break;
    }
    if (result == POLKIT_AGENT_NONE) result = POLKIT_AGENT_OTHER_SESSION;
    if (other_waykeyd && is_waykeyd) *other_waykeyd = true;
  }
  closedir(dir);
  return result;
}

void start_polkit_agent(struct modernwm_server *server) {
  if (!server) return;
  bool polkit_disabled =
      (strcasecmp(server->polkit_agent_cmd, "none") == 0 ||
       strcasecmp(server->polkit_agent_cmd, "off") == 0);
  bool secrets_disabled =
      (strcasecmp(server->secret_service_cmd, "none") == 0 ||
       strcasecmp(server->secret_service_cmd, "off") == 0);
  if (polkit_disabled && secrets_disabled) {
    return;
  }
  if (server->polkit_agent_pid > 0) {
    int status = 0;
    pid_t r = waitpid(server->polkit_agent_pid, &status, WNOHANG);
    if (r == 0) {
      return; /* Supervised agent is still running */
    }
    server->polkit_agent_pid = 0;
  }
  bool other_waykeyd = false;
  int agent_scan = polkit_agent_scan_for_uid(&other_waykeyd);
  if (agent_scan == POLKIT_AGENT_SAME_SESSION) {
    /* Sync live WAYLAND_DISPLAY / DBUS_SESSION_BUS_ADDRESS / XDG_SESSION_ID into
     * the agent that serves THIS session (e.g. started by PAM or an earlier
     * compositor instance) so Polkit authentication prompts can connect to
     * this compositor. */
    char wk_cli[512];
    if (resolve_sibling_or_path_bin("waykey", wk_cli, sizeof(wk_cli))) {
      pid_t sp = fork();
      if (sp == 0) {
        setsid();
        pid_t sp2 = fork();
        if (sp2 == 0) {
          prepare_child_process();
          int devnull = open("/dev/null", O_RDWR);
          if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
          }
          char *argv[] = {wk_cli, "sync-env", NULL};
          execv(wk_cli, argv);
          _exit(127);
        }
        _exit(0);
      } else if (sp > 0) {
        waitpid_retry(sp, NULL, 0);
      }
    }
    return;
  }

  /* An agent from another logind session cannot register for this one
   * (polkit: "Passed session and the session the caller is in differs"), so
   * start a per-session agent instead of reusing it. If that agent is
   * waykeyd it already owns the per-user Secret Service and control socket;
   * the new instance is Polkit-only so the two do not fight over them. */
  bool aux_agent = (agent_scan == POLKIT_AGENT_OTHER_SESSION);

  char resolved[512] = "";
  const char *chosen = NULL;

  /* Honor user-configured custom Polkit agent ([session] polkit_agent = "/path/to/agent") */
  if (!polkit_disabled && server->polkit_agent_cmd[0] &&
      strcasecmp(server->polkit_agent_cmd, "auto") != 0) {
    if (resolve_sibling_or_path_bin(server->polkit_agent_cmd, resolved, sizeof(resolved))) {
      chosen = resolved;
    } else {
      wlr_log(WLR_ERROR, "Configured [session] polkit_agent '%s' not executable",
              server->polkit_agent_cmd);
      server->polkit_next_retry_ms = get_monotonic_ms() + 30000LL;
      return;
    }
  } else {
    /* Auto-detect: prefer ModernWM unified waykeyd daemon first */
    if (resolve_sibling_or_path_bin("waykeyd", resolved, sizeof(resolved))) {
      chosen = resolved;
    } else if (!polkit_disabled) {
      if (resolve_sibling_or_path_bin("mpolkit", resolved, sizeof(resolved))) {
        chosen = resolved;
      } else if (access("/usr/libexec/soteria", X_OK) == 0) {
        chosen = "/usr/libexec/soteria";
      } else if (access("/usr/libexec/hyprpolkitagent", X_OK) == 0) {
        chosen = "/usr/libexec/hyprpolkitagent";
      } else if (access("/usr/libexec/polkit-mate-authentication-agent-1", X_OK) == 0) {
        chosen = "/usr/libexec/polkit-mate-authentication-agent-1";
      } else if (access("/usr/lib/mate-polkit/polkit-mate-authentication-agent-1", X_OK) == 0) {
        chosen = "/usr/lib/mate-polkit/polkit-mate-authentication-agent-1";
      }
    }
  }
  if (!chosen) {
    wlr_log(WLR_INFO,
            "No Polkit/Secret daemon found (install waykeyd or configure [session] polkit_agent)");
    server->polkit_next_retry_ms = get_monotonic_ms() + 30000LL;
    return;
  }

  const char *base = strrchr(chosen, '/');
  base = base ? (base + 1) : chosen;
  bool is_waykeyd = (strcmp(base, "waykeyd") == 0);

  pid_t pid = fork();
  if (pid < 0) {
    wlr_log(WLR_ERROR, "Failed to fork auth daemon '%s': %s", chosen, strerror(errno));
    server->polkit_next_retry_ms = get_monotonic_ms() + 5000LL;
    return;
  }
  if (pid == 0) {
    setsid();
    prepare_child_process();
    int devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
      dup2(devnull, STDIN_FILENO);
      if (devnull > STDERR_FILENO) close(devnull);
    }
    char *argv[8];
    int ac = 0;
    argv[ac++] = (char *)chosen;
    if (is_waykeyd) {
      if (polkit_disabled) argv[ac++] = "--no-polkit";
      if (secrets_disabled || (aux_agent && other_waykeyd)) argv[ac++] = "--no-secrets";
      if (aux_agent && other_waykeyd) argv[ac++] = "--no-ctrl";
    }
    argv[ac] = NULL;
    execv(chosen, argv);
    _exit(127);
  }
  server->polkit_agent_pid = pid;
  snprintf(server->polkit_agent_path, sizeof(server->polkit_agent_path), "%s", chosen);
  server->polkit_next_retry_ms = get_monotonic_ms() + 2000LL;
  wlr_log(WLR_INFO, "Started auth/keyring daemon: %s (pid=%d)", chosen, (int)pid);
}

void poll_polkit_agent(struct modernwm_server *server) {
  if (!server) return;
  /* Reap any exited tracked msandbox supervisors to avoid zombies */
  for (int wi = 0; wi < server->workspace_count; wi++) {
    struct modernwm_workspace *ws = &server->workspaces[wi];
    int kept = 0;
    for (int pi = 0; pi < ws->sandbox_pid_count; pi++) {
      pid_t p = ws->sandbox_pids[pi];
      if (p <= 0) continue;
      int st = 0;
      pid_t r = waitpid(p, &st, WNOHANG);
      if (r == 0) {
        ws->sandbox_pids[kept++] = p;
      }
    }
    ws->sandbox_pid_count = kept;
  }
  if (!server->session && !server->standalone_session) return;
  long long now_ms = get_monotonic_ms();
  if (server->polkit_agent_pid > 0) {
    int status = 0;
    pid_t r = waitpid(server->polkit_agent_pid, &status, WNOHANG);
    if (r == server->polkit_agent_pid || (r < 0 && errno == ECHILD)) {
      if (r == server->polkit_agent_pid) {
        if (WIFSIGNALED(status)) {
          wlr_log(WLR_ERROR, "Polkit agent '%s' (pid=%d) terminated by signal %d; scheduling restart",
                  server->polkit_agent_path, (int)server->polkit_agent_pid, WTERMSIG(status));
        } else {
          wlr_log(WLR_ERROR, "Polkit agent '%s' (pid=%d) exited with code %d; scheduling restart",
                  server->polkit_agent_path, (int)server->polkit_agent_pid, WEXITSTATUS(status));
        }
      }
      server->polkit_agent_pid = 0;
      server->polkit_restart_count++;
      long long delay = (server->polkit_restart_count <= 3) ? 2000LL : 10000LL;
      server->polkit_next_retry_ms = now_ms + delay;
    }
    return;
  }
  if (server->polkit_restart_count < 10 && now_ms >= server->polkit_next_retry_ms) {
    server->polkit_next_retry_ms = now_ms + 5000LL;
    start_polkit_agent(server);
  }
}

static void stop_polkit_agent(struct modernwm_server *server) {
  if (!server || server->polkit_agent_pid <= 0) return;
  pid_t agent = server->polkit_agent_pid;
  kill(agent, SIGTERM);
  /* Bounded wait for graceful exit, then SIGKILL + reap. */
  int reaped = 0;
  for (int i = 0; i < 20 && !reaped; i++) {
    int st = 0;
    pid_t r = waitpid(agent, &st, WNOHANG);
    if (r == agent || (r < 0 && errno == ECHILD)) { reaped = 1; break; }
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 10000000L };
    nanosleep(&ts, NULL);
  }
  if (!reaped) {
    kill(agent, SIGKILL);
    waitpid_retry(agent, NULL, 0);
  }
  server->polkit_agent_pid = 0;
}

void start_ecosystem_daemons(struct modernwm_server *server) {
  if (!server || (!server->session && !server->standalone_session)) return;
  ensure_user_portal_conf();
  start_polkit_agent(server);
  bool allow_secret_bridge =
      strcasecmp(server->secret_service_cmd, "none") != 0 &&
      strcasecmp(server->secret_service_cmd, "off") != 0;
  char waykeyd_check[512];
  bool have_waykeyd = resolve_sibling_or_path_bin("waykeyd", waykeyd_check, sizeof(waykeyd_check));
  char cmd[4096];
  snprintf(
      cmd, sizeof(cmd),
      "UID_NUM=\"$(id -u)\"; "
      "%s"
      "if command -v systemctl >/dev/null 2>&1; then "
      /* graphical-session.target refuses manual starts; modernwm-session.target
       * BindsTo it so the dependency start is allowed, which is what the
       * portal services Requisite on. Fall back for an already-active target. */
      "systemctl --user start --no-block modernwm-session.target >/dev/null 2>&1 || "
      "systemctl --user start --no-block graphical-session.target >/dev/null 2>&1 || true; "
      "for _punit in xdg-desktop-portal xdg-desktop-portal-wlr xdg-desktop-portal-kde "
      "xdg-desktop-portal-gtk xdg-desktop-portal-gnome; do "
      "systemctl --user try-restart --no-block \"$_punit\" >/dev/null 2>&1 || true; "
      "done; fi; "
      "if command -v mnotify >/dev/null 2>&1; then "
      "if pgrep -u \"$UID_NUM\" -x mnotify >/dev/null 2>&1; then "
      "pkill -u \"$UID_NUM\" -USR2 -x mnotify >/dev/null 2>&1 || true; "
      "else mnotify >/dev/null 2>&1 & fi; fi; "
      "if command -v mclip >/dev/null 2>&1 && ! pgrep -u \"$UID_NUM\" -x mclip >/dev/null 2>&1; then "
      "mclip --daemon >/dev/null 2>&1 & fi; "
      "if command -v kanshi >/dev/null 2>&1 && [ -f \"${XDG_CONFIG_HOME:-$HOME/.config}/kanshi/config\" ] && "
      "! pgrep -u \"$UID_NUM\" -x kanshi >/dev/null 2>&1; then kanshi >/dev/null 2>&1 & fi; "
      "if command -v udiskie >/dev/null 2>&1 && ! pgrep -u \"$UID_NUM\" -x udiskie >/dev/null 2>&1; then "
      "udiskie --smart-tray >/dev/null 2>&1 & fi; "
      "if command -v swayosd-server >/dev/null 2>&1 && ! pgrep -u \"$UID_NUM\" -x swayosd-server >/dev/null 2>&1; then "
      "swayosd-server >/dev/null 2>&1 & fi; "
      "%s",
      (allow_secret_bridge && !have_waykeyd)
          ? "if ! pgrep -u \"$UID_NUM\" -x waykeyd >/dev/null 2>&1 && "
            "command -v gnome-keyring-daemon >/dev/null 2>&1; then "
            "GKR_OUT=\"$(gnome-keyring-daemon --start --components=pkcs11,secrets 2>/dev/null || true)\"; "
            "if [ -n \"$GKR_OUT\" ]; then while IFS='=' read -r _gkr_k _gkr_v; do case \"$_gkr_k\" in GNOME_KEYRING_CONTROL) GNOME_KEYRING_CONTROL=\"$_gkr_v\";; SSH_AUTH_SOCK) SSH_AUTH_SOCK=\"$_gkr_v\";; SSH_AGENT_PID) SSH_AGENT_PID=\"$_gkr_v\";; esac; done <<GKR_EOF\n$GKR_OUT\nGKR_EOF\nexport GNOME_KEYRING_CONTROL SSH_AUTH_SOCK; "
            "dbus-update-activation-environment --systemd GNOME_KEYRING_CONTROL SSH_AUTH_SOCK >/dev/null 2>&1 || true; "
            "systemctl --user import-environment GNOME_KEYRING_CONTROL SSH_AUTH_SOCK >/dev/null 2>&1 || true; "
            "fi; fi; "
          : "",
      server->icc_profile_path[0]
          ? ""
          : "if command -v gammastep >/dev/null 2>&1 && "
            "[ -f \"${XDG_CONFIG_HOME:-$HOME/.config}/gammastep/config.ini\" ] && "
            "! pgrep -u \"$UID_NUM\" -x gammastep >/dev/null 2>&1; then "
            "gammastep >/dev/null 2>&1 & fi");
  spawn_command(cmd);
}

void cleanup_ecosystem_session(struct modernwm_server *server) {
  if (!server) return;
  stop_polkit_agent(server);
  mwm_workspace_cleanup_all_sandboxes(server);
  if (!server->standalone_session && !server->session) return;
  run_blocking_sh(
      "UID_NUM=\"$(id -u)\"; "
      "for proc in mnotify mclip mlock mmenu swayosd-server kanshi gammastep udiskie; do "
      "pkill -u \"$UID_NUM\" -x \"$proc\" >/dev/null 2>&1 || true; "
      "done; "
      "if command -v systemctl >/dev/null 2>&1; then "
      "systemctl --user stop --no-block modernwm-session.target graphical-session.target graphical-session-pre.target >/dev/null 2>&1 || true; "
      "systemctl --user unset-environment WAYLAND_DISPLAY DISPLAY MODERNWM_IPC_SOCK >/dev/null 2>&1 || true; "
      "fi");
}

static bool command_exists_in_path(const char *bin_name) {
  const char *path_env = getenv("PATH");
  if (!path_env) path_env = "/usr/local/bin:/usr/bin:/bin";
  char copy[1024];
  snprintf(copy, sizeof(copy), "%s", path_env);
  char *saveptr = NULL;
  for (char *dir = strtok_r(copy, ":", &saveptr); dir != NULL;
       dir = strtok_r(NULL, ":", &saveptr)) {
    char full[512];
    snprintf(full, sizeof(full), "%s/%s", dir, bin_name);
    if (access(full, X_OK) == 0) {
      return true;
    }
  }
  return false;
}

bool resolve_sibling_or_path_bin(const char *bin_name, char *out, size_t out_sz) {
  if (!bin_name || !bin_name[0] || !out || out_sz == 0) return false;
  out[0] = '\0';

  if (strchr(bin_name, '/') != NULL) {
    if (access(bin_name, X_OK) == 0) {
      snprintf(out, out_sz, "%s", bin_name);
      return true;
    }
    return false;
  }

  /* 1. Sibling directory of modernwm-compositor (handles ./build/mlock & custom PREFIX) */
  char self_exe[512];
  ssize_t slen = readlink("/proc/self/exe", self_exe, sizeof(self_exe) - 1);
  if (slen > 0) {
    self_exe[slen] = '\0';
    char *slash = strrchr(self_exe, '/');
    if (slash) {
      *slash = '\0';
      char cand[640];
      snprintf(cand, sizeof(cand), "%s/%s", self_exe, bin_name);
      if (access(cand, X_OK) == 0) {
        snprintf(out, out_sz, "%s", cand);
        return true;
      }
    }
  }

  /* 2. Search PATH */
  const char *path_env = getenv("PATH");
  if (path_env && path_env[0]) {
    char copy[1024];
    snprintf(copy, sizeof(copy), "%s", path_env);
    char *saveptr = NULL;
    for (char *dir = strtok_r(copy, ":", &saveptr); dir != NULL;
         dir = strtok_r(NULL, ":", &saveptr)) {
      if (!dir[0]) continue;
      char cand[640];
      snprintf(cand, sizeof(cand), "%s/%s", dir, bin_name);
      if (access(cand, X_OK) == 0) {
        snprintf(out, out_sz, "%s", cand);
        return true;
      }
    }
  }

  /* 3. Standard system and user install locations (handles minimal DM PATH) */
  static const char *const k_fallback_dirs[] = {"/usr/local/bin", "/usr/bin", "/bin", NULL};
  for (int i = 0; k_fallback_dirs[i] != NULL; i++) {
    char cand[512];
    snprintf(cand, sizeof(cand), "%s/%s", k_fallback_dirs[i], bin_name);
    if (access(cand, X_OK) == 0) {
      snprintf(out, out_sz, "%s", cand);
      return true;
    }
  }
  const char *home = getenv("HOME");
  if (home && home[0]) {
    char cand[640];
    snprintf(cand, sizeof(cand), "%s/.local/bin/%s", home, bin_name);
    if (access(cand, X_OK) == 0) {
      snprintf(out, out_sz, "%s", cand);
      return true;
    }
  }
  return false;
}

void spawn_exec_argv(const char *path, char *const argv[]) {
  if (!path || !path[0] || !argv || !argv[0]) return;
  pid_t pid = fork();
  if (pid < 0) return;
  if (pid == 0) {
    setsid();
    pid_t pid2 = fork();
    if (pid2 == 0) {
      prepare_child_process();
      execv(path, argv);
      _exit(127);
    }
    _exit(0);
  }
  waitpid_retry(pid, NULL, 0);
}

pid_t spawn_exec_argv_tracked(const char *path, char *const argv[]) {
  if (!path || !path[0] || !argv || !argv[0]) return -1;
  pid_t pid = fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    setsid();
    prepare_child_process();
    execv(path, argv);
    _exit(127);
  }
  return pid;
}

static const char *find_default_terminal(struct modernwm_server *server) {
  /* Config override ([default_apps] terminal) takes priority over PATH detection. */
  if (server && server->default_terminal[0] != '\0' &&
      command_exists_in_path(server->default_terminal)) {
    return server->default_terminal;
  }
  static const char *const candidates[] = {
      "foot", "alacritty", "kitty", "ptyxis", "kgx",
      "gnome-terminal", "konsole", "wezterm", "weston-terminal", NULL};
  for (int i = 0; candidates[i] != NULL; i++) {
    if (command_exists_in_path(candidates[i])) {
      return candidates[i];
    }
  }
  return "foot";
}

void spawn_default_terminal(struct modernwm_server *server) {
  const char *term = find_default_terminal(server);
  pid_t pid = fork();
  if (pid < 0) return;
  if (pid == 0) {
    setsid();
    pid_t pid2 = fork();
    if (pid2 == 0) {
      prepare_child_process();
      const char *home = getenv("HOME");
      if (home && home[0]) {
        if (chdir(home) != 0) { /* ignore */ }
      }
      execlp(term, term, (void *)NULL);
      _exit(127);
    }
    _exit(0);
  }
  waitpid_retry(pid, NULL, 0);
}

static void spawn_in_terminal(const char *inner_cmd, struct modernwm_server *server) {
  if (!inner_cmd || !inner_cmd[0]) return;
  const char *term = find_default_terminal(server);
  pid_t pid = fork();
  if (pid < 0) return;
  if (pid == 0) {
    setsid();
    pid_t pid2 = fork();
    if (pid2 == 0) {
      prepare_child_process();
      const char *home = getenv("HOME");
      if (home && home[0]) {
        if (chdir(home) != 0) { /* ignore */ }
      }
      execlp(term, term, terminal_cmd_flag(term), "/bin/sh", "-c", inner_cmd, (void *)NULL);
      _exit(127);
    }
    _exit(0);
  }
  waitpid_retry(pid, NULL, 0);
}

void spawn_default_terminal_ws(struct modernwm_server *server) {
  if (server && server->active_workspace_idx >= 0 &&
      server->active_workspace_idx < server->workspace_count &&
      server->workspaces[server->active_workspace_idx].sandbox.mode != MWM_SANDBOX_OFF) {
    spawn_in_active_workspace(server, find_default_terminal(server));
    return;
  }
  spawn_default_terminal(server);
}

void launch_config_tui(void) {
  if (command_exists_in_path("mwm-config-cli")) {
    spawn_command("mwm-config-cli");
  } else {
    spawn_command("modernwm --config");
  }
}

void launch_network_applet(bool prefer_tui) {
  (void)prefer_tui;
  if (command_exists_in_path("nmtui")) {
    spawn_in_terminal("nmtui", NULL);
  } else {
    spawn_in_terminal("nmcli device wifi list; echo ''; echo 'Press Enter...'; read -r _", NULL);
  }
}

void launch_bluetooth_applet(void) {
  if (command_exists_in_path("bluetui")) {
    spawn_in_terminal("bluetui", NULL);
  } else if (command_exists_in_path("bluetoothctl")) {
    spawn_in_terminal("bluetoothctl", NULL);
  }
}

void launch_audio_mixer(void) {
  if (command_exists_in_path("pulsemixer")) {
    spawn_in_terminal("pulsemixer", NULL);
  } else if (command_exists_in_path("alsamixer")) {
    spawn_in_terminal("alsamixer", NULL);
  } else if (command_exists_in_path("pwvucontrol")) {
    spawn_command("pwvucontrol");
  }
}

void launch_system_monitor(void) {
  if (command_exists_in_path("btop")) {
    spawn_in_terminal("btop", NULL);
  } else if (command_exists_in_path("htop")) {
    spawn_in_terminal("htop", NULL);
  } else {
    spawn_in_terminal("top", NULL);
  }
}

void launch_gpu_monitor(void) {
  if (command_exists_in_path("nvtop")) {
    spawn_in_terminal("nvtop", NULL);
  } else if (command_exists_in_path("amdgpu_top")) {
    spawn_in_terminal("amdgpu_top", NULL);
  } else if (command_exists_in_path("radeontop")) {
    spawn_in_terminal("radeontop", NULL);
  } else {
    launch_system_monitor();
  }
}

void launch_battery_monitor(void) {
  if (command_exists_in_path("powertop")) {
    spawn_in_terminal("powertop", NULL);
  } else if (command_exists_in_path("upower")) {
    spawn_in_terminal("upower -d | less", NULL);
  } else {
    launch_system_monitor();
  }
}

void launch_calendar_applet(struct modernwm_server *server) {
  if (server) {
    server->clock_popup_pinned = !server->clock_popup_pinned;
    server->tooltip_dirty = true;
    server->hud_last_render_sec = 0;
  }
}

static const char *find_default_browser(struct modernwm_server *server) {
  /* Config override ([default_apps] browser) takes priority over PATH detection. */
  if (server && server->default_browser[0] != '\0' &&
      command_exists_in_path(server->default_browser)) {
    return server->default_browser;
  }
  static const char *const candidates[] = {
      "firefox", "chromium", "chromium-browser", "google-chrome",
      "brave", "librewolf", NULL};
  for (int i = 0; candidates[i] != NULL; i++) {
    if (command_exists_in_path(candidates[i])) {
      return candidates[i];
    }
  }
  return "firefox";
}

void spawn_default_browser(struct modernwm_server *server) {
  const char *br = find_default_browser(server);
  pid_t pid = fork();
  if (pid < 0) return;
  if (pid == 0) {
    setsid();
    pid_t pid2 = fork();
    if (pid2 == 0) {
      prepare_child_process();
      execlp(br, br, (void *)NULL);
      _exit(127);
    }
    _exit(0);
  }
  waitpid_retry(pid, NULL, 0);
}

void spawn_default_browser_ws(struct modernwm_server *server) {
  if (server && server->active_workspace_idx >= 0 &&
      server->active_workspace_idx < server->workspace_count &&
      server->workspaces[server->active_workspace_idx].sandbox.mode != MWM_SANDBOX_OFF) {
    spawn_in_active_workspace(server, find_default_browser(server));
    return;
  }
  spawn_default_browser(server);
}

static bool is_tui_file_manager(const char *fm) {
  if (!fm) return false;
  return strcmp(fm, "yazi") == 0 || strcmp(fm, "lf") == 0 ||
         strcmp(fm, "ranger") == 0 || strcmp(fm, "nnn") == 0 ||
         strcmp(fm, "mc") == 0 || strcmp(fm, "vifm") == 0;
}

static const char *desktop_id_to_file_manager_bin(const char *desktop_id) {
  if (!desktop_id || !desktop_id[0]) return NULL;
  if (ci_contains(desktop_id, "dolphin")) return "dolphin";
  if (ci_contains(desktop_id, "nautilus")) return "nautilus";
  if (ci_contains(desktop_id, "thunar")) return "thunar";
  if (ci_contains(desktop_id, "nemo")) return "nemo";
  if (ci_contains(desktop_id, "pcmanfm-qt")) return "pcmanfm-qt";
  if (ci_contains(desktop_id, "pcmanfm")) return "pcmanfm";
  if (ci_contains(desktop_id, "caja")) return "caja";
  if (ci_contains(desktop_id, "cosmic") && ci_contains(desktop_id, "file")) return "cosmic-files";
  if (ci_contains(desktop_id, "spacefm")) return "spacefm";
  return NULL;
}

static const char *find_default_file_manager(struct modernwm_server *server) {
  /* Config override ([default_apps] file_manager) takes priority. */
  if (server && server->default_file_manager[0] != '\0' &&
      command_exists_in_path(server->default_file_manager)) {
    return server->default_file_manager;
  }
  /* Cache: avoid synchronous popen("xdg-mime...") on the main thread each
   * time the file-manager keybind fires. */
  static const char *cached_fm = NULL;
  static bool fm_resolved = false;
  if (fm_resolved) return cached_fm;
  fm_resolved = true;
  /* 1. Honor the system's configured XDG default directory handler (e.g. Dolphin on KDE/Fedora) */
  if (command_exists_in_path("xdg-mime")) {
    FILE *fp = popen("xdg-mime query default inode/directory 2>/dev/null", "r");
    if (fp) {
      char buf[160] = "";
      if (fgets(buf, sizeof(buf), fp)) {
        size_t len = strlen(buf);
        while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' || buf[len - 1] == ' ')) {
          buf[--len] = '\0';
        }
        const char *mapped = desktop_id_to_file_manager_bin(buf);
        if (mapped && command_exists_in_path(mapped)) {
          pclose(fp);
          cached_fm = mapped;
          return cached_fm;
        }
      }
      pclose(fp);
    }
  }
  /* 2. Prefer installed GUI file managers, then fall back to TUI file managers */
  static const char *const candidates[] = {
      "dolphin", "thunar", "nautilus", "nemo", "pcmanfm-qt", "pcmanfm",
      "caja", "cosmic-files", "spacefm",
      "yazi", "lf", "ranger", "nnn", "mc", "vifm", NULL};
  for (int i = 0; candidates[i] != NULL; i++) {
    if (command_exists_in_path(candidates[i])) {
      cached_fm = candidates[i];
      return cached_fm;
    }
  }
  cached_fm = NULL;
  return NULL;
}

void spawn_default_file_manager(struct modernwm_server *server) {
  const char *fm = find_default_file_manager(server);
  if (fm) {
    if (is_tui_file_manager(fm)) {
      spawn_in_terminal(fm, server);
      return;
    }
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
      setsid();
      pid_t pid2 = fork();
      if (pid2 == 0) {
        prepare_child_process();
        const char *home = getenv("HOME");
        if (home && home[0]) {
          if (chdir(home) != 0) { /* ignore */ }
        }
        execlp(fm, fm, (void *)NULL);
        _exit(127);
      }
      _exit(0);
    }
    waitpid_retry(pid, NULL, 0);
    return;
  }
  mwm_notify_send("File Manager",
                  "No file manager found (install yazi, ranger, or thunar); opened terminal in ~.");
  spawn_default_terminal(server);
}

void spawn_default_file_manager_ws(struct modernwm_server *server) {
  if (server && server->active_workspace_idx >= 0 &&
      server->active_workspace_idx < server->workspace_count &&
      server->workspaces[server->active_workspace_idx].sandbox.mode != MWM_SANDBOX_OFF) {
    const char *fm = find_default_file_manager(server);
    if (fm && !is_tui_file_manager(fm)) {
      spawn_in_active_workspace(server, fm);
      return;
    }
    const char *term = find_default_terminal(server);
    if (fm) {
      char cmd[256];
      snprintf(cmd, sizeof(cmd), "%s %s %s", term, terminal_cmd_flag(term), fm);
      spawn_in_active_workspace(server, cmd);
      return;
    }
    mwm_notify_send("File Manager",
                    "No file manager found (install yazi, ranger, or thunar); opened terminal in ~.");
    spawn_in_active_workspace(server, term);
    return;
  }
  spawn_default_file_manager(server);
}

bool schedule_all_outputs_frame(struct modernwm_server *server) {
  if (!server || !server->outputs.next) return false;
  bool scheduled = false;
  struct modernwm_output *out;
  wl_list_for_each(out, &server->outputs, link) {
    if (out->wlr_output && out->wlr_output->enabled) {
      wlr_output_schedule_frame(out->wlr_output);
      scheduled = true;
    }
  }
  return scheduled;
}

void wake_compositor_loop(struct modernwm_server *server) {
  server->hud_dirty = true;
  if (server->layout_tx_active) {
    return;
  }
  if (!schedule_all_outputs_frame(server) && server->anim_timer) {
    wl_event_source_timer_update(server->anim_timer, 1);
  }
}

void wake_overlay_loop(struct modernwm_server *server) {
  if (server->layout_tx_active) {
    return;
  }
  if (!schedule_all_outputs_frame(server) && server->anim_timer) {
    wl_event_source_timer_update(server->anim_timer, 1);
  }
}








void close_overlays(struct modernwm_server *server) {
  bool had_overlay = server->sys_menu_open || server->launcher_open;
  server->sys_menu_open = false;
  server->menu_dirty = false;
  server->sys_menu_hover = -1;
  server->launcher_open = false;
  server->launcher_dirty = false;
  server->launcher_hover = -1;
  if (server->menu_scene_buf) {
    wlr_scene_node_set_enabled(&server->menu_scene_buf->node, false);
  }
  if (server->launcher_scene_buf) {
    wlr_scene_node_set_enabled(&server->launcher_scene_buf->node, false);
  }
  if (had_overlay && server->focused_window) {
    focus_window(server, server->focused_window);
  }
  wake_compositor_loop(server);
}

void toggle_sys_menu(struct modernwm_server *server) {
  if (server->sys_menu_open) {
    close_overlays(server);
    return;
  }
  server->launcher_open = false;
  server->launcher_dirty = false;
  if (server->launcher_scene_buf) {
    wlr_scene_node_set_enabled(&server->launcher_scene_buf->node, false);
  }
  server->sys_menu_open = true;
  server->menu_dirty = true;
  server->sys_menu_selected = -1;
  struct wlr_box mbox = {0};
  get_primary_output_box(server, &mbox, NULL);
  server->sys_menu_hover =
      server->cursor
          ? modernwm_xp_menu_hover_at(server, mbox.width, mbox.height,
                                    server->cursor->x - mbox.x,
                                    server->cursor->y - mbox.y)
          : -1;
  wlr_seat_keyboard_notify_clear_focus(server->seat);
  wake_compositor_loop(server);
}

static void add_app_entry(struct modernwm_server *server, const char *name,
                          const char *exec_cmd, const char *generic,
                          const char *icon_name, bool terminal) {
  if (!name || !name[0] || !exec_cmd || !exec_cmd[0]) return;
  if (server->launcher_app_count >= MODERNWM_MAX_APPS) return;
  for (int i = 0; i < server->launcher_app_count; i++) {
    if (strcasecmp(server->launcher_apps[i].name, name) == 0 &&
        strcasecmp(server->launcher_apps[i].exec, exec_cmd) == 0) {
      return;
    }
  }
  struct modernwm_app_entry *e = &server->launcher_apps[server->launcher_app_count++];
  snprintf(e->name, sizeof(e->name), "%s", name);
  snprintf(e->exec, sizeof(e->exec), "%s", exec_cmd);
  snprintf(e->generic, sizeof(e->generic), "%s", generic ? generic : "");
  snprintf(e->icon_name, sizeof(e->icon_name), "%s", icon_name ? icon_name : "");
  e->has_icon = false;
  e->icon_tried = false;
  e->terminal = terminal;
}

static void sanitize_desktop_exec(const char *raw, char *out, size_t out_sz) {
  if (!out || out_sz == 0) return;
  char buf[512];
  snprintf(buf, sizeof(buf), "%s", raw ? raw : "");
  size_t len = strlen(buf);
  while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' ||
                     buf[len - 1] == ' ' || buf[len - 1] == '\t')) {
    buf[--len] = '\0';
  }
  /* Strip XDG field codes (%u, %U, %f, %F, %i, %c, %k, etc.) and Flatpak @@u / @@ tokens */
  size_t oi = 0;
  for (size_t i = 0; buf[i] && oi + 1 < out_sz; i++) {
    if ((buf[i] == '@' && buf[i + 1] == '@') &&
        (i == 0 || buf[i - 1] == ' ' || buf[i - 1] == '\t')) {
      if (buf[i + 2] == 'u' || buf[i + 2] == 'U') {
        if (buf[i + 3] == '\0' || buf[i + 3] == ' ' || buf[i + 3] == '\t') {
          i += 2;
          continue;
        }
      } else if (buf[i + 2] == '\0' || buf[i + 2] == ' ' || buf[i + 2] == '\t') {
        i += 1;
        continue;
      }
    }
    if (buf[i] == '%' && buf[i + 1] != '\0') {
      if (buf[i + 1] == '%') {
        out[oi++] = '%';
      }
      i++;
      continue;
    }
    if (buf[i] == ' ' && oi > 0 && out[oi - 1] == ' ') {
      continue;
    }
    out[oi++] = buf[i];
  }
  while (oi > 0 && (out[oi - 1] == ' ' || out[oi - 1] == '\t')) oi--;
  out[oi] = '\0';
}

static bool try_exec_available(const char *try_exec) {
  if (!try_exec || !try_exec[0]) return true;
  if (try_exec[0] == '/') return access(try_exec, X_OK) == 0;
  return command_exists_in_path(try_exec);
}

static void scan_desktop_dir(struct modernwm_server *server, const char *dir_path, int depth) {
  if (!dir_path || !dir_path[0] || depth > 2) return;
  DIR *dir = opendir(dir_path);
  if (!dir) return;
  struct dirent *ent;
  while ((ent = readdir(dir)) != NULL && server->launcher_app_count < MODERNWM_MAX_APPS) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;

    char full[768];
    int full_len = snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
    if (full_len < 0 || (size_t)full_len >= sizeof(full)) continue; /* truncated path */
    struct stat st;
    /* lstat: don't follow directory symlinks (avoid symlink cycles). */
    if (lstat(full, &st) == 0) {
      if (S_ISDIR(st.st_mode)) {
        scan_desktop_dir(server, full, depth + 1);
        continue;
      }
      if (S_ISLNK(st.st_mode)) {
        /* resolve target only for files, not recursion into dirs */
        struct stat tst;
        if (stat(full, &tst) == 0 && S_ISDIR(tst.st_mode)) continue;
      }
    }

    size_t nlen = strlen(ent->d_name);
    if (nlen < 9 || strcmp(ent->d_name + nlen - 8, ".desktop") != 0) continue;

    FILE *fp = fopen(full, "r");
    if (!fp) continue;

    bool in_main = false;
    bool hidden = false;
    bool nodisplay = false;
    bool is_app = false;
    bool terminal = false;
    char name[96] = "";
    char exec_cmd[512] = "";
    char try_exec[256] = "";
    char generic[64] = "";
    char icon_name[128] = "";
    char line[1024];

    while (fgets(line, sizeof(line), fp)) {
      char *p = line;
      while (*p == ' ' || *p == '\t') p++;
      if (*p == '#' || *p == '\n' || *p == '\r' || *p == '\0') continue;
      if (*p == '[') {
        in_main = (strncmp(p, "[Desktop Entry]", 15) == 0);
        continue;
      }
      if (!in_main) continue;

      char *eq = strchr(p, '=');
      if (!eq) continue;
      *eq = '\0';
      char *k = p;
      size_t klen = strlen(k);
      while (klen > 0 && (k[klen - 1] == ' ' || k[klen - 1] == '\t')) k[--klen] = '\0';

      char *val = eq + 1;
      while (*val == ' ' || *val == '\t') val++;
      size_t vlen = strlen(val);
      while (vlen > 0 && (val[vlen - 1] == '\n' || val[vlen - 1] == '\r' ||
                          val[vlen - 1] == ' ' || val[vlen - 1] == '\t')) {
        val[--vlen] = '\0';
      }

      if (strcmp(k, "Type") == 0) {
        is_app = (strcmp(val, "Application") == 0);
      } else if (strcmp(k, "NoDisplay") == 0) {
        nodisplay = (strcasecmp(val, "true") == 0);
      } else if (strcmp(k, "Hidden") == 0) {
        hidden = (strcasecmp(val, "true") == 0);
      } else if (strcmp(k, "Terminal") == 0) {
        terminal = (strcasecmp(val, "true") == 0);
      } else if (strcmp(k, "Name") == 0 && !name[0]) {
        snprintf(name, sizeof(name), "%s", val);
      } else if (strcmp(k, "GenericName") == 0 && !generic[0]) {
        snprintf(generic, sizeof(generic), "%s", val);
      } else if (strcmp(k, "Icon") == 0 && !icon_name[0]) {
        snprintf(icon_name, sizeof(icon_name), "%s", val);
      } else if (strcmp(k, "TryExec") == 0 && !try_exec[0]) {
        snprintf(try_exec, sizeof(try_exec), "%s", val);
      } else if (strcmp(k, "Exec") == 0 && !exec_cmd[0]) {
        sanitize_desktop_exec(val, exec_cmd, sizeof(exec_cmd));
      }
    }
    fclose(fp);

    if (is_app && !hidden && !nodisplay && name[0] && exec_cmd[0] &&
        try_exec_available(try_exec)) {
      add_app_entry(server, name, exec_cmd, generic, icon_name, terminal);
    }
  }
  closedir(dir);
}

static int cmp_app_entry_az(const void *a, const void *b) {
  const struct modernwm_app_entry *ea = (const struct modernwm_app_entry *)a;
  const struct modernwm_app_entry *eb = (const struct modernwm_app_entry *)b;
  return strcasecmp(ea->name, eb->name);
}

static void scan_desktop_applications(struct modernwm_server *server) {
  server->launcher_app_count = 0;
  /* Built-in guaranteed out-of-the-box applications */
  add_app_entry(server, "Terminal (Default)", "__MODERNWM_TERMINAL__", "Shell", "utilities-terminal", true);
  add_app_entry(server, "ModernWM Configuration", "__MODERNWM_TUI__", "Settings", "preferences-desktop", false);
  add_app_entry(server, "ModernWM Launcher", "modernwm-launcher", "CLI Launcher", "system-run", true);

  const char *home = getenv("HOME");
  const char *xdg_data_home = getenv("XDG_DATA_HOME");
  if (xdg_data_home && xdg_data_home[0]) {
    char p[560];
    snprintf(p, sizeof(p), "%s/applications", xdg_data_home);
    scan_desktop_dir(server, p, 0);
    snprintf(p, sizeof(p), "%s/flatpak/exports/share/applications", xdg_data_home);
    scan_desktop_dir(server, p, 0);
  }
  if (home && home[0]) {
    char p[560];
    snprintf(p, sizeof(p), "%s/.local/share/applications", home);
    scan_desktop_dir(server, p, 0);
    snprintf(p, sizeof(p), "%s/.local/share/flatpak/exports/share/applications", home);
    scan_desktop_dir(server, p, 0);
  }

  scan_desktop_dir(server, "/var/lib/flatpak/exports/share/applications", 0);

  const char *xdg_data_dirs = getenv("XDG_DATA_DIRS");
  if (xdg_data_dirs && xdg_data_dirs[0]) {
    char copy[1024];
    snprintf(copy, sizeof(copy), "%s", xdg_data_dirs);
    char *savep = NULL;
    for (char *tok = strtok_r(copy, ":", &savep); tok != NULL;
         tok = strtok_r(NULL, ":", &savep)) {
      if (!tok[0]) continue;
      char p[560];
      snprintf(p, sizeof(p), "%s/applications", tok);
      scan_desktop_dir(server, p, 0);
    }
  }

  scan_desktop_dir(server, "/var/lib/snapd/desktop/applications", 0);
  scan_desktop_dir(server, "/usr/local/share/applications", 0);
  scan_desktop_dir(server, "/usr/share/applications", 0);

  if (server->launcher_app_count > 4) {
    qsort(&server->launcher_apps[3],
          (size_t)(server->launcher_app_count - 3),
          sizeof(server->launcher_apps[0]),
          cmp_app_entry_az);
  }
}

int filter_launcher_apps(const struct modernwm_server *server,
                                int *out_indices, int max_out) {
  int count = 0;
  for (int i = 0; i < server->launcher_app_count && count < max_out; i++) {
    if (server->launcher_query[0] == '\0' ||
        ci_contains(server->launcher_apps[i].name, server->launcher_query) ||
        ci_contains(server->launcher_apps[i].generic, server->launcher_query)) {
      out_indices[count++] = i;
    }
  }
  return count;
}

void open_launcher(struct modernwm_server *server) {
  server->sys_menu_open = false;
  server->menu_dirty = false;
  if (server->menu_scene_buf) {
    wlr_scene_node_set_enabled(&server->menu_scene_buf->node, false);
  }
  scan_desktop_applications(server);
  server->launcher_open = true;
  server->launcher_dirty = true;
  server->launcher_query[0] = '\0';
  server->launcher_selected = 0;
  server->launcher_scroll = 0;
  server->launcher_hover = -1;
  wlr_seat_keyboard_notify_clear_focus(server->seat);
  wake_compositor_loop(server);
}

void toggle_launcher(struct modernwm_server *server) {
  if (server->launcher_open) {
    close_overlays(server);
  } else {
    open_launcher(server);
  }
}

void launch_app_entry(struct modernwm_server *server,
                             const struct modernwm_app_entry *app) {
  if (!app) return;
  close_overlays(server);

  if (strcmp(app->exec, "__MODERNWM_TERMINAL__") == 0) {
    spawn_default_terminal_ws(server);
  } else if (strcmp(app->exec, "__MODERNWM_TUI__") == 0) {
    launch_config_tui();
  } else if (app->terminal) {
    if (server && server->active_workspace_idx >= 0 &&
        server->active_workspace_idx < server->workspace_count &&
        server->workspaces[server->active_workspace_idx].sandbox.mode != MWM_SANDBOX_OFF) {
      char cmd[768];
      const char *lt = find_default_terminal(server);
      snprintf(cmd, sizeof(cmd), "%s %s %s", lt, terminal_cmd_flag(lt), app->exec);
      spawn_in_active_workspace(server, cmd);
    } else {
      spawn_in_terminal(app->exec, server);
    }
  } else {
    spawn_in_active_workspace(server, app->exec);
  }
}

/* System Menu / Alt+M handler: opens built-in Start Menu, launcher, terminal, or custom cmd */
void open_system_menu_action(struct modernwm_server *server) {
  if (server->system_menu_cmd[0] != '\0') {
    if (strcasecmp(server->system_menu_cmd, "terminal") == 0) {
      spawn_default_terminal_ws(server);
      return;
    }
    if (strcasecmp(server->system_menu_cmd, "launcher") == 0 ||
        strcasecmp(server->system_menu_cmd, "builtin") == 0) {
      toggle_launcher(server);
      return;
    }
    if (strcasecmp(server->system_menu_cmd, "xp-tray") != 0 &&
        strcasecmp(server->system_menu_cmd, "tray") != 0) {
      spawn_command(server->system_menu_cmd);
      return;
    }
  }
  toggle_sys_menu(server);
}

