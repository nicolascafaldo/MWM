#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "mwm_mpris.h"
#include "modernwm-common.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#ifdef MODERNWM_HAS_SYSTEMD
#include <systemd/sd-bus.h>
#endif

bool mwm_mpris_parse_action(const char *str, MwmMprisAction *out) {
  if (!str || !str[0] || !out) return false;
  if (strcasecmp(str, "play-pause") == 0 || strcasecmp(str, "toggle") == 0 ||
      strcasecmp(str, "playpause") == 0) {
    *out = MWM_MPRIS_PLAY_PAUSE;
    return true;
  }
  if (strcasecmp(str, "next") == 0) {
    *out = MWM_MPRIS_NEXT;
    return true;
  }
  if (strcasecmp(str, "previous") == 0 || strcasecmp(str, "prev") == 0) {
    *out = MWM_MPRIS_PREVIOUS;
    return true;
  }
  if (strcasecmp(str, "stop") == 0) {
    *out = MWM_MPRIS_STOP;
    return true;
  }
  return false;
}

const char *mwm_mpris_method_name(MwmMprisAction action) {
  switch (action) {
    case MWM_MPRIS_PLAY_PAUSE: return "PlayPause";
    case MWM_MPRIS_NEXT:       return "Next";
    case MWM_MPRIS_PREVIOUS:   return "Previous";
    case MWM_MPRIS_STOP:       return "Stop";
  }
  return "PlayPause";
}

#ifdef MODERNWM_HAS_SYSTEMD
static long long mpris_mono_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000LL);
}

/* Same-session spoofing defence (audit F6): any session-bus player can
 * claim to be the "Playing" player, so its title/artist must not smuggle
 * C0/C1 control bytes (ESC, OSC starters, ...) into the bar's renderer.
 * Strip controls in place; TAB becomes a space (word separator), and the
 * 2-byte UTF-8 forms of C1 controls (U+0080..U+009F, C2 80..C2 9F) are
 * dropped. Length only shrinks, so existing bounds are preserved. */
static void mpris_sanitize_inplace(char *s) {
  if (!s) return;
  size_t o = 0;
  for (size_t i = 0; s[i]; ) {
    unsigned char c = (unsigned char)s[i];
    if (c < 0x20u) {
      if (c == '\t') s[o++] = ' ';
      i++;
      continue;
    }
    if (c == 0x7Fu) {
      i++;
      continue;
    }
    if (c == 0xC2u && (unsigned char)s[i + 1] >= 0x80u &&
        (unsigned char)s[i + 1] <= 0x9Fu) {
      i += 2;
      continue;
    }
    s[o++] = s[i++];
  }
  s[o] = '\0';
}

static bool mpris_select_player(sd_bus *bus, char *chosen, size_t chosen_cap, bool *out_playing) {
  chosen[0] = '\0';
  if (out_playing) *out_playing = false;
  char **names = NULL;
  if (sd_bus_list_names(bus, &names, NULL) < 0 || !names) {
    return false;
  }

  const char *prefix = "org.mpris.MediaPlayer2.";
  size_t plen = strlen(prefix);
  const long long deadline_ms = mpris_mono_ms() + 200LL;
  for (char **it = names; *it != NULL; it++) {
    if (strncmp(*it, prefix, plen) == 0) {
      if (!chosen[0]) {
        modernwm_safe_copy(chosen, chosen_cap, *it);
      }
      long long rem_ms = deadline_ms - mpris_mono_ms();
      if (rem_ms <= 0) break;
      uint64_t call_us = (uint64_t)(rem_ms > 150LL ? 150LL : rem_ms) * 1000ULL;
      (void)sd_bus_set_method_call_timeout(bus, call_us);

      char *status = NULL;
      if (sd_bus_get_property_string(
              bus, *it, "/org/mpris/MediaPlayer2",
              "org.mpris.MediaPlayer2.Player", "PlaybackStatus",
              NULL, &status) >= 0 && status) {
        bool playing = (strcmp(status, "Playing") == 0);
        free(status);
        if (playing) {
          modernwm_safe_copy(chosen, chosen_cap, *it);
          if (out_playing) *out_playing = true;
          break;
        }
      }
    }
  }
  (void)sd_bus_set_method_call_timeout(bus, 150000ULL);
  for (char **it = names; *it != NULL; it++) free(*it);
  free(names);
  return chosen[0] != '\0';
}
#endif

MwmErr mwm_mpris_send(MwmMprisAction action, char *out_player, size_t player_cap) {
  if (out_player && player_cap > 0) out_player[0] = '\0';
#ifdef MODERNWM_HAS_SYSTEMD
  sd_bus *bus = NULL;
  if (sd_bus_open_user(&bus) < 0 || !bus) {
    return MWM_ERR_IO;
  }
  (void)sd_bus_set_method_call_timeout(bus, 150000ULL);
  char chosen[256] = {0};
  if (!mpris_select_player(bus, chosen, sizeof(chosen), NULL)) {
    sd_bus_unref(bus);
    return MWM_ERR_NOT_FOUND;
  }

  const char *prefix = "org.mpris.MediaPlayer2.";
  size_t plen = strlen(prefix);
  sd_bus_error err = SD_BUS_ERROR_NULL;
  int r = sd_bus_call_method(
      bus,
      chosen,
      "/org/mpris/MediaPlayer2",
      "org.mpris.MediaPlayer2.Player",
      mwm_mpris_method_name(action),
      &err,
      NULL,
      "");
  sd_bus_error_free(&err);
  sd_bus_unref(bus);
  if (r < 0) return MWM_ERR_IO;
  if (out_player && player_cap > 0) {
    modernwm_safe_copy(out_player, player_cap, chosen + plen);
  }
  return MWM_OK;
#else
  (void)action;
  return MWM_ERR_UNSUPPORTED;
#endif
}

MwmErr mwm_mpris_get_status(char *out_title, size_t title_cap, bool *out_playing) {
  if (out_title && title_cap > 0) out_title[0] = '\0';
  if (out_playing) *out_playing = false;
#ifdef MODERNWM_HAS_SYSTEMD
  sd_bus *bus = NULL;
  if (sd_bus_open_user(&bus) < 0 || !bus) {
    return MWM_ERR_IO;
  }
  (void)sd_bus_set_method_call_timeout(bus, 150000ULL);
  char chosen[256] = {0};
  bool playing = false;
  if (!mpris_select_player(bus, chosen, sizeof(chosen), &playing)) {
    sd_bus_unref(bus);
    return MWM_ERR_NOT_FOUND;
  }
  if (out_playing) *out_playing = playing;

  sd_bus_message *reply = NULL;
  char title[128] = {0};
  char artist[128] = {0};
  if (sd_bus_get_property(
          bus, chosen, "/org/mpris/MediaPlayer2",
          "org.mpris.MediaPlayer2.Player", "Metadata",
          NULL, &reply, "a{sv}") >= 0 && reply) {
    if (sd_bus_message_enter_container(reply, 'a', "{sv}") >= 0) {
      while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
        const char *key = NULL;
        if (sd_bus_message_read(reply, "s", &key) >= 0 && key) {
          if (strcmp(key, "xesam:title") == 0) {
            if (sd_bus_message_enter_container(reply, 'v', "s") >= 0) {
              const char *val = NULL;
              if (sd_bus_message_read(reply, "s", &val) >= 0 && val) {
                modernwm_safe_copy(title, sizeof(title), val);
                mpris_sanitize_inplace(title);
              }
              sd_bus_message_exit_container(reply);
            } else {
              sd_bus_message_skip(reply, "v");
            }
          } else if (strcmp(key, "xesam:artist") == 0) {
            if (sd_bus_message_enter_container(reply, 'v', "as") >= 0) {
              if (sd_bus_message_enter_container(reply, 'a', "s") >= 0) {
                const char *val = NULL;
                if (sd_bus_message_read(reply, "s", &val) > 0 && val) {
                  modernwm_safe_copy(artist, sizeof(artist), val);
                  mpris_sanitize_inplace(artist);
                }
                while (sd_bus_message_read(reply, "s", &val) > 0) {}
                sd_bus_message_exit_container(reply);
              }
              sd_bus_message_exit_container(reply);
            } else {
              sd_bus_message_skip(reply, "v");
            }
          } else {
            sd_bus_message_skip(reply, "v");
          }
        }
        sd_bus_message_exit_container(reply);
      }
      sd_bus_message_exit_container(reply);
    }
    sd_bus_message_unref(reply);
  }
  sd_bus_unref(bus);

  if (out_title && title_cap > 0) {
    if (artist[0] && title[0]) {
      snprintf(out_title, title_cap, "%s - %s", artist, title);
    } else if (title[0]) {
      modernwm_safe_copy(out_title, title_cap, title);
    } else {
      const char *prefix = "org.mpris.MediaPlayer2.";
      size_t plen = strlen(prefix);
      modernwm_safe_copy(out_title, title_cap, chosen + plen);
    }
  }
  return MWM_OK;
#else
  return MWM_ERR_UNSUPPORTED;
#endif
}
