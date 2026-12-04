#ifndef MWM_LAYOUT_H
#define MWM_LAYOUT_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  MWM_LAYOUT_DWINDLE = 0,
  MWM_LAYOUT_FIBONACCI = 1,
  MWM_LAYOUT_MASTER = 2,
  MWM_LAYOUT_CENTERED_MASTER = 3,
  MWM_LAYOUT_COLUMNS = 4,
  MWM_LAYOUT_MONOCLE = 5,
  MWM_LAYOUT_FLOAT = 6,
} MwmLayoutKind;

typedef struct {
  int x;
  int y;
  int w;
  int h;
  bool visible;
} MwmRect;

typedef struct {
  int area_x;
  int area_y;
  int area_w;
  int area_h;
  int gaps_in;
  int gaps_out;
  bool smart_gaps;
  bool monocle_fullscreen;
  double master_ratio;
  double spiral_ratio;
  MwmLayoutKind layout;
  int focused_idx;
} MwmLayoutSpec;

/* Parse and format layout mode tokens */
MwmLayoutKind mwm_layout_parse(const char *name);
const char *mwm_layout_name(MwmLayoutKind kind);

/* Pure-C11 geometry solver for all 7 layouts; returns number of solved rects or -1 on error */
int mwm_layout_solve(const MwmLayoutSpec *spec, int count, MwmRect *out_rects);

/* Bounded atomic transaction deadline coalescing (eliminates close/spawn tearing without stalling).
 * Returns true if transaction should remain active with *out_remaining_ms > 0, or false if the
 * hard cap has elapsed and the caller must commit immediately. */
bool mwm_tx_coalesce_deadline(bool already_active, long long prev_start_ms,
                              long long now_ms, long long single_ms,
                              long long extend_ms, long long max_cap_ms,
                              long long *out_start_ms, long long *out_deadline_ms,
                              int *out_remaining_ms);

#ifdef __cplusplus
}
#endif

#endif /* MWM_LAYOUT_H */
