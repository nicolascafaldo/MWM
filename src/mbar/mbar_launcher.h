#ifndef MBAR_LAUNCHER_MOD_H
#define MBAR_LAUNCHER_MOD_H

#include <stdbool.h>
#include <stddef.h>

#define MBAR_LAUNCHER_MAX_APPS 2048
#define MBAR_LAUNCHER_MAX_QUERY 128

typedef struct {
  char name[96];
  char exec[384];
  char generic[64];
  bool terminal;
  bool from_desktop;
} MbarLauncherEntry;

typedef struct {
  int idx;
  int score;
} MbarLauncherMatch;

typedef struct {
  MbarLauncherEntry entries[MBAR_LAUNCHER_MAX_APPS];
  int count;
  bool loaded;
} MbarLauncherIndex;

/* Scan XDG .desktop files (and optionally $PATH executables) with O(1) FNV-1a dedup */
void mbar_launcher_index_load(MbarLauncherIndex *idx, bool include_path);

/* Fuzzy-filter and rank entries into out[0..max_out-1]; returns match count */
int mbar_launcher_filter(const MbarLauncherIndex *idx, const char *query,
                         MbarLauncherMatch *out, int max_out);

/* Launch command detached: prefers compositor IPC (honoring msandbox), falls back to direct execvp() */
int mbar_launcher_launch(const char *command, bool in_terminal);

/* Launch explicit argv detached (for --run <cmd> [args...]) */
int mbar_launcher_launch_argv(const char *const *argv, int argc);

/* Interactive terminal / headless CLI mode (--launcher-cli, --list, --run, <query>) */
int mbar_launcher_run_cli(int argc, char **argv);

#endif /* MBAR_LAUNCHER_MOD_H */
