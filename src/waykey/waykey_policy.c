/*
 * waykey_policy.c — Reentrant, depth-bounded JSON parser and Polkit client-side
 * risk-badge / pre-prompt guard engine for waykey.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "waykey_policy.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define WAYKEY_JSON_MAX_DEPTH 32
#define WAYKEY_JSON_MAX_BYTES (256U * 1024U)
#define WAYKEY_MAX_RULES      512U
#define WAYKEY_MAX_ITEMS      32U

typedef enum {
  WK_JSON_NULL = 0,
  WK_JSON_BOOL,
  WK_JSON_NUMBER,
  WK_JSON_STRING,
  WK_JSON_ARRAY,
  WK_JSON_OBJECT,
} WkJsonTag;

typedef struct WkJsonNode WkJsonNode;

typedef struct {
  char *key;
  WkJsonNode *val;
} WkJsonMember;

struct WkJsonNode {
  WkJsonTag tag;
  union {
    bool b;
    double num;
    char *str;
    struct {
      WkJsonNode **elems;
      size_t count;
    } arr;
    struct {
      WkJsonMember *members;
      size_t count;
    } obj;
  } v;
};

typedef struct {
  const char *src;
  size_t len;
  size_t pos;
  int depth;
} WkJsonParser;

static char *wk_strdup_len(const char *s, size_t len) {
  char *p = (char *)malloc(len + 1);
  if (!p) return NULL;
  if (len > 0) memcpy(p, s, len);
  p[len] = '\0';
  return p;
}

static char *wk_strdup(const char *s) {
  return s ? wk_strdup_len(s, strlen(s)) : NULL;
}

static void wk_json_free(WkJsonNode *node) {
  if (!node) return;
  switch (node->tag) {
    case WK_JSON_STRING:
      free(node->v.str);
      break;
    case WK_JSON_ARRAY:
      for (size_t i = 0; i < node->v.arr.count; i++) {
        wk_json_free(node->v.arr.elems[i]);
      }
      free(node->v.arr.elems);
      break;
    case WK_JSON_OBJECT:
      for (size_t i = 0; i < node->v.obj.count; i++) {
        free(node->v.obj.members[i].key);
        wk_json_free(node->v.obj.members[i].val);
      }
      free(node->v.obj.members);
      break;
    default:
      break;
  }
  free(node);
}

static void jp_skip_ws(WkJsonParser *jp) {
  while (jp->pos < jp->len && isspace((unsigned char)jp->src[jp->pos])) {
    jp->pos++;
  }
}

static bool jp_parse_value(WkJsonParser *jp, WkJsonNode **out);

static int wk_hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

static bool jp_parse_hex4(WkJsonParser *jp, uint32_t *out) {
  if (jp->pos + 4 > jp->len) return false;
  uint32_t v = 0;
  for (int i = 0; i < 4; i++) {
    int h = wk_hex_val(jp->src[jp->pos + (size_t)i]);
    if (h < 0) return false;
    v = (v << 4) | (uint32_t)h;
  }
  jp->pos += 4;
  *out = v;
  return true;
}

static bool jp_parse_string(WkJsonParser *jp, char **out_str) {
  if (jp->pos >= jp->len || jp->src[jp->pos] != '"') return false;
  jp->pos++; /* skip opening '"' */

  size_t cap = 32;
  size_t out_len = 0;
  char *buf = (char *)malloc(cap);
  if (!buf) return false;

  while (jp->pos < jp->len) {
    unsigned char c = (unsigned char)jp->src[jp->pos++];
    if (c == '"') {
      buf[out_len] = '\0';
      *out_str = buf;
      return true;
    }
    if (c < 0x20) {
      free(buf);
      return false; /* Unescaped control character */
    }
    char utf8[4];
    size_t utf8_len = 1;
    utf8[0] = (char)c;
    if (c == '\\') {
      if (jp->pos >= jp->len) {
        free(buf);
        return false;
      }
      char esc = jp->src[jp->pos++];
      switch (esc) {
        case '"':  utf8[0] = '"'; break;
        case '\\': utf8[0] = '\\'; break;
        case '/':  utf8[0] = '/'; break;
        case 'b':  utf8[0] = '\b'; break;
        case 'f':  utf8[0] = '\f'; break;
        case 'n':  utf8[0] = '\n'; break;
        case 'r':  utf8[0] = '\r'; break;
        case 't':  utf8[0] = '\t'; break;
        case 'u': {
          uint32_t cp = 0;
          if (!jp_parse_hex4(jp, &cp)) {
            free(buf);
            return false;
          }
          if (cp >= 0xD800U && cp <= 0xDBFFU) {
            if (jp->pos + 2 > jp->len || jp->src[jp->pos] != '\\' || jp->src[jp->pos + 1] != 'u') {
              free(buf);
              return false;
            }
            jp->pos += 2;
            uint32_t lo = 0;
            if (!jp_parse_hex4(jp, &lo) || lo < 0xDC00U || lo > 0xDFFFU) {
              free(buf);
              return false;
            }
            cp = 0x10000U + (((cp - 0xD800U) << 10) | (lo - 0xDC00U));
          } else if (cp >= 0xDC00U && cp <= 0xDFFFU) {
            free(buf);
            return false;
          }
          if (cp == 0) {
            free(buf);
            return false; /* Disallow embedded NUL in policy strings */
          } else if (cp <= 0x7FU) {
            utf8[0] = (char)cp;
            utf8_len = 1;
          } else if (cp <= 0x7FFU) {
            utf8[0] = (char)(0xC0U | (cp >> 6));
            utf8[1] = (char)(0x80U | (cp & 0x3FU));
            utf8_len = 2;
          } else if (cp <= 0xFFFFU) {
            utf8[0] = (char)(0xE0U | (cp >> 12));
            utf8[1] = (char)(0x80U | ((cp >> 6) & 0x3FU));
            utf8[2] = (char)(0x80U | (cp & 0x3FU));
            utf8_len = 3;
          } else {
            utf8[0] = (char)(0xF0U | (cp >> 18));
            utf8[1] = (char)(0x80U | ((cp >> 12) & 0x3FU));
            utf8[2] = (char)(0x80U | ((cp >> 6) & 0x3FU));
            utf8[3] = (char)(0x80U | (cp & 0x3FU));
            utf8_len = 4;
          }
          break;
        }
        default:
          free(buf);
          return false;
      }
    }
    if (out_len + utf8_len + 1 >= cap) {
      while (out_len + utf8_len + 1 >= cap) cap *= 2;
      char *nb = (char *)realloc(buf, cap);
      if (!nb) {
        free(buf);
        return false;
      }
      buf = nb;
    }
    memcpy(buf + out_len, utf8, utf8_len);
    out_len += utf8_len;
  }

  free(buf);
  return false; /* Unterminated string */
}

static bool jp_parse_number(WkJsonParser *jp, WkJsonNode **out) {
  size_t start = jp->pos;
  if (jp->pos < jp->len && jp->src[jp->pos] == '-') jp->pos++;
  if (jp->pos >= jp->len || !isdigit((unsigned char)jp->src[jp->pos])) return false;
  if (jp->src[jp->pos] == '0') {
    jp->pos++;
    if (jp->pos < jp->len && isdigit((unsigned char)jp->src[jp->pos])) return false;
  } else {
    while (jp->pos < jp->len && isdigit((unsigned char)jp->src[jp->pos])) jp->pos++;
  }
  if (jp->pos < jp->len && jp->src[jp->pos] == '.') {
    jp->pos++;
    if (jp->pos >= jp->len || !isdigit((unsigned char)jp->src[jp->pos])) return false;
    while (jp->pos < jp->len && isdigit((unsigned char)jp->src[jp->pos])) jp->pos++;
  }
  if (jp->pos < jp->len && (jp->src[jp->pos] == 'e' || jp->src[jp->pos] == 'E')) {
    jp->pos++;
    if (jp->pos < jp->len && (jp->src[jp->pos] == '+' || jp->src[jp->pos] == '-')) jp->pos++;
    if (jp->pos >= jp->len || !isdigit((unsigned char)jp->src[jp->pos])) return false;
    while (jp->pos < jp->len && isdigit((unsigned char)jp->src[jp->pos])) jp->pos++;
  }
  size_t nlen = jp->pos - start;
  if (nlen > 63) return false;
  char tmp[64];
  memcpy(tmp, jp->src + start, nlen);
  tmp[nlen] = '\0';
  char *endp = NULL;
  errno = 0;
  double val = strtod(tmp, &endp);
  if (!endp || *endp != '\0' || errno == ERANGE || !isfinite(val)) return false;

  WkJsonNode *node = (WkJsonNode *)calloc(1, sizeof(*node));
  if (!node) return false;
  node->tag = WK_JSON_NUMBER;
  node->v.num = val;
  *out = node;
  return true;
}

static bool jp_parse_array(WkJsonParser *jp, WkJsonNode **out) {
  if (jp->depth >= WAYKEY_JSON_MAX_DEPTH) return false;
  jp->depth++;
  jp->pos++; /* skip '[' */

  WkJsonNode *node = (WkJsonNode *)calloc(1, sizeof(*node));
  if (!node) {
    jp->depth--;
    return false;
  }
  node->tag = WK_JSON_ARRAY;

  jp_skip_ws(jp);
  if (jp->pos < jp->len && jp->src[jp->pos] == ']') {
    jp->pos++;
    jp->depth--;
    *out = node;
    return true;
  }

  size_t cap = 4;
  node->v.arr.elems = (WkJsonNode **)calloc(cap, sizeof(WkJsonNode *));
  if (!node->v.arr.elems) {
    wk_json_free(node);
    jp->depth--;
    return false;
  }

  while (true) {
    jp_skip_ws(jp);
    WkJsonNode *elem = NULL;
    if (!jp_parse_value(jp, &elem)) {
      wk_json_free(node);
      jp->depth--;
      return false;
    }
    if (node->v.arr.count >= cap) {
      cap *= 2;
      WkJsonNode **ne = (WkJsonNode **)realloc(node->v.arr.elems, cap * sizeof(WkJsonNode *));
      if (!ne) {
        wk_json_free(elem);
        wk_json_free(node);
        jp->depth--;
        return false;
      }
      node->v.arr.elems = ne;
    }
    node->v.arr.elems[node->v.arr.count++] = elem;

    jp_skip_ws(jp);
    if (jp->pos < jp->len && jp->src[jp->pos] == ']') {
      jp->pos++;
      jp->depth--;
      *out = node;
      return true;
    }
    if (jp->pos < jp->len && jp->src[jp->pos] == ',') {
      jp->pos++;
      continue;
    }
    wk_json_free(node);
    jp->depth--;
    return false;
  }
}

static bool jp_parse_object(WkJsonParser *jp, WkJsonNode **out) {
  if (jp->depth >= WAYKEY_JSON_MAX_DEPTH) return false;
  jp->depth++;
  jp->pos++; /* skip '{' */

  WkJsonNode *node = (WkJsonNode *)calloc(1, sizeof(*node));
  if (!node) {
    jp->depth--;
    return false;
  }
  node->tag = WK_JSON_OBJECT;

  jp_skip_ws(jp);
  if (jp->pos < jp->len && jp->src[jp->pos] == '}') {
    jp->pos++;
    jp->depth--;
    *out = node;
    return true;
  }

  size_t cap = 4;
  node->v.obj.members = (WkJsonMember *)calloc(cap, sizeof(WkJsonMember));
  if (!node->v.obj.members) {
    wk_json_free(node);
    jp->depth--;
    return false;
  }

  while (true) {
    jp_skip_ws(jp);
    char *key = NULL;
    if (!jp_parse_string(jp, &key)) {
      wk_json_free(node);
      jp->depth--;
      return false;
    }
    jp_skip_ws(jp);
    if (jp->pos >= jp->len || jp->src[jp->pos] != ':') {
      free(key);
      wk_json_free(node);
      jp->depth--;
      return false;
    }
    jp->pos++;
    jp_skip_ws(jp);
    WkJsonNode *val = NULL;
    if (!jp_parse_value(jp, &val)) {
      free(key);
      wk_json_free(node);
      jp->depth--;
      return false;
    }
    if (node->v.obj.count >= cap) {
      cap *= 2;
      WkJsonMember *nm = (WkJsonMember *)realloc(node->v.obj.members, cap * sizeof(WkJsonMember));
      if (!nm) {
        free(key);
        wk_json_free(val);
        wk_json_free(node);
        jp->depth--;
        return false;
      }
      node->v.obj.members = nm;
    }
    node->v.obj.members[node->v.obj.count].key = key;
    node->v.obj.members[node->v.obj.count].val = val;
    node->v.obj.count++;

    jp_skip_ws(jp);
    if (jp->pos < jp->len && jp->src[jp->pos] == '}') {
      jp->pos++;
      jp->depth--;
      *out = node;
      return true;
    }
    if (jp->pos < jp->len && jp->src[jp->pos] == ',') {
      jp->pos++;
      continue;
    }
    wk_json_free(node);
    jp->depth--;
    return false;
  }
}

static bool jp_parse_value(WkJsonParser *jp, WkJsonNode **out) {
  jp_skip_ws(jp);
  if (jp->pos >= jp->len) return false;
  char c = jp->src[jp->pos];
  if (c == '{') return jp_parse_object(jp, out);
  if (c == '[') return jp_parse_array(jp, out);
  if (c == '"') {
    char *s = NULL;
    if (!jp_parse_string(jp, &s)) return false;
    WkJsonNode *n = (WkJsonNode *)calloc(1, sizeof(*n));
    if (!n) {
      free(s);
      return false;
    }
    n->tag = WK_JSON_STRING;
    n->v.str = s;
    *out = n;
    return true;
  }
  if (c == '-' || isdigit((unsigned char)c)) {
    return jp_parse_number(jp, out);
  }
  if (jp->len - jp->pos >= 4 && memcmp(jp->src + jp->pos, "true", 4) == 0 &&
      (jp->pos + 4 == jp->len || !isalnum((unsigned char)jp->src[jp->pos + 4]))) {
    jp->pos += 4;
    WkJsonNode *n = (WkJsonNode *)calloc(1, sizeof(*n));
    if (!n) return false;
    n->tag = WK_JSON_BOOL;
    n->v.b = true;
    *out = n;
    return true;
  }
  if (jp->len - jp->pos >= 5 && memcmp(jp->src + jp->pos, "false", 5) == 0 &&
      (jp->pos + 5 == jp->len || !isalnum((unsigned char)jp->src[jp->pos + 5]))) {
    jp->pos += 5;
    WkJsonNode *n = (WkJsonNode *)calloc(1, sizeof(*n));
    if (!n) return false;
    n->tag = WK_JSON_BOOL;
    n->v.b = false;
    *out = n;
    return true;
  }
  if (jp->len - jp->pos >= 4 && memcmp(jp->src + jp->pos, "null", 4) == 0 &&
      (jp->pos + 4 == jp->len || !isalnum((unsigned char)jp->src[jp->pos + 4]))) {
    jp->pos += 4;
    WkJsonNode *n = (WkJsonNode *)calloc(1, sizeof(*n));
    if (!n) return false;
    n->tag = WK_JSON_NULL;
    *out = n;
    return true;
  }
  return false;
}

static WkJsonNode *wk_json_parse(const char *src, size_t len) {
  if (!src || len == 0 || len > WAYKEY_JSON_MAX_BYTES) return NULL;
  WkJsonParser jp = {.src = src, .len = len, .pos = 0, .depth = 0};
  WkJsonNode *root = NULL;
  if (!jp_parse_value(&jp, &root)) return NULL;
  jp_skip_ws(&jp);
  if (jp.pos != jp.len) {
    wk_json_free(root);
    return NULL;
  }
  return root;
}

static const WkJsonNode *wk_obj_get(const WkJsonNode *obj, const char *key) {
  if (!obj || obj->tag != WK_JSON_OBJECT || !key) return NULL;
  for (size_t i = 0; i < obj->v.obj.count; i++) {
    if (strcmp(obj->v.obj.members[i].key, key) == 0) {
      return obj->v.obj.members[i].val;
    }
  }
  return NULL;
}

/* ------------------------------------------------------------------ *
 * Policy Engine Structures & Evaluation
 * ------------------------------------------------------------------ */

typedef struct {
  char *key;
  char *op;
  char *val_str;
  double val_num;
  bool is_num;
} WaykeyRuleItem;

typedef struct {
  char *id;
  char *description;
  bool deny;
  bool audit;
  WaykeyRiskLevel risk;
  bool has_explicit_risk;
  WaykeyRuleItem *items;
  size_t n_items;
} WaykeyPolicyRule;

struct WaykeyPolicyEngine {
  WaykeyPolicyRule *rules;
  size_t n_rules;
};

static void free_rules(WaykeyPolicyEngine *eng) {
  if (!eng || !eng->rules) return;
  for (size_t i = 0; i < eng->n_rules; i++) {
    WaykeyPolicyRule *r = &eng->rules[i];
    free(r->id);
    free(r->description);
    for (size_t j = 0; j < r->n_items; j++) {
      free(r->items[j].key);
      free(r->items[j].op);
      free(r->items[j].val_str);
    }
    free(r->items);
  }
  free(eng->rules);
  eng->rules = NULL;
  eng->n_rules = 0;
}

WaykeyPolicyEngine *waykey_policy_new(void) {
  return (WaykeyPolicyEngine *)calloc(1, sizeof(WaykeyPolicyEngine));
}

void waykey_policy_free(WaykeyPolicyEngine *eng) {
  if (!eng) return;
  free_rules(eng);
  free(eng);
}

size_t waykey_policy_rule_count(const WaykeyPolicyEngine *eng) {
  return eng ? eng->n_rules : 0;
}

static bool valid_op(const char *op) {
  if (!op) return false;
  return strcmp(op, "equals") == 0 || strcmp(op, "neq") == 0 ||
         strcmp(op, "in") == 0 || strcmp(op, "contains") == 0 ||
         strcmp(op, "prefix") == 0 || strcmp(op, "gt") == 0 ||
         strcmp(op, "lt") == 0;
}

static bool parse_risk_str(const char *s, WaykeyRiskLevel *out) {
  if (!s || !out) return false;
  if (strcasecmp(s, "high") == 0 || strcasecmp(s, "critical") == 0) {
    *out = WAYKEY_RISK_HIGH;
    return true;
  }
  if (strcasecmp(s, "elevated") == 0 || strcasecmp(s, "medium") == 0) {
    *out = WAYKEY_RISK_ELEVATED;
    return true;
  }
  if (strcasecmp(s, "normal") == 0 || strcasecmp(s, "low") == 0) {
    *out = WAYKEY_RISK_NORMAL;
    return true;
  }
  return false;
}

bool waykey_policy_load_string(WaykeyPolicyEngine *eng, const char *json, size_t len,
                               char *err_out, size_t err_sz) {
  if (!eng || !json || len == 0) {
    if (err_out && err_sz) snprintf(err_out, err_sz, "Empty policy input");
    return false;
  }

  WkJsonNode *root = wk_json_parse(json, len);
  if (!root || root->tag != WK_JSON_OBJECT) {
    wk_json_free(root);
    if (err_out && err_sz) snprintf(err_out, err_sz, "Invalid JSON policy root");
    return false;
  }

  const WkJsonNode *actions = wk_obj_get(root, "actions");
  if (!actions || actions->tag != WK_JSON_ARRAY) {
    wk_json_free(root);
    if (err_out && err_sz) snprintf(err_out, err_sz, "Policy missing 'actions' array");
    return false;
  }
  if (actions->v.arr.count > WAYKEY_MAX_RULES) {
    wk_json_free(root);
    if (err_out && err_sz) snprintf(err_out, err_sz, "Too many policy rules");
    return false;
  }

  WaykeyPolicyEngine tmp = {0};
  if (actions->v.arr.count > 0) {
    tmp.rules = (WaykeyPolicyRule *)calloc(actions->v.arr.count, sizeof(WaykeyPolicyRule));
    if (!tmp.rules) {
      wk_json_free(root);
      return false;
    }
    tmp.n_rules = actions->v.arr.count;
  }

  for (size_t i = 0; i < actions->v.arr.count; i++) {
    const WkJsonNode *an = actions->v.arr.elems[i];
    if (!an || an->tag != WK_JSON_OBJECT) {
      free_rules(&tmp);
      wk_json_free(root);
      if (err_out && err_sz) snprintf(err_out, err_sz, "Action %zu is not an object", i);
      return false;
    }
    const WkJsonNode *id_n = wk_obj_get(an, "id");
    if (!id_n || id_n->tag != WK_JSON_STRING || !id_n->v.str[0]) {
      free_rules(&tmp);
      wk_json_free(root);
      if (err_out && err_sz) snprintf(err_out, err_sz, "Action %zu missing string 'id'", i);
      return false;
    }

    WaykeyPolicyRule *r = &tmp.rules[i];
    r->id = wk_strdup(id_n->v.str);
    const WkJsonNode *desc_n = wk_obj_get(an, "description");
    r->description = wk_strdup((desc_n && desc_n->tag == WK_JSON_STRING) ? desc_n->v.str : "");
    if (!r->id || !r->description) {
      free_rules(&tmp);
      wk_json_free(root);
      if (err_out && err_sz) snprintf(err_out, err_sz, "Out of memory");
      return false;
    }

    /* Support both waykey ("deny": true) and legacy wayauth ("allowed": false); fail closed on wrong type */
    const WkJsonNode *deny_n = wk_obj_get(an, "deny");
    const WkJsonNode *allowed_n = wk_obj_get(an, "allowed");
    if (deny_n) {
      if (deny_n->tag != WK_JSON_BOOL) {
        if (err_out && err_sz) snprintf(err_out, err_sz, "Action %s 'deny' must be boolean", r->id);
        free_rules(&tmp);
        wk_json_free(root);
        return false;
      }
      r->deny = deny_n->v.b;
    } else if (allowed_n) {
      if (allowed_n->tag != WK_JSON_BOOL) {
        if (err_out && err_sz) snprintf(err_out, err_sz, "Action %s 'allowed' must be boolean", r->id);
        free_rules(&tmp);
        wk_json_free(root);
        return false;
      }
      r->deny = !allowed_n->v.b;
    } else {
      r->deny = false;
    }

    const WkJsonNode *audit_n = wk_obj_get(an, "audit");
    if (audit_n) {
      if (audit_n->tag != WK_JSON_BOOL) {
        if (err_out && err_sz) snprintf(err_out, err_sz, "Action %s 'audit' must be boolean", r->id);
        free_rules(&tmp);
        wk_json_free(root);
        return false;
      }
      r->audit = audit_n->v.b;
    }

    const WkJsonNode *risk_n = wk_obj_get(an, "risk");
    if (risk_n) {
      if (risk_n->tag != WK_JSON_STRING || !parse_risk_str(risk_n->v.str, &r->risk)) {
        if (err_out && err_sz) snprintf(err_out, err_sz, "Action %s has invalid 'risk'", r->id);
        free_rules(&tmp);
        wk_json_free(root);
        return false;
      }
      r->has_explicit_risk = true;
    } else {
      r->risk = waykey_policy_default_risk(r->id);
    }

    const WkJsonNode *items_n = wk_obj_get(an, "items");
    if (items_n) {
      if (items_n->tag != WK_JSON_ARRAY) {
        if (err_out && err_sz) snprintf(err_out, err_sz, "Action %s 'items' must be an array", r->id);
        free_rules(&tmp);
        wk_json_free(root);
        return false;
      }
      if (items_n->v.arr.count > WAYKEY_MAX_ITEMS) {
        if (err_out && err_sz) snprintf(err_out, err_sz, "Action %zu has too many items", i);
        free_rules(&tmp);
        wk_json_free(root);
        return false;
      }
      if (items_n->v.arr.count > 0) {
        r->items = (WaykeyRuleItem *)calloc(items_n->v.arr.count, sizeof(WaykeyRuleItem));
        if (!r->items) {
          free_rules(&tmp);
          wk_json_free(root);
          return false;
        }
        r->n_items = items_n->v.arr.count;

        for (size_t j = 0; j < items_n->v.arr.count; j++) {
          const WkJsonNode *in = items_n->v.arr.elems[j];
          const WkJsonNode *kn = (in && in->tag == WK_JSON_OBJECT) ? wk_obj_get(in, "key") : NULL;
          const WkJsonNode *on = (in && in->tag == WK_JSON_OBJECT) ? wk_obj_get(in, "op") : NULL;
          const WkJsonNode *vn = (in && in->tag == WK_JSON_OBJECT) ? wk_obj_get(in, "value") : NULL;
          if (!kn || kn->tag != WK_JSON_STRING || !kn->v.str[0] ||
              !on || on->tag != WK_JSON_STRING || !valid_op(on->v.str) ||
              !vn || vn->tag == WK_JSON_ARRAY || vn->tag == WK_JSON_OBJECT) {
            if (err_out && err_sz) {
              snprintf(err_out, err_sz, "Invalid match item %zu in action %s", j, r->id);
            }
            free_rules(&tmp);
            wk_json_free(root);
            return false;
          }
          if ((strcmp(on->v.str, "gt") == 0 || strcmp(on->v.str, "lt") == 0) &&
              vn->tag != WK_JSON_NUMBER) {
            if (err_out && err_sz) {
              snprintf(err_out, err_sz, "Numeric op '%s' requires numeric value", on->v.str);
            }
            free_rules(&tmp);
            wk_json_free(root);
            return false;
          }
          r->items[j].key = wk_strdup(kn->v.str);
          r->items[j].op = wk_strdup(on->v.str);
          if (vn->tag == WK_JSON_STRING) {
            r->items[j].val_str = wk_strdup(vn->v.str);
          } else if (vn->tag == WK_JSON_NUMBER) {
            char nbuf[64];
            snprintf(nbuf, sizeof(nbuf), "%g", vn->v.num);
            r->items[j].val_str = wk_strdup(nbuf);
            r->items[j].val_num = vn->v.num;
            r->items[j].is_num = true;
          } else if (vn->tag == WK_JSON_BOOL) {
            r->items[j].val_str = wk_strdup(vn->v.b ? "true" : "false");
          } else {
            r->items[j].val_str = wk_strdup("null");
          }
          if (!r->items[j].key || !r->items[j].op || !r->items[j].val_str) {
            if (err_out && err_sz) snprintf(err_out, err_sz, "Out of memory");
            free_rules(&tmp);
            wk_json_free(root);
            return false;
          }
        }
      }
    }
  }

  wk_json_free(root);
  free_rules(eng);
  eng->rules = tmp.rules;
  eng->n_rules = tmp.n_rules;
  return true;
}

bool waykey_policy_load_file(WaykeyPolicyEngine *eng, const char *path,
                             char *err_out, size_t err_sz) {
  if (!eng || !path) return false;
  FILE *fp = fopen(path, "rb");
  if (!fp) {
    if (err_out && err_sz) snprintf(err_out, err_sz, "Cannot open %s: %s", path, strerror(errno));
    return false;
  }
  struct stat pst;
  if (fstat(fileno(fp), &pst) != 0 || !S_ISREG(pst.st_mode)) {
    fclose(fp);
    if (err_out && err_sz) snprintf(err_out, err_sz, "%s is not a regular file", path);
    return false;
  }
  if (fseek(fp, 0, SEEK_END) != 0) {
    fclose(fp);
    return false;
  }
  long sz = ftell(fp);
  if (sz <= 0 || (size_t)sz > WAYKEY_JSON_MAX_BYTES) {
    fclose(fp);
    if (err_out && err_sz) snprintf(err_out, err_sz, "Policy file invalid size");
    return false;
  }
  if (fseek(fp, 0, SEEK_SET) != 0) {
    fclose(fp);
    return false;
  }
  char *buf = (char *)malloc((size_t)sz + 1);
  if (!buf) {
    fclose(fp);
    return false;
  }
  size_t nread = fread(buf, 1, (size_t)sz, fp);
  fclose(fp);
  if (nread != (size_t)sz) {
    free(buf);
    return false;
  }
  buf[nread] = '\0';
  bool ok = waykey_policy_load_string(eng, buf, nread, err_out, err_sz);
  free(buf);
  return ok;
}

WaykeyRiskLevel waykey_policy_default_risk(const char *action_id) {
  if (!action_id || !action_id[0]) return WAYKEY_RISK_NORMAL;

  static const char *const high_patterns[] = {
      "org.freedesktop.policykit.exec",
      "org.freedesktop.udisks2.modify-device",
      "org.freedesktop.udisks2.encrypted-unlock-system",
      "org.freedesktop.systemd1.manage-unit-files",
      "org.freedesktop.accounts.user-administration",
      "org.freedesktop.fwupd.",
      "org.freedesktop.packagekit.package-install",
      "org.freedesktop.packagekit.system-update",
      NULL,
  };
  for (int i = 0; high_patterns[i]; i++) {
    if (strstr(action_id, high_patterns[i]) != NULL) return WAYKEY_RISK_HIGH;
  }

  static const char *const elev_patterns[] = {
      "org.freedesktop.systemd1.",
      "org.freedesktop.NetworkManager.",
      "org.freedesktop.udisks2.",
      "org.freedesktop.login1.",
      "org.freedesktop.timedate1.",
      NULL,
  };
  for (int i = 0; elev_patterns[i]; i++) {
    if (strstr(action_id, elev_patterns[i]) != NULL) return WAYKEY_RISK_ELEVATED;
  }
  return WAYKEY_RISK_NORMAL;
}

const char *waykey_risk_label(WaykeyRiskLevel risk) {
  switch (risk) {
    case WAYKEY_RISK_HIGH:     return "HIGH RISK";
    case WAYKEY_RISK_ELEVATED: return "ELEVATED";
    default:                   return "STANDARD";
  }
}

static const char *query_value_for_key(const WaykeyPolicyQuery *q, const char *key) {
  if (!q || !key) return NULL;
  if (strcmp(key, "action.id") == 0) return q->action_id ? q->action_id : "";
  if (strcmp(key, "session.type") == 0) return q->session_type ? q->session_type : "";
  if (strcmp(key, "user.name") == 0) return q->username ? q->username : "";
  if (strcmp(key, "seat") == 0) return q->seat ? q->seat : "seat0";
  if (strcmp(key, "desktop") == 0) return q->desktop ? q->desktop : "";
  if (strcmp(key, "caller.exe") == 0) return q->caller_exe ? q->caller_exe : "";
  if (strcmp(key, "caller.sandboxed") == 0) return q->caller_sandboxed ? "true" : "false";
  return NULL;
}

static bool match_rule_item(const WaykeyRuleItem *it, const char *ctx_val) {
  if (!it || !it->op || !ctx_val) return false;
  const char *v = it->val_str ? it->val_str : "";
  if (strcmp(it->op, "equals") == 0) return strcmp(v, ctx_val) == 0;
  if (strcmp(it->op, "neq") == 0) return strcmp(v, ctx_val) != 0;
  if (strcmp(it->op, "contains") == 0) return strstr(ctx_val, v) != NULL;
  if (strcmp(it->op, "prefix") == 0) return strncmp(ctx_val, v, strlen(v)) == 0;
  if (strcmp(it->op, "in") == 0) {
    char copy[512];
    snprintf(copy, sizeof(copy), "%s", v);
    char *saveptr = NULL;
    char *tok = strtok_r(copy, ",", &saveptr);
    while (tok) {
      while (*tok == ' ' || *tok == '\t') tok++;
      size_t tl = strlen(tok);
      while (tl > 0 && (tok[tl - 1] == ' ' || tok[tl - 1] == '\t')) tok[--tl] = '\0';
      if (strcmp(tok, ctx_val) == 0) return true;
      tok = strtok_r(NULL, ",", &saveptr);
    }
    return false;
  }
  if ((strcmp(it->op, "gt") == 0 || strcmp(it->op, "lt") == 0) && it->is_num) {
    char *endp = NULL;
    double n = strtod(ctx_val, &endp);
    if (!endp || endp == ctx_val || *endp != '\0' || !isfinite(n)) return false;
    return strcmp(it->op, "gt") == 0 ? (n > it->val_num) : (n < it->val_num);
  }
  return false;
}

WaykeyPolicyVerdict waykey_policy_evaluate(const WaykeyPolicyEngine *eng,
                                           const WaykeyPolicyQuery *q) {
  WaykeyPolicyVerdict v;
  memset(&v, 0, sizeof(v));
  v.decision = WAYKEY_POLICY_PROMPT;
  v.risk = waykey_policy_default_risk(q ? q->action_id : NULL);

  if (!q) return v;

  /* Default safety guard: deny privileged Polkit prompts originating from msandbox */
  if (q->caller_sandboxed) {
    v.decision = WAYKEY_POLICY_DENY;
    v.risk = WAYKEY_RISK_HIGH;
    v.audit = true;
    snprintf(v.reason, sizeof(v.reason), "Blocked privileged request from sandboxed workspace");
    return v;
  }

  if (!eng || eng->n_rules == 0) return v;

  /* Pass 1: exact action ID match; Pass 2: prefix wildcard ('foo.*') or catch-all '*' */
  for (int pass = 1; pass <= 2; pass++) {
    for (size_t i = 0; i < eng->n_rules; i++) {
      const WaykeyPolicyRule *r = &eng->rules[i];
      if (!r->id || !q->action_id) continue;
      if (pass == 1) {
        if (strcmp(r->id, q->action_id) != 0) continue;
      } else {
        size_t rlen = strlen(r->id);
        if (strcmp(r->id, "*") == 0) {
          /* catch-all match */
        } else if (rlen > 1 && r->id[rlen - 1] == '*') {
          if (strncmp(q->action_id, r->id, rlen - 1) != 0) continue;
        } else {
          continue;
        }
      }

      bool all_match = true;
      for (size_t j = 0; j < r->n_items; j++) {
        const char *cv = query_value_for_key(q, r->items[j].key);
        if (!cv || !match_rule_item(&r->items[j], cv)) {
          all_match = false;
          break;
        }
      }
      if (all_match) {
        v.decision = r->deny ? WAYKEY_POLICY_DENY : WAYKEY_POLICY_PROMPT;
        v.risk = r->has_explicit_risk ? r->risk : waykey_policy_default_risk(q->action_id);
        v.audit = r->audit || r->deny || (v.risk == WAYKEY_RISK_HIGH);
        if (r->description && r->description[0]) {
          snprintf(v.reason, sizeof(v.reason), "%s", r->description);
        }
        return v;
      }
    }
  }

  return v;
}
