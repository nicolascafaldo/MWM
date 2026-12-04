#ifndef MWM_MPRIS_H
#define MWM_MPRIS_H

#include "modernwm-common.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  MWM_MPRIS_PLAY_PAUSE = 0,
  MWM_MPRIS_NEXT,
  MWM_MPRIS_PREVIOUS,
  MWM_MPRIS_STOP,
} MwmMprisAction;

/* Parse action string ("play-pause", "next", "prev", "previous", "stop") */
bool mwm_mpris_parse_action(const char *str, MwmMprisAction *out);
const char *mwm_mpris_method_name(MwmMprisAction action);

/* Send MPRIS2 command directly over user session sd-bus (replaces playerctl with zero forks) */
MwmErr mwm_mpris_send(MwmMprisAction action, char *out_player, size_t player_cap);

/* Query active MPRIS2 player status and formatted track title ("Artist - Title" or "Title"). */
MwmErr mwm_mpris_get_status(char *out_title, size_t title_cap, bool *out_playing);

#ifdef __cplusplus
}
#endif

#endif /* MWM_MPRIS_H */
