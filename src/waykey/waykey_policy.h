/*
 * waykey_policy.h — Hardened client-side Polkit risk & guard policy engine
 * (evolved from wayauth's JSON policy parser/matcher with strict recursion,
 * escape handling, reentrancy, and non-bypassable Polkit guard semantics).
 */
#ifndef WAYKEY_POLICY_H
#define WAYKEY_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
  WAYKEY_RISK_NORMAL = 0,
  WAYKEY_RISK_ELEVATED = 1,
  WAYKEY_RISK_HIGH = 2,
} WaykeyRiskLevel;

typedef enum {
  WAYKEY_POLICY_PROMPT = 0, /* Proceed to real Polkit/PAM authentication prompt */
  WAYKEY_POLICY_DENY = 1,   /* Client-side pre-prompt deny (e.g. sandboxed or blocked action) */
} WaykeyPolicyAction;

typedef struct {
  WaykeyPolicyAction decision;
  WaykeyRiskLevel risk;
  bool audit;
  char reason[256];
} WaykeyPolicyVerdict;

typedef struct {
  const char *action_id;
  const char *session_type;
  const char *username;
  const char *seat;
  const char *desktop;
  const char *caller_exe;
  bool caller_sandboxed;
} WaykeyPolicyQuery;

typedef struct WaykeyPolicyEngine WaykeyPolicyEngine;

WaykeyPolicyEngine *waykey_policy_new(void);
void waykey_policy_free(WaykeyPolicyEngine *eng);

/* Load policy JSON from an in-memory buffer or file path. */
bool waykey_policy_load_string(WaykeyPolicyEngine *eng, const char *json, size_t len,
                               char *err_out, size_t err_sz);
bool waykey_policy_load_file(WaykeyPolicyEngine *eng, const char *path,
                             char *err_out, size_t err_sz);

/* Evaluate a Polkit request. Never returns an auth bypass; only PROMPT (+risk) or DENY. */
WaykeyPolicyVerdict waykey_policy_evaluate(const WaykeyPolicyEngine *eng,
                                           const WaykeyPolicyQuery *query);

/* Built-in heuristic risk classifier when no custom rule matches. */
WaykeyRiskLevel waykey_policy_default_risk(const char *action_id);
const char *waykey_risk_label(WaykeyRiskLevel risk);

size_t waykey_policy_rule_count(const WaykeyPolicyEngine *eng);

#endif /* WAYKEY_POLICY_H */
