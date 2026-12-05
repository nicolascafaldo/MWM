#ifndef MWM_ERROR_H
#define MWM_ERROR_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  MWM_OK = 0,
  MWM_ERR_INVALID_ARG = -1,
  MWM_ERR_BOUNDS = -2,
  MWM_ERR_PARSE = -3,
  MWM_ERR_IO = -4,
  MWM_ERR_PERM = -5,
  MWM_ERR_NOMEM = -6,
  MWM_ERR_NOT_FOUND = -7,
  MWM_ERR_BUSY = -8,
  MWM_ERR_UNSUPPORTED = -9,
  MWM_ERR_SANDBOX = -10,
  MWM_ERR_AUTH = -11,
} MwmErr;

typedef struct {
  MwmErr code;
  int line;
  char msg[192];
} MwmDiag;

static inline const char *mwm_err_str(MwmErr err) {
  switch (err) {
    case MWM_OK:              return "ok";
    case MWM_ERR_INVALID_ARG: return "invalid-argument";
    case MWM_ERR_BOUNDS:      return "out-of-bounds";
    case MWM_ERR_PARSE:       return "parse-error";
    case MWM_ERR_IO:          return "io-error";
    case MWM_ERR_PERM:        return "permission-denied";
    case MWM_ERR_NOMEM:       return "out-of-memory";
    case MWM_ERR_NOT_FOUND:   return "not-found";
    case MWM_ERR_BUSY:        return "busy";
    case MWM_ERR_UNSUPPORTED: return "unsupported";
    case MWM_ERR_SANDBOX:     return "sandbox-violation";
    case MWM_ERR_AUTH:        return "auth-denied";
  }
  return "unknown-error";
}

#ifdef __cplusplus
}
#endif

#endif /* MWM_ERROR_H */
