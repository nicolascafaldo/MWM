#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

/*
 * mlock — Native Wayland ext-session-lock-v1 + Linux PAM screen locker for ModernWM.
 * Pure C23 with Cairo + PangoCairo + xkbcommon + libpam + modernwm-img.
 * Reads ~/.config/modernwm/modernwm.config for active palette, wallpaper, and rounding.
 * Runs PAM authentication inside an isolated forked child over pipes so the Wayland
 * event loop never blocks and password material is wiped immediately after verification.
 */

#include "modernwm-common.h"
#include "modernwm-img.h"
#include "waykey_common.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pwd.h>
#include <security/pam_appl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cairo/cairo.h>
#include <pango/pangocairo.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "ext-session-lock-v1-client-protocol.h"

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MLOCK_MAX_OUTPUTS 16
#define MLOCK_PW_CAP 1025

typedef struct {
  double r, g, b;
} MlockRgb;

typedef struct {
  MlockRgb void_bg;
  MlockRgb surface_bg;
  MlockRgb panel_bg;
  MlockRgb border_col;
  MlockRgb accent;
  MlockRgb sec;
  MlockRgb text;
  MlockRgb muted;
  int rounding;
  int border_size;
  char wallpaper_path[512];
  char lock_wallpaper_path[512];
  int blur_radius;
  double dim_opacity;
  bool show_clock;
  bool clock_24h;
  bool show_date;
  bool show_user;
  bool keyring_lock_with_mlock;
} MlockConfig;

typedef enum {
  AUTH_IDLE = 0,
  AUTH_TYPING,
  AUTH_VERIFYING,
  AUTH_FAILED,
  AUTH_EMPTY_HINT,
} AuthState;

typedef struct MlockApp MlockApp;

typedef struct {
  bool active;
  MlockApp *app;
  uint32_t wl_name;
  struct wl_output *wl_output;
  struct wl_surface *surface;
  struct ext_session_lock_surface_v1 *lock_surface;
  int width;
  int height;
  bool configured;
  bool dirty;
  cairo_surface_t *bg_cache;
  int bg_cache_w;
  int bg_cache_h;
} MlockOutput;

struct MlockApp {
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  struct wl_shm *shm;
  struct wl_seat *seat;
  struct wl_keyboard *keyboard;
  struct ext_session_lock_manager_v1 *lock_mgr;
  struct ext_session_lock_v1 *lock;

  struct xkb_context *xkb_ctx;
  struct xkb_keymap *xkb_keymap;
  struct xkb_state *xkb_state;

  MlockOutput outputs[MLOCK_MAX_OUTPUTS];
  int output_count;
  int focused_idx;

  MlockConfig cfg;
  uint32_t *wp_pixels;
  int wp_w;
  int wp_h;

  char username[128];
  char pw_buf[MLOCK_PW_CAP];
  size_t pw_len;
  size_t pw_glyphs;

  AuthState auth_state;
  long long state_since_ms;
  bool caps_lock;
  bool locked_acked;
  bool unlocked;
  bool finished_abort;

  pid_t pam_pid;
  int pam_res_fd;
  pid_t waykey_pid; /* async keyring-lock worker; reaped, never blocks startup */
  unsigned failed_attempts;      /* consecutive PAM failures (backoff state) */
  long long backoff_until_ms;    /* no new verify attempt before this time */
};

static void secure_zero(void *ptr, size_t len) {
  if (!ptr || len == 0) return;
  volatile unsigned char *p = (volatile unsigned char *)ptr;
  while (len--) {
    *p++ = 0;
  }
  __asm__ __volatile__("" : : "r"(ptr) : "memory");
}

static long long now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000LL);
}

static char *trim_inplace(char *s) {
  if (!s) return s;
  size_t n = strlen(s);
  while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' ||
                   s[n - 1] == ' ' || s[n - 1] == '\t')) {
    s[--n] = '\0';
  }
  size_t st = 0;
  while (s[st] == ' ' || s[st] == '\t') st++;
  if (st > 0) memmove(s, s + st, n - st + 1);
  return s;
}

static bool parse_hex_rgb(const char *raw, MlockRgb *out) {
  if (!raw || !out) return false;
  const char *p = raw;
  if (*p == '#') p++;
  if (strlen(p) != 6) return false; /* require exactly 6 hex digits, no trailing garbage */
  for (int i = 0; i < 6; i++) {
    if (!isxdigit((unsigned char)p[i])) return false;
  }
  unsigned int r = 0, g = 0, b = 0;
  if (sscanf(p, "%02x%02x%02x", &r, &g, &b) != 3) return false;
  out->r = (double)r / 255.0;
  out->g = (double)g / 255.0;
  out->b = (double)b / 255.0;
  return true;
}

/* case-insensitive substring search (NULL-safe) */
static bool ci_str_contains(const char *hay, const char *needle) {
  if (!hay || !needle || !*needle || !*hay) return false;
  size_t nl = strlen(needle);
  size_t hl = strlen(hay);
  for (size_t i = 0; i + nl <= hl; i++) {
    if (strncasecmp(hay + i, needle, nl) == 0) return true;
  }
  return false;
}

static void apply_palette_preset(MlockConfig *c, const char *name) {
  /* Accept canonical ids and keyword aliases (see compositor apply_palette_preset) */
  if (name) {
    if (ci_str_contains(name, "amber") || ci_str_contains(name, "phosphor")) name = "phosphor-amber";
    else if (ci_str_contains(name, "emerald") || ci_str_contains(name, "jade") || ci_str_contains(name, "pc98")) name = "pc98-emerald";
    else if (ci_str_contains(name, "crimson") || ci_str_contains(name, "solaris")) name = "solaris-crimson";
    else if (ci_str_contains(name, "nordic") || ci_str_contains(name, "mono")) name = "nordic-mono";
    else name = "astral-cyan";
  }
  if (strcasecmp(name, "phosphor-amber") == 0) {
    parse_hex_rgb("#1f1d1b", &c->void_bg);
    parse_hex_rgb("#282522", &c->surface_bg);
    parse_hex_rgb("#312d29", &c->panel_bg);
    parse_hex_rgb("#4b443d", &c->border_col);
    parse_hex_rgb("#e59a24", &c->accent);
    parse_hex_rgb("#38bdf8", &c->sec);
    parse_hex_rgb("#f5efe6", &c->text);
    parse_hex_rgb("#afa18d", &c->muted);
  } else if (strcasecmp(name, "pc98-emerald") == 0) {
    parse_hex_rgb("#1a211e", &c->void_bg);
    parse_hex_rgb("#222b27", &c->surface_bg);
    parse_hex_rgb("#2b3631", &c->panel_bg);
    parse_hex_rgb("#3e5249", &c->border_col);
    parse_hex_rgb("#34d399", &c->accent);
    parse_hex_rgb("#fbbf24", &c->sec);
    parse_hex_rgb("#e8f4ed", &c->text);
    parse_hex_rgb("#8bb29e", &c->muted);
  } else if (strcasecmp(name, "solaris-crimson") == 0) {
    parse_hex_rgb("#211b24", &c->void_bg);
    parse_hex_rgb("#2a232e", &c->surface_bg);
    parse_hex_rgb("#332b38", &c->panel_bg);
    parse_hex_rgb("#4f4059", &c->border_col);
    parse_hex_rgb("#fb7185", &c->accent);
    parse_hex_rgb("#fbbf24", &c->sec);
    parse_hex_rgb("#f8edf1", &c->text);
    parse_hex_rgb("#b291a6", &c->muted);
  } else if (strcasecmp(name, "nordic-mono") == 0) {
    parse_hex_rgb("#1e222a", &c->void_bg);
    parse_hex_rgb("#262b35", &c->surface_bg);
    parse_hex_rgb("#2f3542", &c->panel_bg);
    parse_hex_rgb("#464f63", &c->border_col);
    parse_hex_rgb("#60a5fa", &c->accent);
    parse_hex_rgb("#cbd5e1", &c->sec);
    parse_hex_rgb("#f1f5f9", &c->text);
    parse_hex_rgb("#94a3b8", &c->muted);
  } else {
    parse_hex_rgb("#1c2027", &c->void_bg);
    parse_hex_rgb("#242933", &c->surface_bg);
    parse_hex_rgb("#2c323e", &c->panel_bg);
    parse_hex_rgb("#414a5c", &c->border_col);
    parse_hex_rgb("#22d3ee", &c->accent);
    parse_hex_rgb("#a78bfa", &c->sec);
    parse_hex_rgb("#e8edf5", &c->text);
    parse_hex_rgb("#96a3b8", &c->muted);
  }
}

static void load_config(MlockConfig *c) {
  memset(c, 0, sizeof(*c));
  apply_palette_preset(c, "astral-cyan");
  c->rounding = 14;
  c->border_size = 2;
  c->blur_radius = 6;
  c->dim_opacity = 0.58;
  c->show_clock = true;
  c->clock_24h = true;
  c->show_date = true;
  c->show_user = true;
  c->keyring_lock_with_mlock = true;

  char path[512] = "";
  modernwm_get_config_path(path, sizeof(path));
  FILE *fp = path[0] ? fopen(path, "r") : NULL;
  if (!fp) return;

  char sec[64] = "";
  char line[512];
  bool has_preset = false;
  char preset[64] = "";
  bool has_void = false, has_surf = false, has_panel = false, has_border = false;
  bool has_acc = false, has_sec = false, has_text = false, has_muted = false;
  MlockRgb ov_void = {0}, ov_surf = {0}, ov_panel = {0}, ov_border = {0};
  MlockRgb ov_acc = {0}, ov_sec = {0}, ov_text = {0}, ov_muted = {0};

  while (fgets(line, sizeof(line), fp)) {
    char *s = trim_inplace(line);
    if (!s[0] || s[0] == '#') continue;
    if (s[0] == '[') {
      char *e = strchr(s, ']');
      if (e) *e = '\0';
      modernwm_safe_copy(sec, sizeof(sec), s + 1);
      continue;
    }
    char *eq = strchr(s, '=');
    if (!eq) continue;
    *eq = '\0';
    char *k = trim_inplace(s);
    char *v = trim_inplace(eq + 1);
    size_t vlen = strlen(v);
    if (vlen >= 2 && v[0] == '"' && v[vlen - 1] == '"') {
      v[vlen - 1] = '\0';
      v++;
    }
    if (strcmp(sec, "wallpaper") == 0 && strcmp(k, "path") == 0) {
      modernwm_expand_user_path(v, c->wallpaper_path, sizeof(c->wallpaper_path));
    } else if (strcmp(sec, "decoration") == 0) {
      if (strcmp(k, "rounding") == 0) {
        int r = atoi(v);
        if (r >= 0 && r <= 24) c->rounding = r;
      } else if (strcmp(k, "border_size") == 0) {
        int b = atoi(v);
        if (b >= 1 && b <= 6) c->border_size = b;
      }
    } else if (strcmp(sec, "palette") == 0) {
      if (strcmp(k, "preset") == 0 || strcmp(k, "id") == 0 || strcmp(k, "theme") == 0) {
        has_preset = true;
        modernwm_safe_copy(preset, sizeof(preset), v);
      } else if (strcmp(k, "void_bg") == 0 && parse_hex_rgb(v, &ov_void)) has_void = true;
      else if (strcmp(k, "surface_bg") == 0 && parse_hex_rgb(v, &ov_surf)) has_surf = true;
      else if (strcmp(k, "panel_bg") == 0 && parse_hex_rgb(v, &ov_panel)) has_panel = true;
      else if (strcmp(k, "border_color") == 0 && parse_hex_rgb(v, &ov_border)) has_border = true;
      else if (strcmp(k, "accent_color") == 0 && parse_hex_rgb(v, &ov_acc)) has_acc = true;
      else if (strcmp(k, "secondary_color") == 0 && parse_hex_rgb(v, &ov_sec)) has_sec = true;
      else if (strcmp(k, "text_color") == 0 && parse_hex_rgb(v, &ov_text)) has_text = true;
      else if (strcmp(k, "muted_color") == 0 && parse_hex_rgb(v, &ov_muted)) has_muted = true;
    } else if (strcmp(sec, "lock") == 0 || strcmp(sec, "lock_screen") == 0 || strcmp(sec, "mlock") == 0) {
      if (strcmp(k, "wallpaper") == 0 || strcmp(k, "wallpaper_path") == 0 || strcmp(k, "path") == 0) {
        if (v[0]) modernwm_expand_user_path(v, c->lock_wallpaper_path, sizeof(c->lock_wallpaper_path));
        else c->lock_wallpaper_path[0] = '\0';
      } else if (strcmp(k, "blur_radius") == 0 || strcmp(k, "blur") == 0) {
        int br = atoi(v);
        if (br < 0) br = 0;
        if (br > 20) br = 20;
        c->blur_radius = br;
      } else if (strcmp(k, "dim_opacity") == 0 || strcmp(k, "dim") == 0) {
        double d = strtod(v, NULL);
        if (d < 0.0) d = 0.0;
        if (d > 0.90) d = 0.90;
        c->dim_opacity = d;
      } else if (strcmp(k, "show_clock") == 0) {
        c->show_clock = (strcasecmp(v, "true") == 0 || strcmp(v, "1") == 0);
      } else if (strcmp(k, "clock_24h") == 0) {
        c->clock_24h = (strcasecmp(v, "true") == 0 || strcmp(v, "1") == 0);
      } else if (strcmp(k, "show_date") == 0) {
        c->show_date = (strcasecmp(v, "true") == 0 || strcmp(v, "1") == 0);
      } else if (strcmp(k, "show_user") == 0) {
        c->show_user = (strcasecmp(v, "true") == 0 || strcmp(v, "1") == 0);
      }
    } else if (strcmp(sec, "session") == 0) {
      if (strcmp(k, "keyring_lock_with_mlock") == 0) {
        c->keyring_lock_with_mlock = (strcasecmp(v, "true") == 0 || strcmp(v, "1") == 0);
      }
    }
  }
  fclose(fp);

  if (has_preset && strcasecmp(preset, "custom") != 0) {
    apply_palette_preset(c, preset);
  }
  /* explicit per-color overrides always win over the chosen preset */
  if (has_void) c->void_bg = ov_void;
  if (has_surf) c->surface_bg = ov_surf;
  if (has_panel) c->panel_bg = ov_panel;
  if (has_border) c->border_col = ov_border;
  if (has_acc) c->accent = ov_acc;
  if (has_sec) c->sec = ov_sec;
  if (has_text) c->text = ov_text;
  if (has_muted) c->muted = ov_muted;
}

/* ---------- Isolated PAM Worker Process ---------- */

struct pam_pw_ctx {
  const char *password;
};

static int mlock_pam_conv(int num_msg, const struct pam_message **msg,
                          struct pam_response **resp, void *appdata_ptr) {
  if (num_msg <= 0 || num_msg > 64 || !msg || !resp || !appdata_ptr) {
    return PAM_CONV_ERR;
  }
  const struct pam_pw_ctx *ctx = (const struct pam_pw_ctx *)appdata_ptr;
  struct pam_response *r = calloc((size_t)num_msg, sizeof(*r));
  if (!r) return PAM_BUF_ERR;

  for (int i = 0; i < num_msg; i++) {
    switch (msg[i]->msg_style) {
      case PAM_PROMPT_ECHO_ON:
        /* Never answer an echo-on prompt with the password: the prompt is
         * meant to be visible (e.g. a username/question), and handing it
         * the secret would spray it into whatever module asked. Answer
         * empty; the authenticate stack then fails closed. */
        r[i].resp = strdup("");
        if (!r[i].resp) {
          for (int j = 0; j < i; j++) {
            if (r[j].resp) {
              secure_zero(r[j].resp, strlen(r[j].resp));
              free(r[j].resp);
            }
          }
          free(r);
          return PAM_BUF_ERR;
        }
        r[i].resp_retcode = 0;
        break;
      case PAM_PROMPT_ECHO_OFF:
        r[i].resp = strdup(ctx->password ? ctx->password : "");
        if (!r[i].resp) {
          for (int j = 0; j < i; j++) {
            if (r[j].resp) {
              secure_zero(r[j].resp, strlen(r[j].resp));
              free(r[j].resp);
            }
          }
          free(r);
          return PAM_BUF_ERR;
        }
        r[i].resp_retcode = 0;
        break;
      case PAM_ERROR_MSG:
      case PAM_TEXT_INFO:
        r[i].resp = NULL;
        r[i].resp_retcode = 0;
        break;
      default:
        for (int j = 0; j < i; j++) {
          if (r[j].resp) {
            secure_zero(r[j].resp, strlen(r[j].resp));
            free(r[j].resp);
          }
        }
        free(r);
        return PAM_CONV_ERR;
    }
  }
  *resp = r;
  return PAM_SUCCESS;
}

/* Failure backoff (audit F7): brief, exponentially increasing pause after
 * each failed PAM attempt (500ms, 1s, 2s, 4s, capped at 5s), enforced in
 * the UI event loop — never by sleeping — so Esc/Ctrl-U cancel and redraw
 * stay responsive throughout. Cancelling input does NOT reset the counter
 * or the deadline (that would make the backoff trivially bypassable). */
static long long mlock_backoff_ms(unsigned attempts) {
  if (attempts == 0) return 0;
  unsigned shift = attempts - 1;
  if (shift > 4) shift = 4; /* 500ms << 4 = 8s, capped below */
  long long ms = 500LL << shift;
  return ms > 5000LL ? 5000LL : ms;
}

static void mlock_register_auth_failure(MlockApp *app) {
  if (!app) return;
  app->failed_attempts++;
  app->backoff_until_ms = now_ms() + mlock_backoff_ms(app->failed_attempts);
  app->auth_state = AUTH_FAILED;
  app->state_since_ms = now_ms();
}

static void start_pam_verify(MlockApp *app) {
  if (!app || app->pam_pid > 0) return;
  if (now_ms() < app->backoff_until_ms) return; /* backoff: refuse new attempts */
  if (app->pw_len == 0) {
    app->auth_state = AUTH_EMPTY_HINT;
    app->state_since_ms = now_ms();
    return;
  }

  int pw_pipe[2] = {-1, -1};
  int res_pipe[2] = {-1, -1};
  if (pipe2(pw_pipe, O_CLOEXEC) != 0) {
    secure_zero(app->pw_buf, sizeof(app->pw_buf));
    app->pw_len = 0;
    app->pw_glyphs = 0;
    app->auth_state = AUTH_FAILED;
    app->state_since_ms = now_ms();
    return;
  }
  if (pipe2(res_pipe, O_CLOEXEC) != 0) {
    close(pw_pipe[0]);
    close(pw_pipe[1]);
    secure_zero(app->pw_buf, sizeof(app->pw_buf));
    app->pw_len = 0;
    app->pw_glyphs = 0;
    app->auth_state = AUTH_FAILED;
    app->state_since_ms = now_ms();
    return;
  }

  pid_t pid = fork();
  if (pid < 0) {
    close(pw_pipe[0]);
    close(pw_pipe[1]);
    close(res_pipe[0]);
    close(res_pipe[1]);
    secure_zero(app->pw_buf, sizeof(app->pw_buf));
    app->pw_len = 0;
    app->pw_glyphs = 0;
    app->auth_state = AUTH_FAILED;
    app->state_since_ms = now_ms();
    return;
  }

  if (pid == 0) {
    /* Parent installs SIG_IGN for termination signals; a PAM worker must NOT
       inherit that, or parent-teardown kill(SIGTERM) would be a no-op. */
    struct sigaction dfl;
    memset(&dfl, 0, sizeof(dfl));
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(SIGTERM, &dfl, NULL);
    sigaction(SIGINT, &dfl, NULL);
    sigaction(SIGHUP, &dfl, NULL);
    sigaction(SIGPIPE, &dfl, NULL);
    /* Isolated PAM worker child: drop parent Wayland FD & inherited password copy */
    if (app->display) {
      int wfd = wl_display_get_fd(app->display);
      if (wfd >= 0) close(wfd);
    }
    secure_zero(app->pw_buf, sizeof(app->pw_buf));
    close(pw_pipe[1]);
    close(res_pipe[0]);
    char child_pw[MLOCK_PW_CAP];
    memset(child_pw, 0, sizeof(child_pw));
    (void)mlock(child_pw, sizeof(child_pw));
    size_t got = 0;
    while (got + 1 < sizeof(child_pw)) {
      ssize_t n = read(pw_pipe[0], child_pw + got, sizeof(child_pw) - 1 - got);
      if (n < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (n == 0) break;
      got += (size_t)n;
    }
    close(pw_pipe[0]);
    child_pw[got] = '\0';

    unsigned char ok = 0;
    if (got > 0) {
      struct passwd *pw = getpwuid(getuid());
      const char *user = (pw && pw->pw_name && pw->pw_name[0]) ? pw->pw_name : app->username;
      if (user && user[0]) {
        const char *service = "system-auth";
        if (access("/etc/pam.d/mlock", R_OK) == 0) service = "mlock";
        else if (access("/etc/pam.d/system-auth", R_OK) == 0) service = "system-auth";
        else if (access("/etc/pam.d/login", R_OK) == 0) service = "login";
        else if (access("/etc/pam.d/common-auth", R_OK) == 0) service = "common-auth";
        struct pam_pw_ctx pctx = {.password = child_pw};
        struct pam_conv conv = {.conv = mlock_pam_conv, .appdata_ptr = &pctx};
        pam_handle_t *pamh = NULL;
        int rc = pam_start(service, user, &conv, &pamh);
        if (rc == PAM_SUCCESS && pamh) {
          rc = pam_authenticate(pamh, PAM_SILENT);
          if (rc == PAM_SUCCESS) {
            int acct = pam_acct_mgmt(pamh, PAM_SILENT);
            if (acct == PAM_SUCCESS || acct == PAM_NEW_AUTHTOK_REQD) {
              (void)pam_setcred(pamh, PAM_REFRESH_CRED | PAM_SILENT);
              ok = 1;
            }
          }
          pam_end(pamh, rc);
        }
      }
    }

    if (ok && app->cfg.keyring_lock_with_mlock && got > 0) {
      (void)waykey_ctrl_unlock(getuid(), "login", child_pw, got);
    }

    secure_zero(child_pw, sizeof(child_pw));
    (void)munlock(child_pw, sizeof(child_pw));
    ssize_t w = write(res_pipe[1], &ok, 1);
    (void)w;
    close(res_pipe[1]);
    _exit(0);
  }

  /* Parent: feed password once, wipe parent buffer immediately, monitor res_pipe[0] */
  close(pw_pipe[0]);
  close(res_pipe[1]);
  size_t off = 0;
  while (off < app->pw_len) {
    ssize_t w = write(pw_pipe[1], app->pw_buf + off, app->pw_len - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      break;
    }
    off += (size_t)w;
  }
  close(pw_pipe[1]);

  secure_zero(app->pw_buf, sizeof(app->pw_buf));
  app->pw_len = 0;
  app->pw_glyphs = 0;

  int flags = fcntl(res_pipe[0], F_GETFL, 0);
  if (flags >= 0) fcntl(res_pipe[0], F_SETFL, flags | O_NONBLOCK);
  app->pam_pid = pid;
  app->pam_res_fd = res_pipe[0];
  app->auth_state = AUTH_VERIFYING;
  app->state_since_ms = now_ms();
}

/* ---------- SHM Buffer & Blurred Wallpaper Backdrop ---------- */

static int create_shm_file(size_t size) {
  int fd = (int)syscall(SYS_memfd_create, "mlock-shm", MFD_CLOEXEC);
  if (fd < 0) {
    char tmpl[] = "/tmp/mlock-shm-XXXXXX";
    fd = mkostemp(tmpl, O_CLOEXEC);
    if (fd >= 0) unlink(tmpl);
  }
  if (fd < 0) return -1;
  if (ftruncate(fd, (off_t)size) < 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static void box_blur_argb(uint32_t *pix, int w, int h, int radius) {
  if (!pix || w <= 2 || h <= 2 || radius < 1) return;
  uint32_t *tmp = malloc((size_t)w * (size_t)h * sizeof(uint32_t));
  if (!tmp) return;

  for (int pass = 0; pass < 2; pass++) {
    /* Horizontal */
    for (int y = 0; y < h; y++) {
      const uint32_t *srow = pix + (size_t)y * (size_t)w;
      uint32_t *drow = tmp + (size_t)y * (size_t)w;
      uint32_t sr = 0, sg = 0, sb = 0;
      int win = 2 * radius + 1;
      for (int k = -radius; k <= radius; k++) {
        int x = k < 0 ? 0 : (k >= w ? w - 1 : k);
        uint32_t c = srow[x];
        sr += (c >> 16) & 0xFFu;
        sg += (c >> 8) & 0xFFu;
        sb += c & 0xFFu;
      }
      for (int x = 0; x < w; x++) {
        drow[x] = 0xFF000000u | ((sr / (uint32_t)win) << 16) |
                  ((sg / (uint32_t)win) << 8) | (sb / (uint32_t)win);
        int x_rem = x - radius;
        int x_add = x + radius + 1;
        if (x_rem < 0) x_rem = 0;
        if (x_add >= w) x_add = w - 1;
        uint32_t cr = srow[x_rem];
        uint32_t ca = srow[x_add];
        sr = sr - ((cr >> 16) & 0xFFu) + ((ca >> 16) & 0xFFu);
        sg = sg - ((cr >> 8) & 0xFFu) + ((ca >> 8) & 0xFFu);
        sb = sb - (cr & 0xFFu) + (ca & 0xFFu);
      }
    }
    /* Vertical */
    for (int x = 0; x < w; x++) {
      uint32_t sr = 0, sg = 0, sb = 0;
      int win = 2 * radius + 1;
      for (int k = -radius; k <= radius; k++) {
        int y = k < 0 ? 0 : (k >= h ? h - 1 : k);
        uint32_t c = tmp[(size_t)y * (size_t)w + (size_t)x];
        sr += (c >> 16) & 0xFFu;
        sg += (c >> 8) & 0xFFu;
        sb += c & 0xFFu;
      }
      for (int y = 0; y < h; y++) {
        pix[(size_t)y * (size_t)w + (size_t)x] =
            0xFF000000u | ((sr / (uint32_t)win) << 16) |
            ((sg / (uint32_t)win) << 8) | (sb / (uint32_t)win);
        int y_rem = y - radius;
        int y_add = y + radius + 1;
        if (y_rem < 0) y_rem = 0;
        if (y_add >= h) y_add = h - 1;
        uint32_t cr = tmp[(size_t)y_rem * (size_t)w + (size_t)x];
        uint32_t ca = tmp[(size_t)y_add * (size_t)w + (size_t)x];
        sr = sr - ((cr >> 16) & 0xFFu) + ((ca >> 16) & 0xFFu);
        sg = sg - ((cr >> 8) & 0xFFu) + ((ca >> 8) & 0xFFu);
        sb = sb - (cr & 0xFFu) + (ca & 0xFFu);
      }
    }
  }
  free(tmp);
}

static void ensure_output_bg(MlockOutput *out) {
  MlockApp *app = out->app;
  if (out->bg_cache && out->bg_cache_w == out->width && out->bg_cache_h == out->height) {
    return;
  }
  if (out->bg_cache) {
    cairo_surface_destroy(out->bg_cache);
    out->bg_cache = NULL;
  }
  out->bg_cache_w = out->width;
  out->bg_cache_h = out->height;

  cairo_surface_t *bg = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, out->width, out->height);
  if (!bg || cairo_surface_status(bg) != CAIRO_STATUS_SUCCESS) {
    if (bg) cairo_surface_destroy(bg);
    return;
  }
  cairo_t *cr = cairo_create(bg);
  if (!cr || cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
    if (cr) cairo_destroy(cr);
    cairo_surface_destroy(bg);
    out->bg_cache = NULL;
    return;
  }

  if (app->wp_pixels && app->wp_w > 0 && app->wp_h > 0) {
    /* Render quarter-res blurred cover crop, then scale smoothly with Cairo */
    int qw = out->width / 4;
    int qh = out->height / 4;
    if (qw < 64) qw = 64;
    if (qh < 64) qh = 64;
    uint32_t *qpix = malloc((size_t)qw * (size_t)qh * sizeof(uint32_t));
    if (qpix) {
      double dst_ar = (double)out->width / (double)out->height;
      double src_ar = (double)app->wp_w / (double)app->wp_h;
      double sx0 = 0.0, sy0 = 0.0, sw = (double)app->wp_w, sh = (double)app->wp_h;
      if (src_ar > dst_ar) {
        sw = (double)app->wp_h * dst_ar;
        sx0 = ((double)app->wp_w - sw) * 0.5;
      } else {
        sh = (double)app->wp_w / dst_ar;
        sy0 = ((double)app->wp_h - sh) * 0.5;
      }
      for (int y = 0; y < qh; y++) {
        int sy = (int)(sy0 + ((double)y + 0.5) * sh / (double)qh);
        if (sy < 0) sy = 0;
        if (sy >= app->wp_h) sy = app->wp_h - 1;
        for (int x = 0; x < qw; x++) {
          int sx = (int)(sx0 + ((double)x + 0.5) * sw / (double)qw);
          if (sx < 0) sx = 0;
          if (sx >= app->wp_w) sx = app->wp_w - 1;
          qpix[(size_t)y * (size_t)qw + (size_t)x] =
              app->wp_pixels[(size_t)sy * (size_t)app->wp_w + (size_t)sx] | 0xFF000000u;
        }
      }
      if (app->cfg.blur_radius > 0) {
        box_blur_argb(qpix, qw, qh, app->cfg.blur_radius);
      }
      cairo_surface_t *qs = cairo_image_surface_create_for_data(
          (unsigned char *)qpix, CAIRO_FORMAT_RGB24, qw, qh, qw * 4);
      if (qs && cairo_surface_status(qs) == CAIRO_STATUS_SUCCESS) {
        cairo_save(cr);
        cairo_scale(cr, (double)out->width / (double)qw, (double)out->height / (double)qh);
        cairo_set_source_surface(cr, qs, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
        cairo_paint(cr);
        cairo_restore(cr);
      }
      if (qs) cairo_surface_destroy(qs); /* destroy before freeing backing pixels */
      free(qpix);

      /* Dim scrim for crisp foreground legibility */
      if (app->cfg.dim_opacity > 0.001) {
        cairo_set_source_rgba(cr, app->cfg.void_bg.r * 0.6, app->cfg.void_bg.g * 0.6,
                              app->cfg.void_bg.b * 0.6, app->cfg.dim_opacity);
        cairo_paint(cr);
      }
    }
  } else {
    cairo_pattern_t *grad = cairo_pattern_create_linear(0, 0, out->width, out->height);
    cairo_pattern_add_color_stop_rgb(grad, 0.0, app->cfg.void_bg.r,
                                     app->cfg.void_bg.g, app->cfg.void_bg.b);
    cairo_pattern_add_color_stop_rgb(grad, 1.0, app->cfg.surface_bg.r * 0.85,
                                     app->cfg.surface_bg.g * 0.85,
                                     app->cfg.surface_bg.b * 0.85);
    cairo_set_source(cr, grad);
    cairo_paint(cr);
    cairo_pattern_destroy(grad);
  }

  cairo_destroy(cr);
  out->bg_cache = bg;
}

static void rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r) {
  if (r > w * 0.5) r = w * 0.5;
  if (r > h * 0.5) r = h * 0.5;
  if (r < 0.0) r = 0.0;
  cairo_new_sub_path(cr);
  cairo_arc(cr, x + w - r, y + r, r, -M_PI * 0.5, 0);
  cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI * 0.5);
  cairo_arc(cr, x + r, y + h - r, r, M_PI * 0.5, M_PI);
  cairo_arc(cr, x + r, y + r, r, M_PI, M_PI * 1.5);
  cairo_close_path(cr);
}

static void draw_centered_text(cairo_t *cr, double cx, double y,
                               const char *font_str, const char *text,
                               double r, double g, double b, double a) {
  PangoLayout *layout = pango_cairo_create_layout(cr);
  if (!layout) return;
  PangoFontDescription *desc = pango_font_description_from_string(font_str);
  if (desc) {
    pango_layout_set_font_description(layout, desc);
    pango_font_description_free(desc);
  }
  pango_layout_set_text(layout, text ? text : "", -1);
  int tw = 0, th = 0;
  pango_layout_get_pixel_size(layout, &tw, &th);
  cairo_set_source_rgba(cr, r, g, b, a);
  cairo_move_to(cr, floor(cx - tw * 0.5), floor(y));
  pango_cairo_show_layout(cr, layout);
  g_object_unref(layout);
}

static void buffer_release(void *data, struct wl_buffer *buffer) {
  (void)data;
  wl_buffer_destroy(buffer);
}

static const struct wl_buffer_listener k_buffer_listener = {
    .release = buffer_release,
};

static void render_output(MlockOutput *out, bool is_primary) {
  MlockApp *app = out->app;
  if (!out->configured || out->width <= 0 || out->height <= 0 || !app->shm) return;
  /* compositor-supplied dimensions: bound stride (int) & total size (int32 pool) */
  if (out->width > INT32_MAX / 4 || out->height > INT32_MAX / 4) return;

  int w = out->width;
  int h = out->height;
  size_t stride = (size_t)w * 4u;
  size_t size = stride * (size_t)h;
  if (stride > (size_t)INT32_MAX || size > (size_t)INT32_MAX) return; /* wl_shm int32 */
  if (stride != 0 && size / stride != (size_t)h) return; /* overflow guard */

  ensure_output_bg(out);

  int fd = create_shm_file(size);
  if (fd < 0) return;

  void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (data == MAP_FAILED) {
    close(fd);
    return;
  }

  cairo_surface_t *surf = cairo_image_surface_create_for_data(
      (unsigned char *)data, CAIRO_FORMAT_ARGB32, w, h, (int)stride);
  if (!surf || cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
    if (surf) cairo_surface_destroy(surf);
    munmap(data, size);
    close(fd);
    return;
  }
  cairo_t *cr = cairo_create(surf);
  if (!cr || cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
    if (cr) cairo_destroy(cr);
    cairo_surface_destroy(surf);
    munmap(data, size);
    close(fd);
    return;
  }

  if (out->bg_cache) {
    cairo_set_source_surface(cr, out->bg_cache, 0, 0);
    cairo_paint(cr);
  } else {
    cairo_set_source_rgb(cr, app->cfg.void_bg.r, app->cfg.void_bg.g, app->cfg.void_bg.b);
    cairo_paint(cr);
  }

  time_t now = time(NULL);
  struct tm tm_now;
  localtime_r(&now, &tm_now);
  char time_str[32];
  char date_str[64];
  strftime(time_str, sizeof(time_str), app->cfg.clock_24h ? "%H:%M" : "%I:%M %p", &tm_now);
  strftime(date_str, sizeof(date_str), "%A, %B %d", &tm_now);

  double cx = out->width * 0.5;
  double cy = out->height * 0.5;

  /* Large crisp clock & date above card */
  if (app->cfg.show_clock) {
    draw_centered_text(cr, cx, cy - 210.0, "Plus Jakarta Sans Bold 56", time_str,
                       app->cfg.text.r, app->cfg.text.g, app->cfg.text.b, 0.96);
  }
  if (app->cfg.show_date) {
    draw_centered_text(cr, cx, app->cfg.show_clock ? (cy - 134.0) : (cy - 150.0),
                       "Plus Jakarta Sans 13", date_str,
                       app->cfg.muted.r, app->cfg.muted.g, app->cfg.muted.b, 0.92);
  }

  if (is_primary) {
    double card_w = 380.0;
    double card_h = 224.0;
    double card_x = floor(cx - card_w * 0.5);
    double card_y = floor(cy - 84.0);
    double rad = (double)(app->cfg.rounding > 0 ? app->cfg.rounding : 12);

    /* Soft drop shadow */
    rounded_rect(cr, card_x - 2, card_y + 6, card_w + 4, card_h + 4, rad + 2);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.42);
    cairo_fill(cr);

    /* Card surface */
    rounded_rect(cr, card_x, card_y, card_w, card_h, rad);
    cairo_set_source_rgba(cr, app->cfg.surface_bg.r, app->cfg.surface_bg.g,
                          app->cfg.surface_bg.b, 0.92);
    cairo_fill(cr);

    /* Status-colored border ring */
    MlockRgb ring_a = app->cfg.accent;
    MlockRgb ring_b = app->cfg.sec;
    if (app->auth_state == AUTH_FAILED) {
      ring_a = (MlockRgb){0.96, 0.34, 0.42};
      ring_b = (MlockRgb){0.98, 0.52, 0.32};
    } else if (app->auth_state == AUTH_VERIFYING) {
      ring_a = (MlockRgb){0.98, 0.75, 0.14};
      ring_b = app->cfg.accent;
    }
    cairo_pattern_t *bgrad = cairo_pattern_create_linear(card_x, card_y,
                                                         card_x + card_w, card_y + card_h);
    cairo_pattern_add_color_stop_rgba(bgrad, 0.0, ring_a.r, ring_a.g, ring_a.b, 0.92);
    cairo_pattern_add_color_stop_rgba(bgrad, 1.0, ring_b.r, ring_b.g, ring_b.b, 0.92);
    rounded_rect(cr, card_x + 1.0, card_y + 1.0, card_w - 2.0, card_h - 2.0, rad);
    cairo_set_source(cr, bgrad);
    cairo_set_line_width(cr, (double)(app->cfg.border_size > 0 ? app->cfg.border_size : 2));
    cairo_stroke(cr);
    cairo_pattern_destroy(bgrad);

    /* Header badge & username */
    draw_centered_text(cr, cx, card_y + 22.0, "JetBrains Mono Bold 9", "MODERNWM SESSION LOCK",
                       ring_a.r, ring_a.g, ring_a.b, 0.95);
    if (app->cfg.show_user) {
      draw_centered_text(cr, cx, card_y + 44.0, "Plus Jakarta Sans Bold 16", app->username,
                         app->cfg.text.r, app->cfg.text.g, app->cfg.text.b, 0.98);
    }

    /* Password field box */
    double box_w = card_w - 56.0;
    double box_h = 44.0;
    double box_x = card_x + 28.0;
    double box_y = card_y + 94.0;
    rounded_rect(cr, box_x, box_y, box_w, box_h, 8.0);
    cairo_set_source_rgba(cr, app->cfg.void_bg.r, app->cfg.void_bg.g,
                          app->cfg.void_bg.b, 0.94);
    cairo_fill(cr);
    rounded_rect(cr, box_x + 0.5, box_y + 0.5, box_w - 1.0, box_h - 1.0, 8.0);
    cairo_set_source_rgba(cr, ring_a.r, ring_a.g, ring_a.b,
                          app->pw_glyphs > 0 ? 0.78 : 0.35);
    cairo_set_line_width(cr, 1.5);
    cairo_stroke(cr);

    /* Password dots or placeholder */
    if (app->auth_state == AUTH_VERIFYING) {
      draw_centered_text(cr, cx, box_y + 13.0, "Plus Jakarta Sans 11", "Verifying credentials...",
                         ring_a.r, ring_a.g, ring_a.b, 0.95);
    } else if (app->pw_glyphs > 0) {
      size_t shown = app->pw_glyphs > 24 ? 24 : app->pw_glyphs;
      double dot_r = 4.2;
      double gap = 12.0;
      double total_w = (double)(shown - 1) * gap;
      double start_x = cx - total_w * 0.5;
      double dot_y = box_y + box_h * 0.5;
      cairo_set_source_rgba(cr, app->cfg.text.r, app->cfg.text.g, app->cfg.text.b, 0.96);
      for (size_t i = 0; i < shown; i++) {
        cairo_arc(cr, start_x + (double)i * gap, dot_y, dot_r, 0, 2.0 * M_PI);
        cairo_fill(cr);
      }
    } else {
      draw_centered_text(cr, cx, box_y + 13.0, "Plus Jakarta Sans 11", "Enter password",
                         app->cfg.muted.r, app->cfg.muted.g, app->cfg.muted.b, 0.72);
    }

    /* Status / Caps Lock footer line */
    const char *status_txt = "Press Enter to unlock  •  Esc to clear";
    MlockRgb status_col = app->cfg.muted;
    if (app->auth_state == AUTH_FAILED) {
      status_txt = (now_ms() < app->backoff_until_ms)
                       ? "Authentication failed — please wait a moment"
                       : "Authentication failed — try again";
      status_col = (MlockRgb){0.96, 0.38, 0.46};
    } else if (app->auth_state == AUTH_EMPTY_HINT) {
      status_txt = "Password cannot be empty";
      status_col = (MlockRgb){0.98, 0.75, 0.14};
    } else if (app->caps_lock) {
      status_txt = "Caps Lock is active";
      status_col = (MlockRgb){0.98, 0.75, 0.14};
    }
    draw_centered_text(cr, cx, card_y + 158.0, "Plus Jakarta Sans 10", status_txt,
                       status_col.r, status_col.g, status_col.b, 0.92);
  }

  cairo_destroy(cr);
  cairo_surface_flush(surf);
  cairo_surface_destroy(surf);
  munmap(data, size);

  struct wl_shm_pool *pool = wl_shm_create_pool(app->shm, fd, (int32_t)size);
  close(fd);
  if (!pool) return;
  struct wl_buffer *buf = wl_shm_pool_create_buffer(
      pool, 0, w, h, (int)stride, WL_SHM_FORMAT_ARGB8888);
  wl_shm_pool_destroy(pool);
  if (!buf) return;

  wl_buffer_add_listener(buf, &k_buffer_listener, NULL);
  wl_surface_attach(out->surface, buf, 0, 0);
  wl_surface_damage_buffer(out->surface, 0, 0, w, h);
  wl_surface_commit(out->surface);
  out->dirty = false;
}

static void mark_all_dirty(MlockApp *app) {
  for (int i = 0; i < MLOCK_MAX_OUTPUTS; i++) {
    if (app->outputs[i].active) {
      app->outputs[i].dirty = true;
    }
  }
}

/* ---------- Wayland Listeners ---------- */

static void lock_surface_configure(void *data,
                                   struct ext_session_lock_surface_v1 *lock_surface,
                                   uint32_t serial, uint32_t width, uint32_t height) {
  MlockOutput *out = (MlockOutput *)data;
  /* reject absurd compositor sizes to avoid stride/size truncation & overflow */
  if (width > (uint32_t)(INT32_MAX / 4) || height > (uint32_t)(INT32_MAX / 4)) {
    out->width = 0;
    out->height = 0;
    out->configured = false;
    ext_session_lock_surface_v1_ack_configure(lock_surface, serial);
    return;
  }
  out->width = (int)width;
  out->height = (int)height;
  out->configured = true;
  out->dirty = true;
  ext_session_lock_surface_v1_ack_configure(lock_surface, serial);
  bool is_focused = (out->app->focused_idx >= 0 &&
                     out->app->focused_idx < MLOCK_MAX_OUTPUTS &&
                     out == &out->app->outputs[out->app->focused_idx]);
  render_output(out, is_focused);
}

static const struct ext_session_lock_surface_v1_listener k_lock_surf_listener = {
    .configure = lock_surface_configure,
};

static void create_lock_surface_for_output(MlockApp *app, MlockOutput *out) {
  if (!app->lock || !app->compositor || !out->wl_output || out->lock_surface) return;
  out->surface = wl_compositor_create_surface(app->compositor);
  if (!out->surface) return;
  out->lock_surface = ext_session_lock_v1_get_lock_surface(app->lock, out->surface, out->wl_output);
  if (!out->lock_surface) {
    wl_surface_destroy(out->surface);
    out->surface = NULL;
    return;
  }
  ext_session_lock_surface_v1_add_listener(out->lock_surface, &k_lock_surf_listener, out);
}

static void session_lock_locked(void *data, struct ext_session_lock_v1 *lock) {
  (void)lock;
  MlockApp *app = (MlockApp *)data;
  app->locked_acked = true;
  mark_all_dirty(app);
}

static void session_lock_finished(void *data, struct ext_session_lock_v1 *lock) {
  (void)lock;
  MlockApp *app = (MlockApp *)data;
  app->finished_abort = true;
}

static const struct ext_session_lock_v1_listener k_lock_listener = {
    .locked = session_lock_locked,
    .finished = session_lock_finished,
};

static void kb_keymap(void *data, struct wl_keyboard *kb, uint32_t format,
                      int32_t fd, uint32_t size) {
  (void)kb;
  MlockApp *app = (MlockApp *)data;
  if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || size == 0 || !app->xkb_ctx) {
    close(fd);
    return;
  }
  char *map_shm = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (map_shm == MAP_FAILED) return;

  if (app->xkb_state) {
    xkb_state_unref(app->xkb_state);
    app->xkb_state = NULL;
  }
  if (app->xkb_keymap) {
    xkb_keymap_unref(app->xkb_keymap);
    app->xkb_keymap = NULL;
  }
  app->xkb_keymap = xkb_keymap_new_from_string(
      app->xkb_ctx, map_shm, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
  munmap(map_shm, size);
  if (app->xkb_keymap) {
    app->xkb_state = xkb_state_new(app->xkb_keymap);
  }
}

static void kb_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
                     struct wl_surface *surface, struct wl_array *keys) {
  (void)kb;
  (void)serial;
  (void)keys;
  MlockApp *app = (MlockApp *)data;
  for (int i = 0; i < MLOCK_MAX_OUTPUTS; i++) {
    if (app->outputs[i].active && app->outputs[i].surface == surface) {
      app->focused_idx = i;
      mark_all_dirty(app);
      break;
    }
  }
}

static void kb_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
                     struct wl_surface *surface) {
  (void)data;
  (void)kb;
  (void)serial;
  (void)surface;
}

static void pw_pop_utf8_char(MlockApp *app) {
  if (app->pw_len == 0) return;
  size_t i = app->pw_len;
  while (i > 0) {
    i--;
    unsigned char b = (unsigned char)app->pw_buf[i];
    app->pw_buf[i] = '\0';
    if ((b & 0xC0u) != 0x80u) break;
  }
  app->pw_len = i;
  if (app->pw_glyphs > 0) app->pw_glyphs--;
}

static void kb_key(void *data, struct wl_keyboard *kb, uint32_t serial,
                   uint32_t time_ms, uint32_t key, uint32_t state) {
  (void)kb;
  (void)serial;
  (void)time_ms;
  MlockApp *app = (MlockApp *)data;
  if (state != WL_KEYBOARD_KEY_STATE_PRESSED || !app->xkb_state) return;
  if (app->auth_state == AUTH_VERIFYING) return;

  uint32_t keycode = key + 8;
  xkb_keysym_t sym = xkb_state_key_get_one_sym(app->xkb_state, keycode);
  bool ctrl = xkb_state_mod_name_is_active(app->xkb_state, XKB_MOD_NAME_CTRL,
                                           XKB_STATE_MODS_EFFECTIVE) > 0;

  /* Cancel stays responsive during backoff, but clearing the input must
   * NOT reset failed_attempts/backoff_until_ms (see mlock_backoff_ms). */
  if (sym == XKB_KEY_Escape || (ctrl && (sym == XKB_KEY_u || sym == XKB_KEY_U))) {
    secure_zero(app->pw_buf, sizeof(app->pw_buf));
    app->pw_len = 0;
    app->pw_glyphs = 0;
    app->auth_state = AUTH_IDLE;
    mark_all_dirty(app);
    return;
  }
  if (now_ms() < app->backoff_until_ms) return; /* backoff: ignore Enter/typing */

  if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
    start_pam_verify(app);
    mark_all_dirty(app);
    return;
  }
  if (sym == XKB_KEY_BackSpace) {
    pw_pop_utf8_char(app);
    app->auth_state = app->pw_len > 0 ? AUTH_TYPING : AUTH_IDLE;
    mark_all_dirty(app);
    return;
  }
  if (ctrl) return;

  char utf8[16] = "";
  int n = xkb_state_key_get_utf8(app->xkb_state, keycode, utf8, sizeof(utf8));
  if (n > 0 && n < (int)sizeof(utf8) &&
      (unsigned char)utf8[0] >= 0x20u && (unsigned char)utf8[0] != 0x7Fu) {
    if (app->pw_len + (size_t)n < sizeof(app->pw_buf)) {
      memcpy(app->pw_buf + app->pw_len, utf8, (size_t)n);
      app->pw_len += (size_t)n;
      app->pw_buf[app->pw_len] = '\0';
      app->pw_glyphs++;
      app->auth_state = AUTH_TYPING;
      mark_all_dirty(app);
    }
  }
  secure_zero(utf8, sizeof(utf8));
}

static void kb_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
                         uint32_t mods_depressed, uint32_t mods_latched,
                         uint32_t mods_locked, uint32_t group) {
  (void)kb;
  (void)serial;
  MlockApp *app = (MlockApp *)data;
  if (!app->xkb_state) return;
  xkb_state_update_mask(app->xkb_state, mods_depressed, mods_latched, mods_locked, 0, 0, group);
  bool caps = xkb_state_mod_name_is_active(app->xkb_state, XKB_MOD_NAME_CAPS,
                                           XKB_STATE_MODS_LOCKED) > 0;
  if (caps != app->caps_lock) {
    app->caps_lock = caps;
    mark_all_dirty(app);
  }
}

static void kb_repeat_info(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay) {
  (void)data;
  (void)kb;
  (void)rate;
  (void)delay;
}

static const struct wl_keyboard_listener k_kb_listener = {
    .keymap = kb_keymap,
    .enter = kb_enter,
    .leave = kb_leave,
    .key = kb_key,
    .modifiers = kb_modifiers,
    .repeat_info = kb_repeat_info,
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
  MlockApp *app = (MlockApp *)data;
  bool has_kb = (caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0;
  if (has_kb && !app->keyboard) {
    app->keyboard = wl_seat_get_keyboard(seat);
    if (app->keyboard) wl_keyboard_add_listener(app->keyboard, &k_kb_listener, app);
  } else if (!has_kb && app->keyboard) {
    wl_keyboard_destroy(app->keyboard);
    app->keyboard = NULL;
  }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {
  (void)data;
  (void)seat;
  (void)name;
}

static const struct wl_seat_listener k_seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
                            const char *interface, uint32_t version) {
  MlockApp *app = (MlockApp *)data;
  if (strcmp(interface, wl_compositor_interface.name) == 0 && !app->compositor) {
    app->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                       version < 4 ? version : 4);
  } else if (strcmp(interface, wl_shm_interface.name) == 0 && !app->shm) {
    app->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
  } else if (strcmp(interface, wl_seat_interface.name) == 0 && !app->seat) {
    app->seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 5 ? version : 5);
    wl_seat_add_listener(app->seat, &k_seat_listener, app);
  } else if (strcmp(interface, ext_session_lock_manager_v1_interface.name) == 0 && !app->lock_mgr) {
    app->lock_mgr = wl_registry_bind(reg, name, &ext_session_lock_manager_v1_interface, 1);
  } else if (strcmp(interface, wl_output_interface.name) == 0) {
    int slot = -1;
    for (int i = 0; i < MLOCK_MAX_OUTPUTS; i++) {
      if (!app->outputs[i].active) {
        slot = i;
        break;
      }
    }
    if (slot >= 0) {
      MlockOutput *out = &app->outputs[slot];
      memset(out, 0, sizeof(*out));
      out->active = true;
      out->app = app;
      out->wl_name = name;
      out->wl_output = wl_registry_bind(reg, name, &wl_output_interface,
                                        version < 3 ? version : 3);
      if (app->output_count == 0) app->focused_idx = slot;
      app->output_count++;
      if (app->lock) {
        create_lock_surface_for_output(app, out);
      }
    }
  }
}

static void registry_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
  (void)reg;
  MlockApp *app = (MlockApp *)data;
  for (int i = 0; i < MLOCK_MAX_OUTPUTS; i++) {
    if (app->outputs[i].active && app->outputs[i].wl_name == name) {
      if (app->outputs[i].bg_cache) cairo_surface_destroy(app->outputs[i].bg_cache);
      if (app->outputs[i].lock_surface) ext_session_lock_surface_v1_destroy(app->outputs[i].lock_surface);
      if (app->outputs[i].surface) wl_surface_destroy(app->outputs[i].surface);
      if (app->outputs[i].wl_output) wl_output_destroy(app->outputs[i].wl_output);
      memset(&app->outputs[i], 0, sizeof(app->outputs[i]));
      if (app->output_count > 0) app->output_count--;
      if (app->focused_idx == i) {
        app->focused_idx = 0;
        for (int k = 0; k < MLOCK_MAX_OUTPUTS; k++) {
          if (app->outputs[k].active) {
            app->focused_idx = k;
            break;
          }
        }
        mark_all_dirty(app);
      }
      break;
    }
  }
}

static const struct wl_registry_listener k_registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

/* Bounded child reaping: SIGTERM, short grace, then SIGKILL. Never blocks forever. */
static void reap_child(pid_t pid, int grace_ms) {
  if (pid <= 0) return;
  int status = 0;
  pid_t r;
  do { r = waitpid(pid, &status, WNOHANG); } while (r < 0 && errno == EINTR);
  if (r == pid || r < 0) return; /* already reaped / no such child */

  kill(pid, SIGTERM);
  long long deadline = now_ms() + (grace_ms > 0 ? grace_ms : 500);
  int reaped = 0;
  while (now_ms() < deadline) {
    do { r = waitpid(pid, &status, WNOHANG); } while (r < 0 && errno == EINTR);
    if (r == pid) { reaped = 1; break; }
    if (r < 0) { reaped = 1; break; }
    struct timespec ts = {0, 1000000L}; /* 1ms */
    nanosleep(&ts, NULL);
  }
  if (!reaped) {
    kill(pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  }
}

static void print_usage(void) {
  printf("Usage: mlock [--help] [--version]\n\n"
         "Native Wayland ext-session-lock-v1 + Linux PAM screen locker for ModernWM.\n"
         "Locks the session, renders a blurred wallpaper backdrop, and authenticates\n"
         "via PAM in an isolated worker process. No positional arguments.\n\n"
         "  --help     Show this help and exit\n"
         "  --version  Show version and exit\n");
}

int main(int argc, char **argv) {
  /* CLI: --help / --version (no positional args) */
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      print_usage();
      return 0;
    }
    if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-V") == 0) {
      printf("mlock %s\n", MODERNWM_VERSION);
      return 0;
    }
  }

  /* Never allow stray termination signals to drop an active session lock */
  signal(SIGINT, SIG_IGN);
  signal(SIGTERM, SIG_IGN);
  signal(SIGHUP, SIG_IGN);
  signal(SIGPIPE, SIG_IGN);

  /* Prevent core dumps and ptrace memory reads while holding password material */
  (void)prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
  struct rlimit zero_core = {0, 0};
  (void)setrlimit(RLIMIT_CORE, &zero_core);

  MlockApp app;
  memset(&app, 0, sizeof(app));
  app.pam_res_fd = -1;
  (void)mlock(app.pw_buf, sizeof(app.pw_buf));

  struct passwd *pw = getpwuid(getuid());
  modernwm_safe_copy(app.username, sizeof(app.username),
                     (pw && pw->pw_name && pw->pw_name[0]) ? pw->pw_name : "user");

  load_config(&app.cfg);
  const char *wp_path = app.cfg.lock_wallpaper_path[0]
                            ? app.cfg.lock_wallpaper_path
                            : app.cfg.wallpaper_path;
  if (wp_path && wp_path[0]) {
    (void)modernwm_img_load_argb(wp_path, &app.wp_pixels, &app.wp_w, &app.wp_h);
  }

  app.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  int exit_code = 1;

  app.display = wl_display_connect(NULL);
  if (!app.display) {
    fprintf(stderr, "[mlock] Failed to connect to Wayland display.\n");
    goto cleanup;
  }

  app.registry = wl_display_get_registry(app.display);
  wl_registry_add_listener(app.registry, &k_registry_listener, &app);
  wl_display_roundtrip(app.display);
  wl_display_roundtrip(app.display);

  if (!app.compositor || !app.shm || !app.lock_mgr) {
    fprintf(stderr, "[mlock] Compositor does not expose ext-session-lock-v1.\n");
    goto cleanup;
  }

  app.lock = ext_session_lock_manager_v1_lock(app.lock_mgr);
  if (!app.lock) {
    /* NULL lock object: fail cleanly instead of crashing in add_listener */
    fprintf(stderr, "[mlock] ext_session_lock_manager_v1_lock returned NULL.\n");
    goto cleanup;
  }
  ext_session_lock_v1_add_listener(app.lock, &k_lock_listener, &app);
  for (int i = 0; i < MLOCK_MAX_OUTPUTS; i++) {
    if (app.outputs[i].active) {
      create_lock_surface_for_output(&app, &app.outputs[i]);
    }
  }
  wl_display_roundtrip(app.display);

  if (app.finished_abort) {
    fprintf(stderr, "[mlock] Session lock rejected (another locker is already active).\n");
    goto cleanup; /* app.lock NOT unlocked; ordered teardown in cleanup */
  }

  /* Render & commit initial lock surfaces BEFORE any blocking keyring work. */
  for (int i = 0; i < MLOCK_MAX_OUTPUTS; i++) {
    if (app.outputs[i].active && app.outputs[i].configured) {
      render_output(&app.outputs[i], i == app.focused_idx);
    }
  }
  wl_display_flush(app.display);

  /* Trigger keyring lock asynchronously so waykeyd can't stall lock presentation. */
  if (app.cfg.keyring_lock_with_mlock) {
    pid_t kpid = fork();
    if (kpid == 0) {
      struct sigaction dfl;
      memset(&dfl, 0, sizeof(dfl));
      dfl.sa_handler = SIG_DFL;
      sigemptyset(&dfl.sa_mask);
      sigaction(SIGTERM, &dfl, NULL);
      sigaction(SIGINT, &dfl, NULL);
      sigaction(SIGHUP, &dfl, NULL);
      sigaction(SIGPIPE, &dfl, NULL);
      if (app.display) {
        int wfd = wl_display_get_fd(app.display);
        if (wfd >= 0) close(wfd);
      }
      (void)waykey_ctrl_lock(getuid());
      _exit(0);
    }
    if (kpid > 0) app.waykey_pid = kpid;
  }

  int wl_fd = wl_display_get_fd(app.display);
  time_t last_minute = time(NULL) / 60;

  while (!app.unlocked && !app.finished_abort) {
    long long t_now = now_ms();
    if ((app.auth_state == AUTH_FAILED || app.auth_state == AUTH_EMPTY_HINT) &&
        (t_now - app.state_since_ms) >= 2500LL &&
        !(app.auth_state == AUTH_FAILED && t_now < app.backoff_until_ms)) {
      app.auth_state = app.pw_len > 0 ? AUTH_TYPING : AUTH_IDLE;
      mark_all_dirty(&app);
    }

    time_t cur_min = time(NULL) / 60;
    if (cur_min != last_minute) {
      last_minute = cur_min;
      mark_all_dirty(&app);
    }

    for (int i = 0; i < MLOCK_MAX_OUTPUTS; i++) {
      if (app.outputs[i].active && app.outputs[i].dirty && app.outputs[i].configured) {
        render_output(&app.outputs[i], i == app.focused_idx);
      }
    }

    /* reap async keyring worker without blocking */
    if (app.waykey_pid > 0) {
      pid_t r;
      do { r = waitpid(app.waykey_pid, NULL, WNOHANG); } while (r < 0 && errno == EINTR);
      if (r == app.waykey_pid || r < 0) app.waykey_pid = 0;
    }

    while (wl_display_prepare_read(app.display) != 0) {
      wl_display_dispatch_pending(app.display);
    }
    int fl = wl_display_flush(app.display);
    if (fl < 0 && errno != EAGAIN) {
      wl_display_cancel_read(app.display);
      break;
    }

    struct pollfd pfds[2];
    int nfds = 1;
    pfds[0].fd = wl_fd;
    /* add POLLOUT when outbound queue couldn't fully flush (EAGAIN) */
    pfds[0].events = POLLIN | ((fl < 0 && errno == EAGAIN) ? POLLOUT : 0);
    pfds[0].revents = 0;
    if (app.pam_res_fd >= 0) {
      pfds[1].fd = app.pam_res_fd;
      pfds[1].events = POLLIN;
      pfds[1].revents = 0;
      nfds = 2;
    }

    int pret = poll(pfds, (nfds_t)nfds, 500);
    if (pret < 0) {
      wl_display_cancel_read(app.display);
      if (errno == EINTR) continue;
      break;
    }

    if (pret > 0 && (pfds[0].revents & (POLLIN | POLLOUT))) {
      if (pfds[0].revents & POLLIN) {
        if (wl_display_read_events(app.display) < 0) break;
      } else {
        wl_display_cancel_read(app.display);
      }
      wl_display_dispatch_pending(app.display);
      if (pfds[0].revents & POLLOUT) (void)wl_display_flush(app.display);
    } else {
      wl_display_cancel_read(app.display);
      if (pret > 0 && (pfds[0].revents & (POLLERR | POLLHUP))) {
        break;
      }
    }

    if (nfds == 2 && pret > 0 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
      unsigned char ok = 0;
      ssize_t n;
      do {
        n = read(app.pam_res_fd, &ok, 1);
      } while (n < 0 && errno == EINTR);
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
          !(pfds[1].revents & (POLLHUP | POLLERR))) {
        continue;
      }
      close(app.pam_res_fd);
      app.pam_res_fd = -1;
      if (app.pam_pid > 0) {
        while (waitpid(app.pam_pid, NULL, 0) < 0 && errno == EINTR) {}
        app.pam_pid = 0;
      }
      if (n == 1 && ok == 1) {
        app.failed_attempts = 0;
        app.backoff_until_ms = 0;
        app.unlocked = true;
      } else {
        mlock_register_auth_failure(&app);
        mark_all_dirty(&app);
      }
    }
  }

  exit_code = app.unlocked ? 0 : 1;

cleanup:
  secure_zero(app.pw_buf, sizeof(app.pw_buf));
  (void)munlock(app.pw_buf, sizeof(app.pw_buf));

  if (app.pam_res_fd >= 0) {
    close(app.pam_res_fd);
    app.pam_res_fd = -1;
  }
  /* bounded PAM-child reaping: SIGTERM grace then SIGKILL (never deadlock) */
  if (app.pam_pid > 0) {
    reap_child(app.pam_pid, 500);
    app.pam_pid = 0;
  }
  if (app.waykey_pid > 0) {
    reap_child(app.waykey_pid, 500);
    app.waykey_pid = 0;
  }

  /* ext-session-lock-v1 ordering: destroy child lock surfaces BEFORE lock */
  for (int i = 0; i < MLOCK_MAX_OUTPUTS; i++) {
    if (!app.outputs[i].active) continue;
    if (app.outputs[i].lock_surface) {
      ext_session_lock_surface_v1_destroy(app.outputs[i].lock_surface);
      app.outputs[i].lock_surface = NULL;
    }
    if (app.outputs[i].surface) {
      wl_surface_destroy(app.outputs[i].surface);
      app.outputs[i].surface = NULL;
    }
  }

  if (app.unlocked && app.lock) {
    ext_session_lock_v1_unlock_and_destroy(app.lock);
    app.lock = NULL;
    if (app.display) wl_display_roundtrip(app.display);
  } else if (app.lock) {
    ext_session_lock_v1_destroy(app.lock);
    app.lock = NULL;
  }

  for (int i = 0; i < MLOCK_MAX_OUTPUTS; i++) {
    if (!app.outputs[i].active) continue;
    if (app.outputs[i].bg_cache) cairo_surface_destroy(app.outputs[i].bg_cache);
    if (app.outputs[i].wl_output) wl_output_destroy(app.outputs[i].wl_output);
    memset(&app.outputs[i], 0, sizeof(app.outputs[i]));
  }
  if (app.keyboard) wl_keyboard_destroy(app.keyboard);
  if (app.seat) wl_seat_destroy(app.seat);
  if (app.lock_mgr) ext_session_lock_manager_v1_destroy(app.lock_mgr);
  if (app.shm) wl_shm_destroy(app.shm);
  if (app.compositor) wl_compositor_destroy(app.compositor);
  if (app.registry) wl_registry_destroy(app.registry);
  if (app.display) wl_display_disconnect(app.display);

  if (app.xkb_state) xkb_state_unref(app.xkb_state);
  if (app.xkb_keymap) xkb_keymap_unref(app.xkb_keymap);
  if (app.xkb_ctx) xkb_context_unref(app.xkb_ctx);
  free(app.wp_pixels);

  return exit_code;
}
