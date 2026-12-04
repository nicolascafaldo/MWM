/*
 * waykey_ui.h — Shared ModernWM Dark Ash zwlr-layer-shell-v1 overlay UI for
 * both Polkit privilege prompts and Keyring unlock prompts.
 */
#ifndef WAYKEY_UI_H
#define WAYKEY_UI_H

#include "waykey_policy.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WAYKEY_UI_MAX_IDENTITIES 8

typedef enum {
  WAYKEY_UI_MODE_POLKIT = 0,
  WAYKEY_UI_MODE_KEYRING = 1,
} WaykeyUiMode;

typedef enum {
  WAYKEY_UI_EVENT_NONE = 0,
  WAYKEY_UI_EVENT_SUBMIT = 1,
  WAYKEY_UI_EVENT_CANCEL = 2,
  WAYKEY_UI_EVENT_IDENTITY_CHANGED = 3,
} WaykeyUiEventType;

typedef struct {
  WaykeyUiMode mode;
  WaykeyRiskLevel risk;
  char title[160];
  char message[512];
  char action_id[256];
  char caller_info[384];
  char prompt_label[160];
  char info_banner[256];
  char error_banner[256];
  bool echo_input;
  bool waiting_input; /* false during non-interactive touch/fingerprint wait */
  bool verifying;
  char identities[WAYKEY_UI_MAX_IDENTITIES][64];
  int identity_count;
  int selected_identity;
} WaykeyUiSpec;

typedef struct WaykeyUi WaykeyUi;

WaykeyUi *waykey_ui_open(const WaykeyUiSpec *spec);
void waykey_ui_close(WaykeyUi *ui);

/* Live state updates (e.g. PAM prompt changes, fingerprint instructions, retry errors). */
void waykey_ui_set_prompt(WaykeyUi *ui, const char *prompt_label, bool echo_input, bool waiting_input);
void waykey_ui_set_info(WaykeyUi *ui, const char *info_msg);
void waykey_ui_set_error(WaykeyUi *ui, const char *err_msg);
void waykey_ui_set_verifying(WaykeyUi *ui, bool verifying);

/* Event loop integration (non-blocking). */
int waykey_ui_get_fd(const WaykeyUi *ui);
bool waykey_ui_flush(WaykeyUi *ui);
bool waykey_ui_dispatch(WaykeyUi *ui);

/*
 * Poll latest user action. On WAYKEY_UI_EVENT_SUBMIT, copies password into
 * out_secret (NUL-terminated) and immediately wipes the UI's internal buffer.
 */
WaykeyUiEventType waykey_ui_take_event(WaykeyUi *ui,
                                       char *out_secret,
                                       size_t out_secret_sz,
                                       int *out_selected_identity);

#endif /* WAYKEY_UI_H */
