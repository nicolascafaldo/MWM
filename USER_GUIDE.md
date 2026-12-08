# ModernWM User Guide

## Default Keybinds

- `Alt+Return` — Launch terminal
- `Alt+W` — Launch browser
- `Alt+E` — Launch file manager
- `Alt+D` — Launch application launcher (`modernwm-launcher`)
- `Alt+M` — Toggle system menu (`mmenu`)
- `Alt+T` — Open ModernWM Configuration (`mwm-config-cli`)
- `Alt+K` / `Alt+Shift+K` — Close / force-kill active window
- `Alt+G` — Cycle tiling layout (`dwindle`, `fibonacci`, `master`, `centered-master`, `columns`, `monocle`, `float`)
- `Alt+V` — Toggle active window floating
- `Alt+F` — Toggle fullscreen / monocle
- `Alt+1..9` / `Alt+Shift+1..9` — Switch workspace / move active window
- `Alt+Shift+S` — Cycle active workspace sandbox mode (`off` / `ephemeral` / `persistent`)
- `Super+L` — Lock session (`mlock`)
- `Alt+R` — Reload `~/.config/modernwm/modernwm.config`
- `Alt+Shift+Escape` — Exit ModernWM

## Sandboxed Workspaces (`msandbox`)

Press `Alt+Shift+S` to enable sandboxing on the active workspace, or configure per-workspace defaults in `~/.config/modernwm/modernwm.config` under `[sandbox]`:

```ini
[sandbox]
workspace_5 = "ephemeral"
workspace_6 = "persistent"
net = false
gpu = false
audio = true
clipboard = "isolated"
```

- **Ephemeral** (amber-gold border & `S:` bar badge): isolated user/mount/IPC/UTS (+ optional network) namespaces, Landlock filesystem allowlist, private vault `$HOME` & `/tmp` wiped automatically when the last window closes.
- **Persistent** (jade-emerald border & `S:` bar badge): same kernel isolation backed by a per-workspace persistent vault under `~/.local/state/modernwm/sandboxes/vaults/ws-N/`.

## Status Bar (`mbar`)

Toggle bar widgets in `~/.config/modernwm/modernwm.config` under `[status_bar]` (`show_workspaces`, `show_clock`, `show_volume`, `show_media`, ...), then reload with `Alt+R` (or `SIGUSR2`).

The media pill (`show_media = true`) follows the active MPRIS player and shows the current track:

- **Click** the pill — play / pause
- **Scroll up / down** over it — next / previous track
- **Middle-click** it — stop playback

## CLI Utilities

- `modernwm --outputs` / `modernwm --output-set DP-1 2560x1440@144 1.0`
- `modernwm --backlight +5%` / `modernwm --media play-pause`
- `modernwm --screenshot --region` (`mshot`)
- `modernwm --clip --list` (`mclip`)
- `modernwm --notify --send "Title" "Body"` (`mnotify`)
- `modernwm --sandbox --check` (`msandbox`)

## IPC Socket Authentication

The compositor IPC socket (`$XDG_RUNTIME_DIR/modernwm-ipc-<pid>.sock`, also in
`$MODERNWM_IPC_SOCK`) is authenticated per session. At startup the compositor
generates a random 128-bit token and writes it, mode `0600`, to a sibling file:
the socket path with `.sock` replaced by `.token` (e.g.
`$XDG_RUNTIME_DIR/modernwm-ipc-<pid>.token`). The token file is deleted when
the compositor exits. Set `MODERNWM_IPC_TOKEN_FILE` to point clients at a
different token file if needed; the compositor exports it to session processes
(it is imported into the D-Bus/systemd user environment alongside
`MODERNWM_IPC_SOCK`).

Every request must present the token as a prefix on the single request line:

```
MWM1 <token> <request>\n
```

Requests without a valid prefix are rejected (connection closed, nothing
dispatched). In-tree clients (`mbar`, `mmenu`, `mclip`, `mshot`,
`modernwm-launcher`, `mwm-config-cli`) read the token automatically and fail
closed if it cannot be read. External scripts that talk to the socket directly
must do the same, e.g.:

```python
import pathlib, socket
sock = "/run/user/1000/modernwm-ipc-12345.sock"  # $MODERNWM_IPC_SOCK
token = pathlib.Path(sock[:-5] + ".token").read_text().strip()
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sock)
s.sendall(f"MWM1 {token} get_workspaces\n".encode())
print(s.recv(65536).decode())
```

Note that IPC `exec` commands are argv-form only: commands containing shell
metacharacters (`|`, `;`, `&&`, `>`, `$()`, globs, …) are refused instead of
being run through `/bin/sh -c`. Quote arguments that contain spaces, as with
any argv syntax.
