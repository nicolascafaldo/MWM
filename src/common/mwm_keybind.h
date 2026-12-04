#ifndef MWM_KEYBIND_H
#define MWM_KEYBIND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bit-compatible with wlroots WLR_MODIFIER_* flags */
#define MWM_MOD_SHIFT (1u << 0)
#define MWM_MOD_CTRL  (1u << 2)
#define MWM_MOD_ALT   (1u << 3)
#define MWM_MOD_LOGO  (1u << 6)
#define MWM_MOD_MASK  (MWM_MOD_SHIFT | MWM_MOD_CTRL | MWM_MOD_ALT | MWM_MOD_LOGO)

typedef struct {
  uint32_t mods;
  uint32_t sym;
  bool valid;
} MwmKeybindSpec;

/* Pure-C11 keybind parser & matcher (works with XKB keysym constants without linking libxkbcommon) */
bool mwm_keybind_parse(const char *raw, MwmKeybindSpec *out);
bool mwm_keybind_matches(uint32_t active_mods, uint32_t sym, const MwmKeybindSpec *spec);
bool mwm_keybind_format(const MwmKeybindSpec *spec, char *out, size_t cap);

/* Returns true if a parsed keybind is safe to register as a global compositor
 * shortcut (either has Alt/Ctrl/Super modifier, or is a dedicated non-typing
 * key such as F1..F35, Print, Pause, Menu, or XF86 media/hardware keys). */
bool mwm_keybind_is_safe_global(uint32_t mods, uint32_t sym);

/* Safe shell-free command tokenizer respecting single/double quotes and backslash escapes.
 * Populates argv_out[0..argc-1] pointing into storage_buf and NULL-terminates argv_out[argc].
 * Returns argc (>= 1) on success, 0 on empty input, or -1 on unclosed quote / overflow / bad args. */
int mwm_tokenize_argv(const char *cmd, char *storage_buf, size_t storage_cap,
                      char **argv_out, int max_args);

/* Returns true if a command string contains shell metacharacters (pipes, redirects, subshells, etc.)
 * that require /bin/sh rather than direct execvp(). */
bool mwm_cmd_needs_shell(const char *cmd);

#ifdef __cplusplus
}
#endif

#endif /* MWM_KEYBIND_H */
