# WAYAUTH Module Audit (`wayauth/`)

Scope: `wayauth/src/{agent.c,context.c,policy.c,wayland_ui.c,wayland_ui.h}`, `wayauth/include/wayauth/{agent.h,context.h,json.h,policy.h,types.h,wayland_ui.h}`, `wayauth/include/zwlr-layer-shell-unstable-v1-client.h`, `wayauth/tests/{run_parser_tests.c,run_tests.c}`, `wayauth/Makefile` (audit only — no code modified).

## High

- **`wayauth/src/wayland_ui.c:126-187`** — 4× out-of-bounds SHM buffer write: `int stride = g_width * 4;` computes byte stride, then indexes `uint32_t *pixels` with `pixels[y * stride + x]`, advancing 16 bytes per pixel instead of 4 and overflowing the mmap'd buffer by 4× (immediate SIGSEGV).
  - **Fix:** Index `pixels[(size_t)y * (size_t)g_width + (size_t)x]`.
- **`wayauth/src/wayland_ui.c:488-489`, `498-499`, `503-504`** — Double-free on teardown: `zwlr_layer_surface_v1_destroy()`, `zwlr_output_management_v1_destroy()`, and `zwlr_layer_shell_v1_destroy()` already destroy the proxy via `WL_MARSHAL_FLAG_DESTROY` (`wayauth/include/zwlr-layer-shell-unstable-v1-client.h:535-536`, `861-862`), yet each is immediately followed by `wl_proxy_destroy(...)` on the freed proxy.
  - **Fix:** Remove the redundant `wl_proxy_destroy()` calls after generated `*_destroy()` wrappers.
- **`wayauth/include/zwlr-layer-shell-unstable-v1-client.h:533-573`, `643-652`; `wayauth/src/wayland_ui.c:421-426`** — Wire-incompatible custom `wlr-layer-shell` protocol: the bundled XML/header swaps `zwlr_layer_shell_v1` opcode 0 (`destroy` vs upstream `get_layer_surface`), reverses `(output, surface)` argument order instead of `(surface, output)`, and adds non-standard opcodes (`set_offset`, `set_monitor`), causing any real wlroots/Wayland compositor to disconnect `wayauth-agent` with a protocol error.
  - **Fix:** Regenerate from the upstream `wlr-layer-shell-unstable-v1.xml` protocol and pass `(g_layer_shell, g_surface, NULL, ...)` to `zwlr_layer_shell_v1_get_layer_surface()`.
- **`wayauth/src/agent.c:23`, `28`, `51-125`, `179-185`, `479-505`** — Broken Polkit D-Bus protocol & crash on error reply:
  1. Line `23` redefines `DBUS_BUS_SESSION` to `1` (which is `DBUS_BUS_SYSTEM` in `libdbus`), colliding with `<dbus/dbus.h>`.
  2. `dbus_register_agent()` (`85-121`) marshals `g_agent_dbus_path` inside the subject struct instead of subject kind `"unix-session"` + `{"session-id": ...}`, and `dbus_filter()` (`483-490`) expects six strings for `BeginAuthentication` instead of Polkit's `(sssa{ss}sa(sa{sv}))` signature.
  3. `dbus_send_error()` (`179-184`) calls `dbus_message_new_error(NULL, ...)` (invalid `reply_to` message) and then sends it via `dbus_connection_send_with_reply_and_block()`.
  - **Fix:** Remove `#define DBUS_BUS_SESSION 1`, connect to `DBUS_BUS_SYSTEM` for `org.freedesktop.PolicyKit1`, implement the real Polkit D-Bus signatures, and reply to the incoming `DBusMessage *` instead of `NULL`.
- **`wayauth/src/agent.c:288-291`, `331-347`; `wayauth/src/wayland_ui.c:299-308`** — Hardcoded identity & missing authentication: `wayauth_agent_begin_authentication()` ignores `identities`, hardcodes `username = "alice"` (`334`), and immediately sends `Success`/`Error` without verifying credentials or receiving UI input (`keyboard_handle_key()` only prints to `stderr`).
  - **Fix:** Parse Polkit `identities`, authenticate via `polkit-agent-helper-1`/PAM from interactive prompt input, and wire UI submit/cancel actions to `AuthenticationAgentResponse2` / `CancelAuthentication`.
- **`wayauth/src/context.c:281-295`, `327-366`** — Policy bypass in `wayauth_authorize()` Pass 2 & inverted numeric comparisons:
  1. Pass 2 (`327-334`) evaluates *every* rule regardless of `action->id`, allowing a rule written for one specific action (e.g. `"org.example.wayauth.login"`, `allowed: true`) to authorize *any* unrelated action ID whose `items` match.
  2. `match_gt()` (`286`) checks `item_value->data.num > ctx_num` (inverted) and `match_lt()` (`294`) checks `item_value->data.num < ctx_num` (inverted).
  - **Fix:** Restrict Pass 2 to explicit wildcard/catch-all rules (e.g. `strcmp(action->id, "*") == 0`), and flip `gt`/`lt` to `ctx_num > item_value->data.num` and `ctx_num < item_value->data.num`.
- **`wayauth/src/policy.c:248-249`** — Unchecked `calloc()` NULL dereference in `parse_object()`: `value_node` is passed to `parse_value(value_node)` without checking for allocation failure.
  - **Fix:** Check `if (!value_node) { wayauth_json_free(key_node); return false; }`.
- **`wayauth/src/policy.c:27`, `40-56`, `139-293`** — JSON parser correctness & DoS flaws:
  1. `parse_string()` (`42`) uses `strchr(p + 1, '"')`, breaking on escaped quotes (`\"`) and never decoding JSON escape sequences (`\\`, `\n`, `\uXXXX`).
  2. `parse_object()` (`229`) calls `parse_string()` without checking `*p == '"'`, scanning past arbitrary non-quote bytes until the next `"`.
  3. Recursive `parse_array()`/`parse_object()` have no nesting depth limit (stack-overflow DoS), use global non-reentrant `static const char *p` (`27`), and ignore `length` (`290`).
  - **Fix:** Thread a `Parser` state struct with `(p, end, depth)` and a nesting cap, require `*p == '"'` in `parse_string()`, and implement RFC 8259 escape decoding.

## Medium

- **`wayauth/src/policy.c:515-532`** — `wayauth_action_from_json()` drops non-string item values: for `TAG_NUMBER` and `TAG_BOOLEAN` it copies only `val_node->tag` and leaves `data.num = 0` / `data.is_boolean = false`, breaking `gt`/`lt` and boolean policy rules.
  - **Fix:** Deep-copy `data.num`, `data.is_boolean`, and any other supported JSON node fields.
- **`wayauth/src/policy.c:437-478`; `wayauth/src/context.c:345`** — `wayauth_action_from_json()` skips non-object elements in `"items"` (leaving zeroed `WayAuthMatchItem` slots with `key == NULL`), and `wayauth_authorize()` calls `strcmp(item->key, "action.id")` (`context.c:345`) without checking `item->key != NULL`, crashing on malformed policies.
  - **Fix:** Reject non-object items or items missing `key`/`op` in `wayauth_action_from_json()`, and guard `if (!item->key)` before `strcmp()`.
- **`wayauth/src/context.c:55-92`, `107`** — `read_file()` has no size cap and does not check `S_ISREG`; `wayauth_context_load()` does not check `dupstr(policy_path)` for NULL and leaks prior `ctx->actions`/`ctx->root`/`ctx->policy_path` if called more than once on the same context.
  - **Fix:** Validate `fstat()` `S_ISREG` + max file size, check `dupstr()` NULL, and reset existing context fields before reloading.
- **`wayauth/src/context.c:258-272`** — `match_in()` trims only leading spaces (`while (*token == ' ')`), leaving trailing spaces/tabs intact so `"alice , bob"` fails to match `"alice"`.
  - **Fix:** Trim both leading and trailing `isspace((unsigned char)...)` on each token.
- **`wayauth/src/agent.c:172`, `184`, `207`, `232`** — All four `dbus_connection_send_with_reply_and_block()` calls ignore and leak the returned `DBusMessage *` reply.
  - **Fix:** Store the returned `DBusMessage *reply` and call `if (reply) dbus_message_unref(reply);`.
- **`wayauth/src/agent.c:248-252`, `548-561`** — `wayauth_agent_init()` passes `session_subject` and `locale` to `strlen()` without NULL checks and ignores `malloc()` failures; `main()` sets `policy_path = argv[1]` before parsing flags (`548`), so `wayauth-agent --daemon` treats `"--daemon"` as the policy file path.
  - **Fix:** Validate non-NULL inputs and allocations in `wayauth_agent_init()`, and initialize `policy_path = NULL` before the `argv` loop in `main()`.
- **`wayauth/src/wayland_ui.c:245-253`, `379-469`** — Wayland lifecycle bugs:
  1. `destroy_shm_buffer()` computes `munmap` length from `g_width * g_height`, which can diverge on partial failure; error paths in `wayauth_ui_init_wlr()` (`380-458`) disconnect `g_display` without destroying/nulling `g_registry`, `g_compositor`, `g_shm`, `g_layer_shell`, or `g_layer_surface`.
  2. `wayauth_ui_init_wlr()` (`466-469`) runs a 50-iteration blocking `wl_display_dispatch()` + `usleep(10000)` loop, stalling the agent when no compositor events arrive.
  - **Fix:** Track `g_shm_size`, route all init failures through `wayauth_ui_teardown_wlr()`, and multiplex `wl_display_get_fd()` with D-Bus via `poll()`.
- **`wayauth/src/wayland_ui.c:299`** — Checks `key == 9` for Escape (X11 keycode); Wayland `wl_keyboard.key` delivers Linux evdev keycodes (`KEY_ESC == 1`), so `key == 9` actually matches the `'8'` key.
  - **Fix:** Include `<linux/input-event-codes.h>` and compare against `KEY_ESC` and `KEY_ENTER`.
- **`wayauth/Makefile:7-8`, `38-42`, `50-54`** — `CFLAGS` mixes link flags (`-L/usr/lib64 -ldbus-1 -lwayland-client`) into `-c` compile steps and hardcodes `/usr/include/dbus-1.0` + `/usr/lib64` instead of `pkg-config`; `clean` (`54`) deletes `include/*.h` and prebuilt binaries (`wayauth/libwayauth.a`, `wayauth/wayauth-agent`) are committed into the repository.
  - **Fix:** Use `pkg-config` for `dbus-1` and `wayland-client`, separate `CFLAGS` from `LDLIBS`, target only the generated header in `clean`, and remove committed binaries from git.

## Low / Warnings / Hygiene

- **`wayauth/include/wayauth/context.h:6-7`, `12-13`, `35`** — Duplicate `#include <stdint.h>` (`6-7`); declares unimplemented `wayauth_action_find()` (`35`); comments on `WayAuthResult` (`12-13`) inaccurately state `reason`/`error` are dynamically allocated.
- **`wayauth/src/wayland_ui.h:1-13` vs `wayauth/include/wayauth/wayland_ui.h:1-20`** — Duplicate header with identical include guard `WAYLAND_UI_H` and an incomplete API surface in `src/wayland_ui.h`.
- **`wayauth/src/agent.c:469`** — `SA_RESTART` on `SIGINT`/`SIGTERM` can prevent blocking syscalls from waking promptly on shutdown.
- **`wayauth/tests/run_tests.c:22`** — Prints `ctx->error`, which `wayauth_context_load()` never sets (passing `NULL` to `%s` on failure).
- **`wayauth/src/policy.c:348-351`** — `wayauth_check_version()` is an unimplemented stub that unconditionally returns `true`.
