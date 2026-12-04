#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "mwm_keybind.h"
#include "modernwm-common.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

typedef struct {
  const char *name;
  uint32_t sym;
} MwmKeySymEntry;

/* Standard XKB keysym values (matches <xkbcommon/xkbcommon-keysyms.h>) */
static const MwmKeySymEntry k_special_syms[] = {
    {"return", 0xff0d},
    {"enter", 0xff0d},
    {"escape", 0xff1b},
    {"esc", 0xff1b},
    {"tab", 0xff09},
    {"space", 0x0020},
    {"backspace", 0xff08},
    {"delete", 0xffff},
    {"del", 0xffff},
    {"print", 0xff61},
    {"printscreen", 0xff61},
    {"left", 0xff51},
    {"up", 0xff52},
    {"right", 0xff53},
    {"down", 0xff54},
    {"home", 0xff50},
    {"end", 0xff57},
    {"pageup", 0xff55},
    {"page_up", 0xff55},
    {"pagedown", 0xff56},
    {"page_down", 0xff56},
    {"minus", 0x002d},
    {"equal", 0x003d},
    {"plus", 0x002b},
    {"f1", 0xffbe}, {"f2", 0xffbf}, {"f3", 0xffc0}, {"f4", 0xffc1},
    {"f5", 0xffc2}, {"f6", 0xffc3}, {"f7", 0xffc4}, {"f8", 0xffc5},
    {"f9", 0xffc6}, {"f10", 0xffc7}, {"f11", 0xffc8}, {"f12", 0xffc9},
};

static uint32_t lower_ascii_sym(uint32_t sym) {
  if (sym >= 'A' && sym <= 'Z') return sym + ('a' - 'A');
  return sym;
}

static bool parse_key_token(const char *tok, uint32_t *out_sym) {
  if (!tok || !tok[0] || !out_sym) return false;
  if (tok[1] == '\0') {
    unsigned char ch = (unsigned char)tok[0];
    if (ch >= 0x21 && ch <= 0x7e) {
      *out_sym = lower_ascii_sym((uint32_t)ch);
      return true;
    }
    return false;
  }
  for (size_t i = 0; i < sizeof(k_special_syms) / sizeof(k_special_syms[0]); i++) {
    if (strcasecmp(tok, k_special_syms[i].name) == 0) {
      *out_sym = k_special_syms[i].sym;
      return true;
    }
  }
  return false;
}

bool mwm_keybind_parse(const char *raw, MwmKeybindSpec *out) {
  if (!out) return false;
  out->mods = 0;
  out->sym = 0;
  out->valid = false;
  if (!raw || !raw[0]) return false;

  char buf[128];
  size_t len = strnlen(raw, sizeof(buf));
  if (len == 0 || len >= sizeof(buf)) return false;
  memcpy(buf, raw, len + 1);

  uint32_t mods = 0;
  uint32_t sym = 0;
  bool has_key = false;

  char *p = buf;
  while (*p) {
    char *plus = strchr(p, '+');
    if (plus) *plus = '\0';

    while (*p && isspace((unsigned char)*p)) p++;
    size_t tlen = strlen(p);
    while (tlen > 0 && isspace((unsigned char)p[tlen - 1])) p[--tlen] = '\0';

    if (tlen == 0) return false;

    if (strcasecmp(p, "alt") == 0 || strcasecmp(p, "mod1") == 0 ||
        strcasecmp(p, "alt_l") == 0 || strcasecmp(p, "alt_r") == 0 ||
        strcasecmp(p, "option") == 0) {
      mods |= MWM_MOD_ALT;
    } else if (strcasecmp(p, "shift") == 0 ||
               strcasecmp(p, "shift_l") == 0 || strcasecmp(p, "shift_r") == 0) {
      mods |= MWM_MOD_SHIFT;
    } else if (strcasecmp(p, "ctrl") == 0 || strcasecmp(p, "control") == 0 ||
               strcasecmp(p, "ctrl_l") == 0 || strcasecmp(p, "ctrl_r") == 0 ||
               strcasecmp(p, "control_l") == 0 || strcasecmp(p, "control_r") == 0) {
      mods |= MWM_MOD_CTRL;
    } else if (strcasecmp(p, "super") == 0 || strcasecmp(p, "mod4") == 0 ||
               strcasecmp(p, "logo") == 0 || strcasecmp(p, "meta") == 0 ||
               strcasecmp(p, "win") == 0 || strcasecmp(p, "windows") == 0 ||
               strcasecmp(p, "cmd") == 0 || strcasecmp(p, "command") == 0 ||
               strcasecmp(p, "super_l") == 0 || strcasecmp(p, "super_r") == 0 ||
               strcasecmp(p, "meta_l") == 0 || strcasecmp(p, "meta_r") == 0) {
      mods |= MWM_MOD_LOGO;
    } else {
      if (has_key) return false;
      if (!parse_key_token(p, &sym)) return false;
      has_key = true;
    }

    if (!plus) break;
    p = plus + 1;
    if (!*p) return false;
  }

  if (!has_key) return false;
  out->mods = mods;
  out->sym = sym;
  out->valid = true;
  return true;
}

bool mwm_keybind_is_safe_global(uint32_t mods, uint32_t sym) {
  if ((mods & (MWM_MOD_ALT | MWM_MOD_CTRL | MWM_MOD_LOGO)) != 0) {
    return true;
  }
  /* Without Alt/Ctrl/Super, only allow dedicated function/special/XF86 keys
   * so bare or Shift-only typing keys (e.g. "F", "Shift+F", "Space") can never
   * hijack normal keyboard input across the compositor. */
  if (sym >= 0xffbeu && sym <= 0xffe0u) return true;          /* F1..F35 */
  if (sym >= 0x1008ff00u && sym <= 0x1008ffffu) return true;  /* XF86 hardware/media */
  switch (sym) {
    case 0xff61u: /* Print */
    case 0xff15u: /* Sys_Req */
    case 0xff13u: /* Pause */
    case 0xff14u: /* Scroll_Lock */
    case 0xff67u: /* Menu */
    case 0xff6au: /* Help */
      return true;
    default:
      return false;
  }
}

bool mwm_keybind_matches(uint32_t active_mods, uint32_t sym, const MwmKeybindSpec *spec) {
  if (!spec || !spec->valid) return false;
  uint32_t masked = active_mods & MWM_MOD_MASK;
  if (masked != spec->mods) return false;
  return lower_ascii_sym(sym) == lower_ascii_sym(spec->sym);
}

bool mwm_keybind_format(const MwmKeybindSpec *spec, char *out, size_t cap) {
  if (!spec || !spec->valid || !out || cap < 2) return false;
  out[0] = '\0';
  size_t off = 0;

  const struct { uint32_t bit; const char *lbl; } mods[] = {
      {MWM_MOD_LOGO, "Super+"},
      {MWM_MOD_CTRL, "Ctrl+"},
      {MWM_MOD_ALT, "Alt+"},
      {MWM_MOD_SHIFT, "Shift+"},
  };
  for (size_t i = 0; i < sizeof(mods) / sizeof(mods[0]); i++) {
    if (spec->mods & mods[i].bit) {
      int n = snprintf(out + off, cap - off, "%s", mods[i].lbl);
      if (n < 0 || (size_t)n >= cap - off) return false;
      off += (size_t)n;
    }
  }

  const char *key_name = NULL;
  for (size_t i = 0; i < sizeof(k_special_syms) / sizeof(k_special_syms[0]); i++) {
    if (k_special_syms[i].sym == spec->sym) {
      key_name = k_special_syms[i].name;
      break;
    }
  }
  if (key_name) {
    int n = snprintf(out + off, cap - off, "%c%s",
                     (char)toupper((unsigned char)key_name[0]), key_name + 1);
    return (n > 0 && (size_t)n < cap - off);
  }
  if (spec->sym >= 0x21 && spec->sym <= 0x7e) {
    char c = (char)toupper((unsigned char)spec->sym);
    if (off + 2 > cap) return false;
    out[off] = c;
    out[off + 1] = '\0';
    return true;
  }
  return false;
}

bool mwm_cmd_needs_shell(const char *cmd) {
  if (!cmd) return false;
  bool in_sq = false, in_dq = false;
  for (const char *p = cmd; *p; p++) {
    if (*p == '\\' && !in_sq && p[1]) {
      p++;
      continue;
    }
    if (*p == '\'' && !in_dq) {
      in_sq = !in_sq;
      continue;
    }
    if (*p == '"' && !in_sq) {
      in_dq = !in_dq;
      continue;
    }
    if (!in_sq && !in_dq) {
      if (*p == '|' || *p == ';' || *p == '&' || *p == '>' || *p == '<' ||
          *p == '$' || *p == '`' || *p == '\n' || *p == '(' || *p == ')' ||
          *p == '*' || *p == '?') {
        return true;
      }
    }
  }
  return false;
}

int mwm_tokenize_argv(const char *cmd, char *storage_buf, size_t storage_cap,
                      char **argv_out, int max_args) {
  if (!cmd || !storage_buf || storage_cap < 2 || !argv_out || max_args < 2) {
    return -1;
  }
  int argc = 0;
  size_t s_off = 0;
  const char *p = cmd;

  while (*p) {
    while (*p && isspace((unsigned char)*p)) p++;
    if (!*p) break;
    if (argc >= max_args - 1) return -1;

    argv_out[argc] = storage_buf + s_off;
    bool in_sq = false;
    bool in_dq = false;
    while (*p) {
      if (!in_sq && !in_dq && isspace((unsigned char)*p)) break;
      if (*p == '\'' && !in_dq) {
        in_sq = !in_sq;
        p++;
        continue;
      }
      if (*p == '"' && !in_sq) {
        in_dq = !in_dq;
        p++;
        continue;
      }
      if (*p == '\\' && !in_sq) {
        p++;
        if (!*p) return -1;
      }
      if (s_off + 2 > storage_cap) return -1;
      storage_buf[s_off++] = *p++;
    }
    if (in_sq || in_dq) return -1;
    if (s_off + 1 > storage_cap) return -1;
    storage_buf[s_off++] = '\0';
    argc++;
  }
  argv_out[argc] = NULL;
  return argc;
}
