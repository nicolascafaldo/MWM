#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "modernwm-common.h"
#include "modernwm-img.h"
#include "mwm_backlight.h"
#include "mwm_ipc_proto.h"
#include "mwm_keybind.h"
#include "mwm_layout.h"
#include "mwm_mpris.h"
#include "mwm_sandbox_policy.h"
#include "mbar_launcher.h"
#include "waykey_common.h"
#include "waykey_policy.h"
#include "waykey_vault.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static void rm_tree_fd(int dirfd, int depth) {
  if (dirfd < 0) return;
  if (depth > 16) { close(dirfd); return; }
  DIR *d = fdopendir(dirfd);
  if (!d) {
    close(dirfd);
    return;
  }
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
    struct stat st;
    if (fstatat(dirfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      int sub = openat(dirfd, de->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (sub >= 0) rm_tree_fd(sub, depth + 1);
      (void)unlinkat(dirfd, de->d_name, AT_REMOVEDIR);
    } else {
      (void)unlinkat(dirfd, de->d_name, 0);
    }
  }
  closedir(d);
}

static void cleanup_tmp_root(const char *path) {
  const char *tmp_base = getenv("TMPDIR");
  if (!tmp_base || tmp_base[0] != '/') tmp_base = "/tmp";
  size_t blen = strlen(tmp_base);
  if (!path || path[0] != '/' || strncmp(path, tmp_base, blen) != 0 ||
      strstr(path, "modernwm-test-") == NULL) return;
  int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd >= 0) rm_tree_fd(fd, 0);
  (void)rmdir(path);
}

static int g_tests_run = 0;
static int g_failures = 0;

#define CHECK(cond)                                                          \
  do {                                                                       \
    g_tests_run++;                                                           \
    if (!(cond)) {                                                           \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
      g_failures++;                                                          \
    }                                                                        \
  } while (0)

static void wr_le16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static bool write_bytes(const char *path, const void *buf, size_t len) {
  FILE *fp = fopen(path, "wb");
  if (!fp) return false;
  bool ok = (len == 0 || fwrite(buf, 1, len, fp) == len);
  if (fclose(fp) != 0) ok = false;
  return ok;
}

static void build_bmp_header(uint8_t hdr[54], uint32_t pix_off, uint32_t dib_sz,
                             int32_t w, int32_t h, uint16_t planes,
                             uint16_t bpp, uint32_t comp, uint32_t file_sz) {
  memset(hdr, 0, 54);
  hdr[0] = 'B';
  hdr[1] = 'M';
  wr_le32(hdr + 2, file_sz);
  wr_le32(hdr + 10, pix_off);
  wr_le32(hdr + 14, dib_sz);
  wr_le32(hdr + 18, (uint32_t)w);
  wr_le32(hdr + 22, (uint32_t)h);
  wr_le16(hdr + 26, planes);
  wr_le16(hdr + 28, bpp);
  wr_le32(hdr + 30, comp);
}

static void test_safe_copy(void) {
  char buf[8];
  memset(buf, 'X', sizeof(buf));
  modernwm_safe_copy(buf, sizeof(buf), "hello");
  CHECK(strcmp(buf, "hello") == 0);

  modernwm_safe_copy(buf, sizeof(buf), "1234567");
  CHECK(strcmp(buf, "1234567") == 0);

  modernwm_safe_copy(buf, sizeof(buf), "1234567890");
  CHECK(strcmp(buf, "1234567") == 0);

  modernwm_safe_copy(buf, sizeof(buf), NULL);
  CHECK(buf[0] == '\0');

  buf[0] = 'Z';
  modernwm_safe_copy(buf, 1, "abcdef");
  CHECK(buf[0] == '\0');

  buf[0] = 'Z';
  modernwm_safe_copy(buf, 0, "abcdef");
  CHECK(buf[0] == 'Z');
  modernwm_safe_copy(NULL, 8, "abcdef");

  /* Overlapping in-place shift */
  char ov[16] = "  hello world";
  modernwm_safe_copy(ov, sizeof(ov), ov + 2);
  CHECK(strcmp(ov, "hello world") == 0);
}

static void test_mkdir_and_atomic_write(const char *tmp_root) {
  CHECK(!modernwm_mkdir_p(NULL));
  CHECK(!modernwm_mkdir_p(""));
  CHECK(modernwm_mkdir_p("/"));

  char overlong[900];
  memset(overlong, 'a', sizeof(overlong) - 1);
  overlong[0] = '/';
  overlong[sizeof(overlong) - 1] = '\0';
  CHECK(!modernwm_mkdir_p(overlong));

  /* Exact 768-byte path equals sizeof(tmp) and must be rejected */
  char exact768[769];
  memset(exact768, 'b', 768);
  exact768[0] = '/';
  exact768[768] = '\0';
  CHECK(!modernwm_mkdir_p(exact768));

  char nested[512];
  snprintf(nested, sizeof(nested), "%s/a/b/c///", tmp_root);
  CHECK(modernwm_mkdir_p(nested));
  /* Idempotent re-call */
  CHECK(modernwm_mkdir_p(nested));

  /* File collision must return false */
  char file_path[512];
  snprintf(file_path, sizeof(file_path), "%s/blocker", tmp_root);
  CHECK(modernwm_write_file_atomic(file_path, "hello", 5));
  CHECK(!modernwm_mkdir_p(file_path));

  char under_file[512];
  snprintf(under_file, sizeof(under_file), "%s/blocker/sub", tmp_root);
  CHECK(!modernwm_mkdir_p(under_file));

  /* Overwrite atomically and read back */
  CHECK(modernwm_write_file_atomic(file_path, "updated-content", 15));
  FILE *fp = fopen(file_path, "rb");
  CHECK(fp != NULL);
  if (fp) {
    char rd[32] = {0};
    size_t n = fread(rd, 1, sizeof(rd) - 1, fp);
    fclose(fp);
    CHECK(n == 15 && strcmp(rd, "updated-content") == 0);
  }

  /* Empty atomic write (both "" and NULL with len=0) */
  CHECK(modernwm_write_file_atomic(file_path, "", 0));
  struct stat st;
  CHECK(stat(file_path, &st) == 0 && st.st_size == 0);
  CHECK(modernwm_write_file_atomic(file_path, NULL, 0));

  /* Invalid atomic write arguments */
  CHECK(!modernwm_write_file_atomic(NULL, "x", 1));
  CHECK(!modernwm_write_file_atomic("", "x", 1));
  CHECK(!modernwm_write_file_atomic(file_path, NULL, 4));

  /* Single path component > NAME_MAX (255) hits mkdir() ENAMETOOLONG (non-EEXIST) */
  char long_comp[512];
  int lc_n = snprintf(long_comp, sizeof(long_comp), "%s/", tmp_root);
  if (lc_n > 0 && (size_t)lc_n + 300 < sizeof(long_comp)) {
    memset(long_comp + lc_n, 'a', 300);
    long_comp[lc_n + 300] = '\0';
    CHECK(!modernwm_mkdir_p(long_comp));
  }

  /* Overlong destination path (>= 1024 with .tmp.<pid>) */
  char long_file[1030];
  memset(long_file, 'x', sizeof(long_file) - 1);
  long_file[0] = '/';
  long_file[sizeof(long_file) - 1] = '\0';
  CHECK(!modernwm_write_file_atomic(long_file, "abc", 3));

  /* Exact 1024-byte tmp_path inside valid nested dirs (tests nw >= sizeof(tmp_path)) */
  char deep_dir[1024];
  int dd_n = snprintf(deep_dir, sizeof(deep_dir), "%s", tmp_root);
  if (dd_n > 0 && (size_t)dd_n + 4u * 201u < sizeof(deep_dir)) {
    for (int lvl = 0; lvl < 4; lvl++) {
      size_t cur = strlen(deep_dir);
      deep_dir[cur] = '/';
      memset(deep_dir + cur + 1, 'd', 200);
      deep_dir[cur + 201] = '\0';
      CHECK(mkdir(deep_dir, 0755) == 0);
    }
  }
  int suf_len = snprintf(NULL, 0, ".tmp.%ld", (long)getpid());
  size_t need_path_len = 1024u - (size_t)suf_len;
  size_t base_len = strlen(deep_dir);
  if (need_path_len > base_len + 1 && need_path_len < sizeof(long_file)) {
    char exact_1024[1040];
    memcpy(exact_1024, deep_dir, base_len);
    exact_1024[base_len] = '/';
    size_t name_len = need_path_len - base_len - 1;
    memset(exact_1024 + base_len + 1, 'f', name_len);
    exact_1024[need_path_len] = '\0';
    CHECK(!modernwm_write_file_atomic(exact_1024, "abc", 3));
  }

  /* Atomic overwrite onto an existing directory must fail rename() & unlink temp */
  char dir_target[512];
  snprintf(dir_target, sizeof(dir_target), "%s/a/b/c", tmp_root);
  CHECK(!modernwm_write_file_atomic(dir_target, "abc", 3));

  char missing_dir_file[512];
  snprintf(missing_dir_file, sizeof(missing_dir_file), "%s/no-such-dir/out.cfg", tmp_root);
  CHECK(!modernwm_write_file_atomic(missing_dir_file, "abc", 3));
}

static void test_paths_and_xdg(void) {
  char saved_home[512] = "", saved_xcfg[512] = "", saved_xst[512] = "";
  const char *eh = getenv("HOME"), *ec = getenv("XDG_CONFIG_HOME"), *es = getenv("XDG_STATE_HOME");
  if (eh) modernwm_safe_copy(saved_home, sizeof(saved_home), eh);
  if (ec) modernwm_safe_copy(saved_xcfg, sizeof(saved_xcfg), ec);
  if (es) modernwm_safe_copy(saved_xst, sizeof(saved_xst), es);

  char out[256];
  setenv("HOME", "/home/tester", 1);
  unsetenv("XDG_CONFIG_HOME");
  unsetenv("XDG_STATE_HOME");

  modernwm_get_config_dir(out, sizeof(out));
  CHECK(strcmp(out, "/home/tester/.config/modernwm") == 0);
  modernwm_get_state_dir(out, sizeof(out));
  CHECK(strcmp(out, "/home/tester/.local/state/modernwm") == 0);
  modernwm_get_config_path(out, sizeof(out));
  CHECK(strcmp(out, "/home/tester/.config/modernwm/modernwm.config") == 0);

  /* Relative XDG_* paths must be ignored per XDG spec */
  setenv("XDG_CONFIG_HOME", "relative/cfg", 1);
  setenv("XDG_STATE_HOME", "relative/state", 1);
  modernwm_get_config_dir(out, sizeof(out));
  CHECK(strcmp(out, "/home/tester/.config/modernwm") == 0);
  modernwm_get_state_dir(out, sizeof(out));
  CHECK(strcmp(out, "/home/tester/.local/state/modernwm") == 0);

  /* Absolute XDG_* paths are honored */
  setenv("XDG_CONFIG_HOME", "/custom/cfg", 1);
  setenv("XDG_STATE_HOME", "/custom/state", 1);
  modernwm_get_config_dir(out, sizeof(out));
  CHECK(strcmp(out, "/custom/cfg/modernwm") == 0);
  modernwm_get_state_dir(out, sizeof(out));
  CHECK(strcmp(out, "/custom/state/modernwm") == 0);

  /* Unset and empty HOME resolve via getpwuid(getuid()) rather than world-writable /tmp */
  struct passwd *pw = getpwuid(getuid());
  const char *expected_home = (pw && pw->pw_dir && pw->pw_dir[0] == '/') ? pw->pw_dir : NULL;
  char exp_cfg[PATH_MAX], exp_state[PATH_MAX], exp_pic[PATH_MAX];
  if (expected_home) {
    snprintf(exp_cfg, sizeof(exp_cfg), "%s/.config/modernwm", expected_home);
    snprintf(exp_state, sizeof(exp_state), "%s/.local/state/modernwm", expected_home);
    snprintf(exp_pic, sizeof(exp_pic), "%s/pic.png", expected_home);
  }
  unsetenv("XDG_CONFIG_HOME");
  unsetenv("XDG_STATE_HOME");
  unsetenv("HOME");
  modernwm_get_config_dir(out, sizeof(out));
  CHECK(expected_home ? strcmp(out, exp_cfg) == 0 : out[0] == '\0');
  modernwm_get_state_dir(out, sizeof(out));
  CHECK(expected_home ? strcmp(out, exp_state) == 0 : out[0] == '\0');
  modernwm_expand_user_path("~/pic.png", out, sizeof(out));
  CHECK(expected_home ? strcmp(out, exp_pic) == 0 : strcmp(out, "~/pic.png") == 0);

  setenv("HOME", "", 1);
  modernwm_get_config_dir(out, sizeof(out));
  CHECK(expected_home ? strcmp(out, exp_cfg) == 0 : out[0] == '\0');
  modernwm_get_state_dir(out, sizeof(out));
  CHECK(expected_home ? strcmp(out, exp_state) == 0 : out[0] == '\0');
  modernwm_expand_user_path("~/pic.png", out, sizeof(out));
  CHECK(expected_home ? strcmp(out, exp_pic) == 0 : strcmp(out, "~/pic.png") == 0);

  setenv("HOME", "/home/tester", 1);
  modernwm_expand_user_path("~", out, sizeof(out));
  CHECK(strcmp(out, "/home/tester") == 0);
  modernwm_expand_user_path("~/wall.png", out, sizeof(out));
  CHECK(strcmp(out, "/home/tester/wall.png") == 0);
  modernwm_expand_user_path("~other/wall.png", out, sizeof(out));
  CHECK(strcmp(out, "~other/wall.png") == 0);
  modernwm_expand_user_path("$HOME", out, sizeof(out));
  CHECK(strcmp(out, "/home/tester") == 0);
  modernwm_expand_user_path("$HOME/wall.png", out, sizeof(out));
  CHECK(strcmp(out, "/home/tester/wall.png") == 0);
  modernwm_expand_user_path("$HOME2/wall.png", out, sizeof(out));
  CHECK(strcmp(out, "$HOME2/wall.png") == 0);
  modernwm_expand_user_path("/abs/path.png", out, sizeof(out));
  CHECK(strcmp(out, "/abs/path.png") == 0);
  modernwm_expand_user_path("", out, sizeof(out));
  CHECK(out[0] == '\0');
  modernwm_expand_user_path(NULL, out, sizeof(out));
  CHECK(out[0] == '\0');

  /* NULL/zero-cap safety */
  modernwm_get_config_dir(NULL, 16);
  modernwm_get_config_dir(out, 0);
  modernwm_get_state_dir(NULL, 16);
  modernwm_get_config_path(NULL, 16);
  modernwm_expand_user_path("~/x", NULL, 16);
  modernwm_expand_user_path("~/x", out, 0);

  if (saved_home[0]) setenv("HOME", saved_home, 1); else unsetenv("HOME");
  if (saved_xcfg[0]) setenv("XDG_CONFIG_HOME", saved_xcfg, 1); else unsetenv("XDG_CONFIG_HOME");
  if (saved_xst[0]) setenv("XDG_STATE_HOME", saved_xst, 1); else unsetenv("XDG_STATE_HOME");
}

static void test_hex_parsers(void) {
  uint8_t r = 0, g = 0, b = 0;
  /* Boundary hex characters: '0', '9', 'a', 'f', 'A', 'F' */
  CHECK(modernwm_parse_hex_rgb("#09afAF", &r, &g, &b));
  CHECK(r == 0x09u && g == 0xAFu && b == 0xAFu);

  CHECK(modernwm_parse_hex_rgb("  ff0080 \n", &r, &g, &b));
  CHECK(r == 0xFFu && g == 0x00u && b == 0x80u);

  CHECK(!modernwm_parse_hex_rgb("#12345", &r, &g, &b));
  CHECK(!modernwm_parse_hex_rgb("#1234567", &r, &g, &b));
  CHECK(!modernwm_parse_hex_rgb("#12345G", &r, &g, &b));
  CHECK(!modernwm_parse_hex_rgb("#123456xyz", &r, &g, &b));
  CHECK(!modernwm_parse_hex_rgb("", &r, &g, &b));
  CHECK(!modernwm_parse_hex_rgb(NULL, &r, &g, &b));
  CHECK(!modernwm_parse_hex_rgb("#112233", NULL, &g, &b));

  uint32_t argb = 0;
  CHECK(modernwm_parse_hex_argb("#09afAF", &argb));
  CHECK(argb == 0xFF09AFAFu);
  CHECK(modernwm_parse_hex_argb("80AABBCC", &argb));
  CHECK(argb == 0x80AABBCCu);
  CHECK(modernwm_parse_hex_argb(" #7f00ff00\t", &argb));
  CHECK(argb == 0x7F00FF00u);

  CHECK(!modernwm_parse_hex_argb("#12345", &argb));
  CHECK(!modernwm_parse_hex_argb("#1234567", &argb));
  CHECK(!modernwm_parse_hex_argb("#123456789", &argb));
  CHECK(!modernwm_parse_hex_argb("#1234567890", &argb));
  CHECK(!modernwm_parse_hex_argb("#1234567Z", &argb));
  CHECK(!modernwm_parse_hex_argb("#123456 trailing", &argb));
  CHECK(!modernwm_parse_hex_argb(NULL, &argb));
  CHECK(!modernwm_parse_hex_argb("#112233", NULL));
}

static void test_json_extractors(void) {
  char out[64];
  int iv = 0;

  const char *basic = "{\"command\" : \"set_wallpaper\" , \"path\" : \"/tmp/a\\\"b\\\\c\\n\" , \"index\" : 9}";
  CHECK(modernwm_json_extract_str(basic, "command", out, sizeof(out)));
  CHECK(strcmp(out, "set_wallpaper") == 0);
  CHECK(modernwm_json_extract_str(basic, "path", out, sizeof(out)));
  CHECK(strcmp(out, "/tmp/a\"b\\c\n") == 0);
  CHECK(modernwm_json_extract_int(basic, "index", &iv) && iv == 9);

  /* Leading stray closing brace must not make depth go negative */
  CHECK(modernwm_json_extract_str("}{\"k\":\"ok\"}", "k", out, sizeof(out)));
  CHECK(strcmp(out, "ok") == 0);

  /* Decoy key embedded inside an earlier string value */
  const char *decoy = "{\"note\":\"fake \\\"mode\\\": \\\"solid\\\"\",\"mode\":\"fit\"}";
  CHECK(modernwm_json_extract_str(decoy, "mode", out, sizeof(out)));
  CHECK(strcmp(out, "fit") == 0);

  /* Nested object key must not shadow top-level key */
  const char *nested = "{\"sub\":{\"mode\":\"solid\",\"index\":9},\"mode\":\"tile\",\"index\":-2}";
  CHECK(modernwm_json_extract_str(nested, "mode", out, sizeof(out)));
  CHECK(strcmp(out, "tile") == 0);
  CHECK(modernwm_json_extract_int(nested, "index", &iv) && iv == -2);

  /* Escape sequences \r \t \b \f */
  const char *esc = "{\"v\":\"a\\rb\\tc\\bd\\fe\"}";
  CHECK(modernwm_json_extract_str(esc, "v", out, sizeof(out)));
  CHECK(strcmp(out, "a\rb\tc\bd\fe") == 0);

  /* Buffer truncation on both plain and escaped characters still NUL-terminates safely */
  char tiny[4];
  CHECK(modernwm_json_extract_str("{\"k\":\"abcdef\"}", "k", tiny, sizeof(tiny)));
  CHECK(strcmp(tiny, "abc") == 0);
  CHECK(modernwm_json_extract_str("{\"k\":\"\\n\\n\\n\\n\"}", "k", tiny, sizeof(tiny)));
  CHECK(strcmp(tiny, "\n\n\n") == 0);

  /* Exact INT_MAX and INT_MIN boundaries */
  CHECK(modernwm_json_extract_int("{\"n\":2147483647}", "n", &iv) && iv == INT_MAX);
  CHECK(modernwm_json_extract_int("{\"n\":-2147483648}", "n", &iv) && iv == INT_MIN);
  CHECK(modernwm_json_extract_int("{\"n\":0}", "n", &iv) && iv == 0);

  /* Error & malformed JSON cases */
  CHECK(!modernwm_json_extract_str("{\"k\":\"unterminated", "k", out, sizeof(out)));
  CHECK(!modernwm_json_extract_str("{\"k\":\"bad\\", "k", out, sizeof(out)));
  CHECK(!modernwm_json_extract_str("{\"k\":123}", "k", out, sizeof(out)));
  CHECK(!modernwm_json_extract_str("{\"other\":\"v\"}", "k", out, sizeof(out)));
  CHECK(!modernwm_json_extract_str(NULL, "k", out, sizeof(out)));
  CHECK(!modernwm_json_extract_str("{\"k\":\"v\"}", NULL, out, sizeof(out)));
  CHECK(!modernwm_json_extract_str("{\"k\":\"v\"}", "", out, sizeof(out)));
  CHECK(!modernwm_json_extract_str("{\"k\":\"v\"}", "k", NULL, sizeof(out)));
  CHECK(!modernwm_json_extract_str("{\"k\":\"v\"}", "k", out, 0));

  CHECK(!modernwm_json_extract_int("{\"other\":1}", "n", &iv));
  CHECK(!modernwm_json_extract_int("{\"n\":\"42\"}", "n", &iv));
  CHECK(!modernwm_json_extract_int("{\"n\":+5}", "n", &iv));
  CHECK(!modernwm_json_extract_int("{\"n\":-}", "n", &iv));
  CHECK(!modernwm_json_extract_int("{\"n\":123abc}", "n", &iv));
  CHECK(!modernwm_json_extract_int("{\"n\":999999999999999999999}", "n", &iv));
  CHECK(!modernwm_json_extract_int("{\"n\":-999999999999999999999}", "n", &iv));
  CHECK(!modernwm_json_extract_int("{\"n\":true}", "n", &iv));
  CHECK(!modernwm_json_extract_int(NULL, "n", &iv));
  CHECK(!modernwm_json_extract_int("{\"n\":1}", NULL, &iv));
  CHECK(!modernwm_json_extract_int("{\"n\":1}", "n", NULL));
}

static void test_wallpaper_modes_and_scan(const char *tmp_root) {
  char saved_home[512] = "";
  const char *eh = getenv("HOME");
  if (eh) modernwm_safe_copy(saved_home, sizeof(saved_home), eh);
  CHECK(modernwm_parse_wallpaper_mode(NULL) == MODERNWM_WALLPAPER_FILL);
  CHECK(modernwm_parse_wallpaper_mode("") == MODERNWM_WALLPAPER_FILL);
  CHECK(modernwm_parse_wallpaper_mode("unknown") == MODERNWM_WALLPAPER_FILL);
  CHECK(modernwm_parse_wallpaper_mode("FIT") == MODERNWM_WALLPAPER_FIT);
  CHECK(modernwm_parse_wallpaper_mode("contain") == MODERNWM_WALLPAPER_FIT);
  CHECK(modernwm_parse_wallpaper_mode("stretch") == MODERNWM_WALLPAPER_STRETCH);
  CHECK(modernwm_parse_wallpaper_mode("center") == MODERNWM_WALLPAPER_CENTER);
  CHECK(modernwm_parse_wallpaper_mode("Centered") == MODERNWM_WALLPAPER_CENTER);
  CHECK(modernwm_parse_wallpaper_mode("tile") == MODERNWM_WALLPAPER_TILE);
  CHECK(modernwm_parse_wallpaper_mode("tiled") == MODERNWM_WALLPAPER_TILE);
  CHECK(modernwm_parse_wallpaper_mode("solid") == MODERNWM_WALLPAPER_SOLID);
  CHECK(modernwm_parse_wallpaper_mode("color") == MODERNWM_WALLPAPER_SOLID);
  CHECK(modernwm_parse_wallpaper_mode("none") == MODERNWM_WALLPAPER_SOLID);

  CHECK(strcmp(modernwm_wallpaper_mode_str(MODERNWM_WALLPAPER_FILL), "fill") == 0);
  CHECK(strcmp(modernwm_wallpaper_mode_str(MODERNWM_WALLPAPER_FIT), "fit") == 0);
  CHECK(strcmp(modernwm_wallpaper_mode_str(MODERNWM_WALLPAPER_STRETCH), "stretch") == 0);
  CHECK(strcmp(modernwm_wallpaper_mode_str(MODERNWM_WALLPAPER_CENTER), "center") == 0);
  CHECK(strcmp(modernwm_wallpaper_mode_str(MODERNWM_WALLPAPER_TILE), "tile") == 0);
  CHECK(strcmp(modernwm_wallpaper_mode_str(MODERNWM_WALLPAPER_SOLID), "solid") == 0);

  /* Scan temp HOME/Wallpapers */
  char fake_home[256];
  snprintf(fake_home, sizeof(fake_home), "%s/home_scan", tmp_root);
  char wp_dir[320], sub2[384], sub3[448];
  snprintf(wp_dir, sizeof(wp_dir), "%s/Wallpapers", fake_home);
  snprintf(sub2, sizeof(sub2), "%s/d1/d2", wp_dir);
  snprintf(sub3, sizeof(sub3), "%s/d1/d2/d3", wp_dir);
  CHECK(modernwm_mkdir_p(sub3));

  char p[600];
  snprintf(p, sizeof(p), "%s/z_one.bmp", wp_dir);
  CHECK(write_bytes(p, "BM123456", 8));
  snprintf(p, sizeof(p), "%s/a_two.ppm", wp_dir);
  CHECK(write_bytes(p, "P6\n1 1\n255\nRGB", 14));
  snprintf(p, sizeof(p), "%s/skip.svg", wp_dir);
  CHECK(write_bytes(p, "<svg/>", 6));
  snprintf(p, sizeof(p), "%s/README", wp_dir);
  CHECK(write_bytes(p, "no extension", 12));
  snprintf(p, sizeof(p), "%s/.hidden.png", wp_dir);
  CHECK(write_bytes(p, "12345678", 8));
  snprintf(p, sizeof(p), "%s/deep_ok.pgm", sub2);
  CHECK(write_bytes(p, "P5\n1 1\n255\nX", 12));
  snprintf(p, sizeof(p), "%s/too_deep.png", sub3);
  CHECK(write_bytes(p, "12345678", 8));

  /* Exact 512-byte wallpaper path must be skipped (and not truncated to 511-byte .bm) */
  char ldir1[512], ldir2[768];
  int n1 = snprintf(ldir1, sizeof(ldir1), "%s/", wp_dir);
  if (n1 > 0 && (size_t)n1 + 180 < sizeof(ldir1)) {
    memset(ldir1 + n1, 'p', 180);
    ldir1[n1 + 180] = '\0';
  }
  int n2 = snprintf(ldir2, sizeof(ldir2), "%s/", ldir1);
  if (n2 > 0 && (size_t)n2 + 180 < sizeof(ldir2)) {
    memset(ldir2 + n2, 'q', 180);
    ldir2[n2 + 180] = '\0';
  }
  CHECK(modernwm_mkdir_p(ldir2));
  size_t ldir2_len = strlen(ldir2);
  if (ldir2_len + 10 < 512) {
    size_t stem_len = 512u - ldir2_len - 1u - 4u; /* "/" + ".bmp" -> exact 512 */
    char exact512[520], trunc511[520];
    memcpy(exact512, ldir2, ldir2_len);
    exact512[ldir2_len] = '/';
    memset(exact512 + ldir2_len + 1, 'w', stem_len);
    memcpy(exact512 + ldir2_len + 1 + stem_len, ".bmp", 5);
    CHECK(strlen(exact512) == 512);
    CHECK(write_bytes(exact512, "BM123456", 8));
    memcpy(trunc511, exact512, 511);
    trunc511[511] = '\0';
    CHECK(write_bytes(trunc511, "BM123456", 8));
  }

  setenv("HOME", fake_home, 1);
  char found[32][512];
  CHECK(modernwm_scan_wallpapers(NULL, 8) == 0);
  CHECK(modernwm_scan_wallpapers(found, 0) == 0);
  CHECK(modernwm_scan_wallpapers(found, -1) == 0);

  /* Strict max_out cap check (must not overflow caller's 1-slot buffer) */
  char one[1][512];
  memset(one, 0, sizeof(one));
  int one_cnt = modernwm_scan_wallpapers(one, 1);
  CHECK(one_cnt == 1);

  int cnt = modernwm_scan_wallpapers(found, 32);
  bool saw_bmp = false, saw_ppm = false, saw_pgm = false, saw_asset = false;
  bool saw_svg = false, saw_readme = false, saw_hidden = false, saw_too_deep = false;
  bool saw_trunc_bm = false;
  for (int i = 0; i < cnt; i++) {
    if (strstr(found[i], "z_one.bmp")) saw_bmp = true;
    if (strstr(found[i], "a_two.ppm")) saw_ppm = true;
    if (strstr(found[i], "deep_ok.pgm")) saw_pgm = true;
    if (strstr(found[i], "alpine-dusk.png")) saw_asset = true;
    if (strstr(found[i], "skip.svg")) saw_svg = true;
    if (strstr(found[i], "README")) saw_readme = true;
    if (strstr(found[i], ".hidden.png")) saw_hidden = true;
    if (strstr(found[i], "too_deep.png")) saw_too_deep = true;
    if (strstr(found[i], "wwww.bm") && !strstr(found[i], "wwww.bmp")) saw_trunc_bm = true;
  }
  CHECK(saw_bmp && saw_ppm && saw_pgm);
  CHECK(!saw_svg && !saw_readme && !saw_hidden && !saw_too_deep && !saw_trunc_bm);
  if (access("assets/wallpapers/alpine-dusk.png", R_OK) == 0) {
    CHECK(saw_asset);
  }

  /* Dirty output buffer pre-seeded with valid paths must not trigger false dedup */
  char dirty[32][512];
  for (int i = 0; i < 32; i++) {
    modernwm_safe_copy(dirty[i], 512, one[0]);
  }
  int dirty_cnt = modernwm_scan_wallpapers(dirty, 32);
  CHECK(dirty_cnt == cnt);

  /* Unset and empty HOME must scan cleanly without dereferencing NULL */
  unsetenv("HOME");
  int nohome_cnt = modernwm_scan_wallpapers(found, 32);
  CHECK(nohome_cnt >= 0);
  setenv("HOME", "", 1);
  int emptyhome_cnt = modernwm_scan_wallpapers(found, 32);
  CHECK(emptyhome_cnt >= 0);

  if (saved_home[0]) setenv("HOME", saved_home, 1); else unsetenv("HOME");
}

static void test_img_bmp_valid_and_faults(const char *tmp_root) {
  char path[512];
  uint32_t *pix = NULL;
  int w = 0, h = 0;

  /* 1) Valid 3x2 24-bit bottom-up BMP (row_bytes = (3*3+3)&~3 = 12 -> 3 padding bytes/row) */
  uint8_t bmp24[54 + 24];
  build_bmp_header(bmp24, 54, 40, 3, 2, 1, 24, 0, sizeof(bmp24));
  memset(bmp24 + 54, 0, 24);
  /* Bottom row (y=1): BGR = (10,20,30), (40,50,60), (70,80,90) */
  uint8_t *r0 = bmp24 + 54;
  r0[0] = 10; r0[1] = 20; r0[2] = 30;
  r0[3] = 40; r0[4] = 50; r0[5] = 60;
  r0[6] = 70; r0[7] = 80; r0[8] = 90;
  /* Top row (y=0): BGR = (1,2,3), (4,5,6), (7,8,9) */
  uint8_t *r1 = bmp24 + 54 + 12;
  r1[0] = 1; r1[1] = 2; r1[2] = 3;
  r1[3] = 4; r1[4] = 5; r1[5] = 6;
  r1[6] = 7; r1[7] = 8; r1[8] = 9;

  snprintf(path, sizeof(path), "%s/ok24.bmp", tmp_root);
  CHECK(write_bytes(path, bmp24, sizeof(bmp24)));
  CHECK(modernwm_img_load_argb(path, &pix, &w, &h));
  CHECK(pix != NULL && w == 3 && h == 2);
  if (pix) {
    CHECK(pix[0] == 0xFF030201u); /* y=0, x=0 */
    CHECK(pix[2] == 0xFF090807u); /* y=0, x=2 */
    CHECK(pix[3] == 0xFF1E140Au); /* y=1, x=0 */
    CHECK(pix[5] == 0xFF5A5046u); /* y=1, x=2 */
    free(pix);
    pix = NULL;
  }

  /* 1b) Valid 4x2 24-bit BMP where 24-bit row_bytes (12) != 32-bit row_bytes (16) */
  uint8_t bmp24_w4[54 + 24];
  build_bmp_header(bmp24_w4, 54, 40, 4, 2, 1, 24, 0, sizeof(bmp24_w4));
  memset(bmp24_w4 + 54, 0, 24);
  /* Bottom row (y=1): 4 pixels, 12 bytes */
  bmp24_w4[54 + 0] = 5; bmp24_w4[54 + 1] = 6; bmp24_w4[54 + 2] = 7;
  bmp24_w4[54 + 9] = 11; bmp24_w4[54 + 10] = 12; bmp24_w4[54 + 11] = 13;
  /* Top row (y=0): 4 pixels, 12 bytes */
  bmp24_w4[54 + 12] = 21; bmp24_w4[54 + 13] = 22; bmp24_w4[54 + 14] = 23;
  bmp24_w4[54 + 21] = 31; bmp24_w4[54 + 22] = 32; bmp24_w4[54 + 23] = 33;
  snprintf(path, sizeof(path), "%s/ok24_w4.bmp", tmp_root);
  CHECK(write_bytes(path, bmp24_w4, sizeof(bmp24_w4)));
  CHECK(modernwm_img_load_argb(path, &pix, &w, &h));
  CHECK(pix != NULL && w == 4 && h == 2);
  if (pix) {
    CHECK(pix[0] == 0xFF171615u);
    CHECK(pix[3] == 0xFF21201Fu);
    CHECK(pix[4] == 0xFF070605u);
    CHECK(pix[7] == 0xFF0D0C0Bu);
    free(pix);
    pix = NULL;
  }

  /* 2) Valid 2x2 32-bit top-down BMP with non-zero alpha + BI_BITFIELDS(3) */
  uint8_t bmp32[54 + 16];
  build_bmp_header(bmp32, 54, 40, 2, -2, 1, 32, 3, sizeof(bmp32));
  uint8_t p32[16] = {1, 2, 3, 128, 4, 5, 6, 255,
                     10, 20, 30, 0, 40, 50, 60, 0};
  memcpy(bmp32 + 54, p32, 16);
  snprintf(path, sizeof(path), "%s/ok32.bmp", tmp_root);
  CHECK(write_bytes(path, bmp32, sizeof(bmp32)));
  CHECK(modernwm_img_load_argb(path, &pix, &w, &h));
  CHECK(pix != NULL && w == 2 && h == 2);
  if (pix) {
    CHECK(pix[0] == 0x80030201u);
    CHECK(pix[1] == 0xFF060504u);
    CHECK(pix[2] == 0xFF1E140Au);
    CHECK(pix[3] == 0xFF3C3228u);
    free(pix);
    pix = NULL;
  }

  /* 3) Fault-injection BMPs */
  uint8_t bad[64];

  /* Unknown magic file (>= 8 bytes) & fake partial signatures */
  snprintf(path, sizeof(path), "%s/unknown.bin", tmp_root);
  CHECK(write_bytes(path, "ZZZZ12345678", 12));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h) && pix == NULL);
  CHECK(write_bytes(path, "BX12345678", 10));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h));
  CHECK(write_bytes(path, "P3\n1 1\n255\n0", 12));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h));
  CHECK(write_bytes(path, "short", 5));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h));

  /* Truncated BMP header */
  snprintf(path, sizeof(path), "%s/bad_short.bmp", tmp_root);
  CHECK(write_bytes(path, "BM12345678", 10));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h) && pix == NULL);

  /* pix_off < 54 */
  build_bmp_header(bad, 10, 40, 1, 1, 1, 24, 0, sizeof(bad));
  snprintf(path, sizeof(path), "%s/bad_off.bmp", tmp_root);
  CHECK(write_bytes(path, bad, sizeof(bad)));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h) && pix == NULL);

  /* INT32_MIN height (signed negation UB guard!) */
  build_bmp_header(bad, 54, 40, 1, INT32_MIN, 1, 24, 0, sizeof(bad));
  snprintf(path, sizeof(path), "%s/bad_intmin.bmp", tmp_root);
  CHECK(write_bytes(path, bad, sizeof(bad)));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h) && pix == NULL);

  /* Zero height & negative width */
  build_bmp_header(bad, 54, 40, 1, 0, 1, 24, 0, sizeof(bad));
  snprintf(path, sizeof(path), "%s/bad_h0.bmp", tmp_root);
  CHECK(write_bytes(path, bad, sizeof(bad)));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h) && pix == NULL);

  build_bmp_header(bad, 54, 40, -4, 4, 1, 24, 0, sizeof(bad));
  snprintf(path, sizeof(path), "%s/bad_wneg.bmp", tmp_root);
  CHECK(write_bytes(path, bad, sizeof(bad)));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h) && pix == NULL);

  /* OOM amplification bomb: 64-byte file claiming 10000x10000 */
  build_bmp_header(bad, 54, 40, 10000, 10000, 1, 32, 0, 64);
  snprintf(path, sizeof(path), "%s/bad_bomb.bmp", tmp_root);
  CHECK(write_bytes(path, bad, sizeof(bad)));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h) && pix == NULL);

  /* Dimension exceeding MODERNWM_IMG_MAX_DIM (16385x1) */
  build_bmp_header(bad, 54, 40, 16385, 1, 1, 24, 0, sizeof(bad));
  snprintf(path, sizeof(path), "%s/bad_maxdim.bmp", tmp_root);
  CHECK(write_bytes(path, bad, sizeof(bad)));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h) && pix == NULL);

  /* Header-only 54-byte BMP with no pixel data */
  build_bmp_header(bad, 54, 40, 1, 1, 1, 24, 0, 54);
  CHECK(write_bytes(path, bad, 54));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h) && pix == NULL);

  /* Unsupported bpp=16, comp=3 on 24bpp, planes=2, dib_sz=12 */
  build_bmp_header(bad, 54, 40, 1, 1, 1, 16, 0, sizeof(bad));
  CHECK(write_bytes(path, bad, sizeof(bad)));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h));

  build_bmp_header(bad, 54, 40, 1, 1, 1, 24, 3, sizeof(bad));
  CHECK(write_bytes(path, bad, sizeof(bad)));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h));

  build_bmp_header(bad, 54, 40, 1, 1, 2, 24, 0, sizeof(bad));
  CHECK(write_bytes(path, bad, sizeof(bad)));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h));

  build_bmp_header(bad, 54, 12, 1, 1, 1, 24, 0, sizeof(bad));
  CHECK(write_bytes(path, bad, sizeof(bad)));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h));
}

static void test_img_pnm_and_scaler(const char *tmp_root) {
  char path[512];
  uint32_t *pix = NULL;
  int w = 0, h = 0;

  /* 1) Valid P6 with comment + maxval=15 + out-of-range sample (must clamp, not wrap!) */
  uint8_t p6[] = {'P', '6', '\n', '#', ' ', 'c', 'm', 't', '\n',
                  '2', ' ', '1', '\n', '1', '5', '\n',
                  15, 0, 200,
                  0, 15, 7};
  snprintf(path, sizeof(path), "%s/ok.ppm", tmp_root);
  CHECK(write_bytes(path, p6, sizeof(p6)));
  CHECK(modernwm_img_load_argb(path, &pix, &w, &h));
  CHECK(pix != NULL && w == 2 && h == 1);
  if (pix) {
    CHECK(pix[0] == 0xFFFF00FFu);
    CHECK(pix[1] == 0xFF00FF77u);
    free(pix);
    pix = NULL;
  }

  /* 2) Valid P5 grayscale PGM (including maxval=10 with out-of-range sample clamp) */
  uint8_t p5[] = {'P', '5', ' ', '2', ' ', '1', ' ', '1', '0', '\n', 0, 99};
  snprintf(path, sizeof(path), "%s/ok.pgm", tmp_root);
  CHECK(write_bytes(path, p5, sizeof(p5)));
  CHECK(modernwm_img_load_argb(path, &pix, &w, &h));
  CHECK(pix != NULL && w == 2 && h == 1);
  if (pix) {
    CHECK(pix[0] == 0xFF000000u && pix[1] == 0xFFFFFFFFu);
    free(pix);
    pix = NULL;
  }

  /* 2b) Valid P6 with inline comment attached directly to a token (no space before '#') */
  uint8_t p6_inline[] = {'P', '6', '\n', '2', '#', 'i', 'n', 'l', 'i', 'n', 'e', '\n',
                         '1', '\n', '2', '5', '5', '\n',
                         10, 20, 30, 40, 50, 60};
  snprintf(path, sizeof(path), "%s/ok_inline.ppm", tmp_root);
  CHECK(write_bytes(path, p6_inline, sizeof(p6_inline)));
  CHECK(modernwm_img_load_argb(path, &pix, &w, &h));
  CHECK(pix != NULL && w == 2 && h == 1);
  if (pix) {
    CHECK(pix[0] == 0xFF0A141Eu && pix[1] == 0xFF28323Cu);
    free(pix);
    pix = NULL;
  }

  /* 3) Fault-injection PNMs */
  snprintf(path, sizeof(path), "%s/bad.ppm", tmp_root);
  CHECK(write_bytes(path, "P6\n2abc 1\n255\n123456", 20));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h));
  CHECK(write_bytes(path, "P6\n+1 1\n255\n123", 14));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h));
  CHECK(write_bytes(path, "P6\n1 1\n+1\n123", 13));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h));
  CHECK(write_bytes(path, "P6\n1 1\n0\n123", 12));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h));
  CHECK(write_bytes(path, "P6\n1 1\n256\n123", 14));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h));
  CHECK(write_bytes(path, "P6\n12000 10000\n255\n123", 22));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h));
  /* Exact 32-byte token (equals ws[32] buffer size -> tests len + 1 >= cap) */
  CHECK(write_bytes(path, "P6\n00000000000000000000000000000001 1\n255\n123", 45));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h));
  /* Unterminated inline comment at EOF & EOF between tokens */
  CHECK(write_bytes(path, "P6\n2#eofcomment", 15));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h));
  CHECK(write_bytes(path, "P6\n1 1\n   ", 10));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h));
  CHECK(write_bytes(path, "P6\n1 1\n255", 10));
  CHECK(!modernwm_img_load_argb(path, &pix, &w, &h));
  CHECK(!modernwm_img_load_argb(tmp_root, &pix, &w, &h));
  CHECK(!modernwm_img_load_argb("/no/such/file.bmp", &pix, &w, &h));
  CHECK(!modernwm_img_load_argb(NULL, &pix, &w, &h));
  CHECK(!modernwm_img_load_argb("", &pix, &w, &h));
  CHECK(!modernwm_img_load_argb(path, NULL, &w, &h));

  /* 4) Scaler tests on wide (4x2) and tall (2x4) P6 images */
  uint8_t wide[11 + 4 * 2 * 3];
  memcpy(wide, "P6\n4 2\n255\n", 11);
  uint8_t row_rgb[12] = {255, 0, 0,  0, 255, 0,  0, 0, 255,  255, 255, 255};
  memcpy(wide + 11, row_rgb, 12);
  memcpy(wide + 11 + 12, row_rgb, 12);
  snprintf(path, sizeof(path), "%s/wide4x2.ppm", tmp_root);
  CHECK(write_bytes(path, wide, sizeof(wide)));

  /* Fit wide: 4x2 inside 10x10 -> 10x5, verify corner pixel clamps negative u/v to red */
  CHECK(modernwm_img_load_scaled_argb(path, 10, 10, true, false, &pix, &w, &h));
  CHECK(pix != NULL && w == 10 && h == 5);
  if (pix) {
    CHECK(pix[0] == 0xFFFF0000u); /* (u<0, v<0) clamps cleanly to top-left red */
    CHECK(pix[w - 1] == 0xFFFFFFFFu); /* top-right clamps cleanly to white */
    free(pix);
    pix = NULL;
  }

  /* Cover crop wide: 4x2 into 4x4 -> 4x4 center crop (samples green & blue) */
  CHECK(modernwm_img_load_scaled_argb(path, 4, 4, true, true, &pix, &w, &h));
  CHECK(pix != NULL && w == 4 && h == 4);
  if (pix) {
    uint8_t r0 = (uint8_t)((pix[0] >> 16) & 0xFFu);
    uint8_t g0 = (uint8_t)((pix[0] >> 8) & 0xFFu);
    CHECK(g0 > r0);
    free(pix);
    pix = NULL;
  }

  /* Tall 2x4 image: top row red, middle two rows green, bottom row blue */
  uint8_t tall[11 + 2 * 4 * 3];
  memcpy(tall, "P6\n2 4\n255\n", 11);
  uint8_t tall_px[24] = {
      255, 0, 0,   255, 0, 0,
      0, 255, 0,   0, 255, 0,
      0, 255, 0,   0, 255, 0,
      0, 0, 255,   0, 0, 255,
  };
  memcpy(tall + 11, tall_px, 24);
  char tall_path[512];
  snprintf(tall_path, sizeof(tall_path), "%s/tall2x4.ppm", tmp_root);
  CHECK(write_bytes(tall_path, tall, sizeof(tall)));

  /* Fit tall: 2x4 inside 10x10 -> 5x10 */
  CHECK(modernwm_img_load_scaled_argb(tall_path, 10, 10, true, false, &pix, &w, &h));
  CHECK(pix != NULL && w == 5 && h == 10);
  free(pix);
  pix = NULL;

  /* Cover crop tall: 2x4 into 4x4 -> center rows are pure green */
  CHECK(modernwm_img_load_scaled_argb(tall_path, 4, 4, true, true, &pix, &w, &h));
  CHECK(pix != NULL && w == 4 && h == 4);
  if (pix) {
    uint8_t r0 = (uint8_t)((pix[0] >> 16) & 0xFFu);
    uint8_t g0 = (uint8_t)((pix[0] >> 8) & 0xFFu);
    CHECK(g0 > r0);
    free(pix);
    pix = NULL;
  }

  /* Stretch mode: 4x2 into 3x6 -> exact 3x6 */
  CHECK(modernwm_img_load_scaled_argb(path, 3, 6, false, false, &pix, &w, &h));
  CHECK(pix != NULL && w == 3 && h == 6);
  free(pix);
  pix = NULL;

  /* Exact MODERNWM_IMG_MAX_DIM (16384) boundary succeeds; 16385 rejected */
  CHECK(modernwm_img_load_scaled_argb(path, 16384, 1, false, false, &pix, &w, &h));
  CHECK(pix != NULL && w == 16384 && h == 1);
  free(pix);
  pix = NULL;
  CHECK(modernwm_img_load_scaled_argb(path, 1, 16384, false, false, &pix, &w, &h));
  CHECK(pix != NULL && w == 1 && h == 16384);
  free(pix);
  pix = NULL;

  /* Scaler error handling */
  pix = (uint32_t *)(uintptr_t)0x1;
  w = 99;
  h = 99;
  CHECK(!modernwm_img_load_scaled_argb(path, 0, 10, true, false, &pix, &w, &h));
  CHECK(pix == NULL && w == 0 && h == 0);
  CHECK(!modernwm_img_load_scaled_argb(path, -1, 10, false, false, &pix, &w, &h));
  CHECK(!modernwm_img_load_scaled_argb(path, 10, -1, false, false, &pix, &w, &h));
  CHECK(!modernwm_img_load_scaled_argb("/no/such/img.ppm", 10, 10, false, false, &pix, &w, &h));
  CHECK(!modernwm_img_load_scaled_argb(path, 16385, 1, false, false, &pix, &w, &h));
  CHECK(!modernwm_img_load_scaled_argb(path, 1, 16385, false, false, &pix, &w, &h));
  CHECK(!modernwm_img_load_scaled_argb(path, 16000, 16000, false, false, &pix, &w, &h));
  CHECK(!modernwm_img_load_scaled_argb(NULL, 10, 10, false, false, &pix, &w, &h));
  CHECK(!modernwm_img_load_scaled_argb(path, 10, 10, false, false, NULL, &w, &h));
}

static void test_layout_and_tx_coalescing(void) {
  /* Parse & format round-trip for all 7 layouts */
  CHECK(mwm_layout_parse(NULL) == MWM_LAYOUT_DWINDLE);
  CHECK(mwm_layout_parse("") == MWM_LAYOUT_DWINDLE);
  CHECK(mwm_layout_parse("bsp") == MWM_LAYOUT_DWINDLE);
  CHECK(mwm_layout_parse("dwindle") == MWM_LAYOUT_DWINDLE);
  CHECK(mwm_layout_parse("fibonacci") == MWM_LAYOUT_FIBONACCI);
  CHECK(mwm_layout_parse("spiral") == MWM_LAYOUT_FIBONACCI);
  CHECK(mwm_layout_parse("golden") == MWM_LAYOUT_FIBONACCI);
  CHECK(mwm_layout_parse("master") == MWM_LAYOUT_MASTER);
  CHECK(mwm_layout_parse("master-stack") == MWM_LAYOUT_MASTER);
  CHECK(mwm_layout_parse("centered-master") == MWM_LAYOUT_CENTERED_MASTER);
  CHECK(mwm_layout_parse("centered_master") == MWM_LAYOUT_CENTERED_MASTER);
  CHECK(mwm_layout_parse("center-master") == MWM_LAYOUT_CENTERED_MASTER);
  CHECK(mwm_layout_parse("centered") == MWM_LAYOUT_CENTERED_MASTER);
  CHECK(mwm_layout_parse("columns") == MWM_LAYOUT_COLUMNS);
  CHECK(mwm_layout_parse("cols") == MWM_LAYOUT_COLUMNS);
  CHECK(mwm_layout_parse("monocle") == MWM_LAYOUT_MONOCLE);
  CHECK(mwm_layout_parse("fullscreen") == MWM_LAYOUT_MONOCLE);
  CHECK(mwm_layout_parse("float") == MWM_LAYOUT_FLOAT);
  CHECK(mwm_layout_parse("floating") == MWM_LAYOUT_FLOAT);
  CHECK(mwm_layout_parse("unknown-mode") == MWM_LAYOUT_DWINDLE);

  CHECK(strcmp(mwm_layout_name(MWM_LAYOUT_DWINDLE), "dwindle") == 0);
  CHECK(strcmp(mwm_layout_name(MWM_LAYOUT_FIBONACCI), "fibonacci") == 0);
  CHECK(strcmp(mwm_layout_name(MWM_LAYOUT_MASTER), "master") == 0);
  CHECK(strcmp(mwm_layout_name(MWM_LAYOUT_CENTERED_MASTER), "centered-master") == 0);
  CHECK(strcmp(mwm_layout_name(MWM_LAYOUT_COLUMNS), "columns") == 0);
  CHECK(strcmp(mwm_layout_name(MWM_LAYOUT_MONOCLE), "monocle") == 0);
  CHECK(strcmp(mwm_layout_name(MWM_LAYOUT_FLOAT), "float") == 0);
  CHECK(strcmp(mwm_layout_name((MwmLayoutKind)99), "dwindle") == 0);

  MwmLayoutSpec spec = {
      .area_x = 10, .area_y = 40, .area_w = 1900, .area_h = 1000,
      .gaps_in = 10, .gaps_out = 20, .smart_gaps = false,
      .monocle_fullscreen = false, .master_ratio = 0.56, .spiral_ratio = 0.618,
      .layout = MWM_LAYOUT_DWINDLE, .focused_idx = 1,
  };
  MwmRect rects[8];
  const int SENTINEL = 0x5A5A5A5A;

  /* Error cases */
  CHECK(mwm_layout_solve(NULL, 1, rects) == -1);
  CHECK(mwm_layout_solve(&spec, -1, rects) == -1);
  CHECK(mwm_layout_solve(&spec, 2, NULL) == -1);
  CHECK(mwm_layout_solve(&spec, 0, NULL) == 0);

  /* Smart gaps single window removes outer gaps; 2 windows keep outer gaps */
  spec.smart_gaps = true;
  CHECK(mwm_layout_solve(&spec, 1, rects) == 1);
  CHECK(rects[0].x == 10 && rects[0].y == 40 && rects[0].w == 1900 && rects[0].h == 1000 && rects[0].visible);
  CHECK(mwm_layout_solve(&spec, 2, rects) == 2);
  CHECK(rects[0].x == 30 && rects[0].y == 60);
  spec.smart_gaps = false;
  CHECK(mwm_layout_solve(&spec, 1, rects) == 1);
  CHECK(rects[0].x == 30 && rects[0].y == 60 && rects[0].w == 1860 && rects[0].h == 960);

  /* Exact coordinates & ratio boundary checks for master (0.25..0.85) */
  spec.layout = MWM_LAYOUT_MASTER;
  spec.master_ratio = 0.25;
  CHECK(mwm_layout_solve(&spec, 2, rects) == 2);
  int m25 = (int)llround((1860 - 10) * 0.25);
  CHECK(rects[0].x == 30 && rects[0].y == 60 && rects[0].w == m25 && rects[0].h == 960);
  CHECK(rects[1].x == 30 + m25 + 10 && rects[1].w == 1860 - m25 - 10 && rects[1].h == 960);
  spec.master_ratio = 0.24; /* clamps to default 0.56 */
  CHECK(mwm_layout_solve(&spec, 2, rects) == 2);
  CHECK(rects[0].w == (int)llround((1860 - 10) * 0.56));
  spec.master_ratio = 0.85;
  CHECK(mwm_layout_solve(&spec, 2, rects) == 2);
  CHECK(rects[0].w == (int)llround((1860 - 10) * 0.85));
  spec.master_ratio = 0.86; /* clamps to default 0.56 */
  CHECK(mwm_layout_solve(&spec, 2, rects) == 2);
  CHECK(rects[0].w == (int)llround((1860 - 10) * 0.56));
  spec.master_ratio = 0.56;
  /* Master with 3 windows: stack splits vertically with remainder on last */
  CHECK(mwm_layout_solve(&spec, 3, rects) == 3);
  CHECK(rects[1].y == 60 && rects[2].y == rects[1].y + rects[1].h + 10);
  CHECK(rects[2].y + rects[2].h == 60 + 960);
  /* Master narrow-screen clamping: mw < 200 and mw > uw - g_in - 180 */
  MwmLayoutSpec narrow_m = {
      .area_x = 0, .area_y = 0, .area_w = 500, .area_h = 400,
      .gaps_in = 10, .gaps_out = 0, .master_ratio = 0.25, .spiral_ratio = 0.618,
      .layout = MWM_LAYOUT_MASTER, .focused_idx = 0,
  };
  CHECK(mwm_layout_solve(&narrow_m, 2, rects) == 2);
  CHECK(rects[0].w == 200 && rects[1].x == 210 && rects[1].w == 290);
  narrow_m.master_ratio = 0.85; /* 425 > 500 - 10 - 180 = 310 -> clamped to 310 */
  CHECK(mwm_layout_solve(&narrow_m, 2, rects) == 2);
  CHECK(rects[0].w == 310 && rects[1].x == 320 && rects[1].w == 180);

  /* Dwindle portrait (rw < rh) and square (rw == rh) split orientation checks */
  MwmLayoutSpec port = {
      .area_x = 0, .area_y = 0, .area_w = 600, .area_h = 1200,
      .gaps_in = 10, .gaps_out = 0, .master_ratio = 0.5, .spiral_ratio = 0.618,
      .layout = MWM_LAYOUT_DWINDLE, .focused_idx = 0,
  };
  CHECK(mwm_layout_solve(&port, 2, rects) == 2);
  CHECK(rects[0].x == 0 && rects[0].y == 0 && rects[0].w == 600 && rects[0].h == 595);
  CHECK(rects[1].x == 0 && rects[1].y == 605 && rects[1].w == 600 && rects[1].h == 595);
  port.area_w = 800;
  port.area_h = 800; /* rw == rh -> horizontal split (left/right) */
  CHECK(mwm_layout_solve(&port, 2, rects) == 2);
  CHECK(rects[0].y == 0 && rects[1].y == 0 && rects[0].x == 0 && rects[1].x == 405);

  /* Fibonacci spiral_ratio boundaries (0.35..0.75) + exact 4-direction progression */
  spec.layout = MWM_LAYOUT_FIBONACCI;
  spec.spiral_ratio = 0.35;
  CHECK(mwm_layout_solve(&spec, 2, rects) == 2);
  int fib_w35 = (int)lround((1860 - 10) * 0.35);
  CHECK(rects[0].w == fib_w35 && rects[1].x == 30 + fib_w35 + 10);
  spec.spiral_ratio = 0.34; /* clamps to 0.618 */
  CHECK(mwm_layout_solve(&spec, 2, rects) == 2);
  CHECK(rects[0].w == (int)lround((1860 - 10) * 0.618));
  spec.spiral_ratio = 0.75;
  CHECK(mwm_layout_solve(&spec, 2, rects) == 2);
  CHECK(rects[0].w == (int)lround((1860 - 10) * 0.75));
  spec.spiral_ratio = 0.76; /* clamps to 0.618 */
  CHECK(mwm_layout_solve(&spec, 2, rects) == 2);
  CHECK(rects[0].w == (int)lround((1860 - 10) * 0.618));
  spec.spiral_ratio = 0.618;
  /* 5 windows hit dir = 0 (left), 1 (top), 2 (right), 3 (bottom), 4 (last) */
  CHECK(mwm_layout_solve(&spec, 5, rects) == 5);
  CHECK(rects[0].x == 30 && rects[0].y == 60 && rects[0].h == 960);
  CHECK(rects[1].x > rects[0].x && rects[1].y == 60);
  CHECK(rects[2].x > rects[3].x && rects[2].y > rects[1].y); /* dir=2 takes right half */
  CHECK(rects[3].y > rects[4].y && rects[3].x == rects[4].x); /* dir=3 takes bottom half */
  /* Small Fibonacci triggers w1 < 160 / h1 < 120 fallbacks across directions */
  MwmLayoutSpec small_fib = {
      .area_x = 0, .area_y = 0, .area_w = 340, .area_h = 260,
      .gaps_in = 10, .gaps_out = 0, .master_ratio = 0.56, .spiral_ratio = 0.35,
      .layout = MWM_LAYOUT_FIBONACCI, .focused_idx = 0,
  };
  CHECK(mwm_layout_solve(&small_fib, 5, rects) == 5);
  for (int i = 0; i < 5; i++) CHECK(rects[i].w >= 160 && rects[i].h >= 120);
  /* Exact w1 == 160 and h1 == 120 thresholds must NOT fall back to 50/50 split */
  MwmLayoutSpec exact_fib = {
      .area_x = 0, .area_y = 0, .area_w = 410, .area_h = 310,
      .gaps_in = 10, .gaps_out = 0, .master_ratio = 0.56, .spiral_ratio = 0.40,
      .layout = MWM_LAYOUT_FIBONACCI, .focused_idx = 0,
  };
  CHECK(mwm_layout_solve(&exact_fib, 3, rects) == 3);
  CHECK(rects[0].w == 160 && rects[1].h == 120);

  /* Columns exact geometry + remainder pixel distribution */
  spec.layout = MWM_LAYOUT_COLUMNS;
  MwmLayoutSpec col_spec = {
      .area_x = 0, .area_y = 0, .area_w = 1001, .area_h = 600,
      .gaps_in = 10, .gaps_out = 0, .master_ratio = 0.56, .spiral_ratio = 0.618,
      .layout = MWM_LAYOUT_COLUMNS, .focused_idx = 0,
  };
  CHECK(mwm_layout_solve(&col_spec, 3, rects) == 3);
  CHECK(rects[0].x == 0 && rects[0].w == 327 && rects[1].x == 337 && rects[1].w == 327);
  CHECK(rects[2].x == 674 && rects[2].w == 327 && rects[2].x + rects[2].w == 1001);
  col_spec.area_w = 1000; /* 980 / 3 = 326 rem 2 -> last gets 328 */
  CHECK(mwm_layout_solve(&col_spec, 3, rects) == 3);
  CHECK(rects[0].w == 326 && rects[1].w == 326 && rects[2].w == 328 && rects[2].x + rects[2].w == 1000);

  /* Check non-overlap, bounds & OOB-canary invariants across all layouts for 1, 2, 3, 5 windows */
  MwmLayoutKind tiling_modes[] = {
      MWM_LAYOUT_DWINDLE, MWM_LAYOUT_FIBONACCI, MWM_LAYOUT_MASTER,
      MWM_LAYOUT_CENTERED_MASTER, MWM_LAYOUT_COLUMNS
  };
  int counts[] = {1, 2, 3, 5};
  for (size_t mi = 0; mi < sizeof(tiling_modes) / sizeof(tiling_modes[0]); mi++) {
    spec.layout = tiling_modes[mi];
    for (size_t ci = 0; ci < sizeof(counts) / sizeof(counts[0]); ci++) {
      int n = counts[ci];
      rects[n].x = SENTINEL;
      CHECK(mwm_layout_solve(&spec, n, rects) == n);
      CHECK(rects[n].x == SENTINEL); /* guards against i <= count OOB write */
      for (int i = 0; i < n; i++) {
        CHECK(rects[i].visible);
        CHECK(rects[i].w >= 160 && rects[i].h >= 120);
        CHECK(rects[i].x >= 30 && rects[i].y >= 60);
        CHECK(rects[i].x + rects[i].w <= 30 + 1860 + 2);
        CHECK(rects[i].y + rects[i].h <= 60 + 960 + 2);
        for (int j = i + 1; j < n; j++) {
          bool overlap_x = (rects[i].x < rects[j].x + rects[j].w) && (rects[j].x < rects[i].x + rects[i].w);
          bool overlap_y = (rects[i].y < rects[j].y + rects[j].h) && (rects[j].y < rects[i].y + rects[i].h);
          CHECK(!(overlap_x && overlap_y));
        }
      }
    }
  }

  /* Verify centered master exact geometry for 2, 4, 5 windows + narrow clamps */
  spec.layout = MWM_LAYOUT_CENTERED_MASTER;
  CHECK(mwm_layout_solve(&spec, 2, rects) == 2);
  CHECK(rects[0].x == 30 && rects[1].x == rects[0].x + rects[0].w + 10);
  rects[4].x = SENTINEL;
  CHECK(mwm_layout_solve(&spec, 4, rects) == 4);
  CHECK(rects[4].x == SENTINEL);
  CHECK(rects[2].x < rects[0].x && rects[0].x < rects[1].x);
  CHECK(rects[2].h == 960); /* single left-side window fills entire height */
  CHECK(rects[1].y < rects[3].y && rects[1].x == rects[3].x);
  CHECK(rects[3].y + rects[3].h == 60 + 960);
  MwmLayoutSpec narrow_cm = {
      .area_x = 0, .area_y = 0, .area_w = 600, .area_h = 500,
      .gaps_in = 10, .gaps_out = 0, .master_ratio = 0.25, .spiral_ratio = 0.618,
      .layout = MWM_LAYOUT_CENTERED_MASTER, .focused_idx = 0,
  };
  CHECK(mwm_layout_solve(&narrow_cm, 3, rects) == 3);
  CHECK(rects[0].w == 220); /* 150 clamped up to 220 */
  narrow_cm.master_ratio = 0.85; /* 510 > 600 - 20 - 320 = 260 -> clamped to 260 */
  CHECK(mwm_layout_solve(&narrow_cm, 3, rects) == 3);
  CHECK(rects[0].w == 260 && rects[2].w == 160 && rects[1].w == 160);

  /* Monocle hides non-focused windows & falls back to index 0 on out-of-range focused_idx */
  spec.layout = MWM_LAYOUT_MONOCLE;
  spec.focused_idx = 0;
  rects[3].x = SENTINEL;
  CHECK(mwm_layout_solve(&spec, 3, rects) == 3);
  CHECK(rects[3].x == SENTINEL);
  CHECK(rects[0].visible && !rects[1].visible && !rects[2].visible);
  spec.focused_idx = 2;
  CHECK(mwm_layout_solve(&spec, 3, rects) == 3);
  CHECK(!rects[0].visible && !rects[1].visible && rects[2].visible);
  spec.focused_idx = 3; /* exact count boundary -> falls back to 0 */
  CHECK(mwm_layout_solve(&spec, 3, rects) == 3);
  CHECK(rects[0].visible && !rects[1].visible && !rects[2].visible);
  spec.focused_idx = -1;
  CHECK(mwm_layout_solve(&spec, 3, rects) == 3);
  CHECK(rects[0].visible && !rects[1].visible);

  /* Monocle fullscreen ignores outer gaps */
  spec.layout = MWM_LAYOUT_DWINDLE;
  spec.monocle_fullscreen = true;
  spec.focused_idx = 1;
  CHECK(mwm_layout_solve(&spec, 2, rects) == 2);
  CHECK(rects[1].x == 10 && rects[1].y == 40 && rects[1].w == 1900 && rects[1].h == 1000 && rects[1].visible && !rects[0].visible);
  spec.monocle_fullscreen = false;

  /* Float layout produces staggered visible windows with exact coordinates & OOB canary */
  spec.layout = MWM_LAYOUT_FLOAT;
  rects[3].x = SENTINEL;
  CHECK(mwm_layout_solve(&spec, 3, rects) == 3);
  CHECK(rects[3].x == SENTINEL);
  CHECK(rects[0].visible && rects[1].visible && rects[2].visible);
  CHECK(rects[0].w == (int)(1900 * 0.68) && rects[0].h == (int)(1000 * 0.72));
  CHECK(rects[1].x == rects[0].x + 22 && rects[1].y == rects[0].y + 18);
  CHECK(rects[2].x == rects[0].x + 44 && rects[2].y == rects[0].y + 36);

  /* Negative gaps, out-of-range ratios, and tiny screen clamp safely */
  MwmLayoutSpec tiny = {
      .area_x = 0, .area_y = 0, .area_w = 100, .area_h = 80,
      .gaps_in = -5, .gaps_out = -10, .master_ratio = 0.05, .spiral_ratio = 0.99,
      .layout = MWM_LAYOUT_MASTER, .focused_idx = 0,
  };
  CHECK(mwm_layout_solve(&tiny, 2, rects) == 2);
  CHECK(rects[0].w >= 160 && rects[0].h >= 120);
  tiny.master_ratio = 0.95;
  tiny.spiral_ratio = 0.10;
  tiny.layout = MWM_LAYOUT_FIBONACCI;
  CHECK(mwm_layout_solve(&tiny, 5, rects) == 5);
  tiny.layout = MWM_LAYOUT_FLOAT;
  CHECK(mwm_layout_solve(&tiny, 1, rects) == 1);
  CHECK(rects[0].w == 160 && rects[0].h == 120);

  /* Atomic transaction deadline coalescing */
  long long st = 0, dl = 0;
  int rem = 0;
  CHECK(!mwm_tx_coalesce_deadline(false, 0, 1000, 120, 80, 260, NULL, &dl, &rem));
  CHECK(!mwm_tx_coalesce_deadline(false, 0, 1000, 120, 80, 260, &st, NULL, &rem));
  CHECK(!mwm_tx_coalesce_deadline(false, 0, 1000, 120, 80, 260, &st, &dl, NULL));
  CHECK(!mwm_tx_coalesce_deadline(false, 0, 1000, 0, 80, 260, &st, &dl, &rem));
  CHECK(!mwm_tx_coalesce_deadline(true, 1000, 1010, 0, 80, 260, &st, &dl, &rem));
  CHECK(!mwm_tx_coalesce_deadline(false, 0, 1000, -1, 80, 260, &st, &dl, &rem));
  CHECK(!mwm_tx_coalesce_deadline(false, 0, 1000, 120, 0, 260, &st, &dl, &rem));
  CHECK(!mwm_tx_coalesce_deadline(false, 0, 1000, 120, -1, 260, &st, &dl, &rem));
  CHECK(!mwm_tx_coalesce_deadline(false, 0, 1000, 120, 80, 119, &st, &dl, &rem));
  /* Exact boundary: max_cap_ms == single_ms succeeds */
  CHECK(mwm_tx_coalesce_deadline(false, 0, 1000, 120, 80, 120, &st, &dl, &rem));
  CHECK(st == 1000 && dl == 1120 && rem == 120);

  /* Fresh tx: deadline = now + 120 */
  CHECK(mwm_tx_coalesce_deadline(false, 0, 1000, 120, 80, 260, &st, &dl, &rem));
  CHECK(st == 1000 && dl == 1120 && rem == 120);

  /* Rapid second close at t=1050 extends to 1130 (< cap 1260) */
  CHECK(mwm_tx_coalesce_deadline(true, st, 1050, 120, 80, 260, &st, &dl, &rem));
  CHECK(st == 1000 && dl == 1130 && rem == 80);

  /* Close near cap at t=1220 clamps to cap 1260 (rem=40) */
  CHECK(mwm_tx_coalesce_deadline(true, st, 1220, 120, 80, 260, &st, &dl, &rem));
  CHECK(st == 1000 && dl == 1260 && rem == 40);

  /* At or past cap t=1260 returns false with rem=0 */
  CHECK(!mwm_tx_coalesce_deadline(true, st, 1260, 120, 80, 260, &st, &dl, &rem));
  CHECK(rem == 0);
  CHECK(!mwm_tx_coalesce_deadline(true, st, 1300, 120, 80, 260, &st, &dl, &rem));
  CHECK(rem == 0);
}

static void test_keybind_and_argv_tokenizer(void) {
  MwmKeybindSpec kb;
  CHECK(mwm_keybind_parse("Alt+Shift+S", &kb));
  CHECK(kb.valid && kb.mods == (MWM_MOD_ALT | MWM_MOD_SHIFT) && kb.sym == 's');
  CHECK(mwm_keybind_matches(MWM_MOD_ALT | MWM_MOD_SHIFT, 'S', &kb));
  CHECK(mwm_keybind_matches(MWM_MOD_ALT | MWM_MOD_SHIFT | (1u << 1), 's', &kb)); /* ignores CapsLock bit */
  CHECK(!mwm_keybind_matches(MWM_MOD_ALT, 's', &kb));
  CHECK(!mwm_keybind_matches(MWM_MOD_ALT | MWM_MOD_SHIFT, 'x', &kb));

  char fmt[64];
  CHECK(mwm_keybind_format(&kb, fmt, sizeof(fmt)));
  CHECK(strcmp(fmt, "Alt+Shift+S") == 0);

  CHECK(mwm_keybind_parse(" Super + Ctrl + Mod1 + Return ", &kb));
  CHECK(kb.mods == (MWM_MOD_LOGO | MWM_MOD_CTRL | MWM_MOD_ALT) && kb.sym == 0xff0d);
  CHECK(mwm_keybind_format(&kb, fmt, sizeof(fmt)));
  CHECK(strcmp(fmt, "Super+Ctrl+Alt+Return") == 0);

  CHECK(mwm_keybind_parse("Control+Win+Escape", &kb));
  CHECK(kb.mods == (MWM_MOD_CTRL | MWM_MOD_LOGO) && kb.sym == 0xff1b);
  CHECK(mwm_keybind_parse("Meta+F12", &kb) && kb.sym == 0xffc9);
  CHECK(mwm_keybind_parse("Logo+Mod4+PrintScreen", &kb) && kb.sym == 0xff61);

  /* Full special-key table + case/ASCII boundary checks */
  CHECK(mwm_keybind_parse("Alt+Enter", &kb) && kb.sym == 0xff0d);
  CHECK(mwm_keybind_parse("Alt+Esc", &kb) && kb.sym == 0xff1b);
  CHECK(mwm_keybind_parse("Alt+Tab", &kb) && kb.sym == 0xff09);
  CHECK(mwm_keybind_parse("Alt+Space", &kb) && kb.sym == 0x0020);
  CHECK(mwm_keybind_parse("Alt+Backspace", &kb) && kb.sym == 0xff08);
  CHECK(mwm_keybind_parse("Alt+Delete", &kb) && kb.sym == 0xffff);
  CHECK(mwm_keybind_parse("Alt+Del", &kb) && kb.sym == 0xffff);
  CHECK(mwm_keybind_parse("Alt+Print", &kb) && kb.sym == 0xff61);
  CHECK(mwm_keybind_parse("Alt+Left", &kb) && kb.sym == 0xff51);
  CHECK(mwm_keybind_parse("Alt+Up", &kb) && kb.sym == 0xff52);
  CHECK(mwm_keybind_parse("Alt+Right", &kb) && kb.sym == 0xff53);
  CHECK(mwm_keybind_parse("Alt+Down", &kb) && kb.sym == 0xff54);
  CHECK(mwm_keybind_parse("Alt+Home", &kb) && kb.sym == 0xff50);
  CHECK(mwm_keybind_parse("Alt+End", &kb) && kb.sym == 0xff57);
  CHECK(mwm_keybind_parse("Alt+PageUp", &kb) && kb.sym == 0xff55);
  CHECK(mwm_keybind_parse("Alt+Page_Up", &kb) && kb.sym == 0xff55);
  CHECK(mwm_keybind_parse("Alt+PageDown", &kb) && kb.sym == 0xff56);
  CHECK(mwm_keybind_parse("Alt+Page_Down", &kb) && kb.sym == 0xff56);
  CHECK(mwm_keybind_parse("Alt+Minus", &kb) && kb.sym == '-');
  CHECK(mwm_keybind_parse("Alt+Equal", &kb) && kb.sym == '=');
  CHECK(mwm_keybind_parse("Alt+Plus", &kb) && kb.sym == '+');
  CHECK(mwm_keybind_parse("Alt+F1", &kb) && kb.sym == 0xffbe);
  CHECK(mwm_keybind_parse("Alt+F6", &kb) && kb.sym == 0xffc3);
  CHECK(mwm_keybind_parse("Alt+!", &kb) && kb.sym == '!');
  CHECK(mwm_keybind_parse("Alt+~", &kb) && kb.sym == '~');
  CHECK(mwm_keybind_parse("Alt+a", &kb) && kb.sym == 'a');
  CHECK(mwm_keybind_matches(MWM_MOD_ALT, 'A', &kb));
  CHECK(mwm_keybind_parse("Alt+Z", &kb) && kb.sym == 'z');
  CHECK(mwm_keybind_matches(MWM_MOD_ALT, 'Z', &kb));
  CHECK(mwm_keybind_parse("Alt+@", &kb) && kb.sym == '@' && mwm_keybind_matches(MWM_MOD_ALT, '@', &kb));
  CHECK(mwm_keybind_parse("Alt+[", &kb) && kb.sym == '[' && mwm_keybind_matches(MWM_MOD_ALT, '[', &kb));
  CHECK(!mwm_keybind_parse("Alt+\x7f", &kb));
  CHECK(!mwm_keybind_parse("Alt+\x1f", &kb));
  CHECK(!mwm_keybind_parse("Alt++A", &kb));

  /* Exact length boundary: 127 chars valid, 128 chars rejected */
  char exact127[128];
  memset(exact127, ' ', 126);
  exact127[126] = 'x';
  exact127[127] = '\0';
  CHECK(mwm_keybind_parse(exact127, &kb) && kb.sym == 'x' && kb.mods == 0);
  char exact128[129];
  memset(exact128, ' ', 127);
  exact128[127] = 'x';
  exact128[128] = '\0';
  CHECK(!mwm_keybind_parse(exact128, &kb));

  /* Invalid keybinds */
  CHECK(!mwm_keybind_parse(NULL, &kb));
  CHECK(!mwm_keybind_parse("", &kb));
  CHECK(!mwm_keybind_parse("Alt+Shift", &kb));
  CHECK(!mwm_keybind_parse("Alt+", &kb));
  CHECK(!mwm_keybind_parse("Alt+A+B", &kb));
  CHECK(!mwm_keybind_parse("Alt+NoSuchKey", &kb));
  CHECK(!mwm_keybind_parse("Alt+A", NULL));
  char long_kb[140];
  memset(long_kb, 'A', sizeof(long_kb) - 1);
  long_kb[sizeof(long_kb) - 1] = '\0';
  CHECK(!mwm_keybind_parse(long_kb, &kb));
  CHECK(!mwm_keybind_matches(0, 'a', NULL));
  kb.valid = false;
  CHECK(!mwm_keybind_matches(0, 'a', &kb));

  /* Modifier aliases and global keybind safety guard */
  CHECK(mwm_keybind_parse("Super_L+F", &kb) && kb.mods == MWM_MOD_LOGO && kb.sym == 'f');
  CHECK(mwm_keybind_is_safe_global(kb.mods, kb.sym));
  CHECK(mwm_keybind_parse("Alt_L+E", &kb) && kb.mods == MWM_MOD_ALT && kb.sym == 'e');
  CHECK(mwm_keybind_is_safe_global(kb.mods, kb.sym));
  CHECK(mwm_keybind_parse("Control_L+T", &kb) && kb.mods == MWM_MOD_CTRL && kb.sym == 't');
  CHECK(mwm_keybind_is_safe_global(kb.mods, kb.sym));
  CHECK(mwm_keybind_parse("Option+F", &kb) && kb.mods == MWM_MOD_ALT && kb.sym == 'f');
  CHECK(mwm_keybind_parse("Windows+E", &kb) && kb.mods == MWM_MOD_LOGO && kb.sym == 'e');
  CHECK(!mwm_keybind_parse("Mod+F", &kb));
  CHECK(!mwm_keybind_is_safe_global(0, 'f'));
  CHECK(!mwm_keybind_is_safe_global(MWM_MOD_SHIFT, 'f'));
  CHECK(!mwm_keybind_is_safe_global(0, 0x0020)); /* bare Space */
  CHECK(!mwm_keybind_is_safe_global(0, 0xff0d)); /* bare Return */
  CHECK(mwm_keybind_is_safe_global(0, 0xffbe));  /* F1 */
  CHECK(mwm_keybind_is_safe_global(0, 0xffc9));  /* F12 */
  CHECK(mwm_keybind_is_safe_global(0, 0xff61));  /* Print */
  CHECK(mwm_keybind_is_safe_global(0, 0x1008ff13u)); /* XF86AudioRaiseVolume */

  /* Format edge cases: NULL out, 0 cap, special key exact cap, modifier overflow */
  kb.valid = false;
  CHECK(!mwm_keybind_format(NULL, fmt, sizeof(fmt)));
  CHECK(!mwm_keybind_format(&kb, fmt, sizeof(fmt)));
  kb.valid = true;
  kb.mods = MWM_MOD_ALT;
  kb.sym = 'k';
  CHECK(!mwm_keybind_format(&kb, NULL, sizeof(fmt)));
  CHECK(!mwm_keybind_format(&kb, fmt, 0));
  CHECK(!mwm_keybind_format(&kb, fmt, 1));
  CHECK(!mwm_keybind_format(&kb, fmt, 5)); /* "Alt+K" needs 6 bytes */
  CHECK(mwm_keybind_format(&kb, fmt, 6) && strcmp(fmt, "Alt+K") == 0);
  kb.sym = '!'; /* printable non-alpha */
  CHECK(mwm_keybind_format(&kb, fmt, sizeof(fmt)) && strcmp(fmt, "Alt+!") == 0);
  kb.sym = '~';
  CHECK(mwm_keybind_format(&kb, fmt, sizeof(fmt)) && strcmp(fmt, "Alt+~") == 0);
  kb.sym = 0xff0d; /* "Alt+Return" = 10 chars -> cap 10 fails, 11 succeeds */
  CHECK(!mwm_keybind_format(&kb, fmt, 10));
  CHECK(mwm_keybind_format(&kb, fmt, 11) && strcmp(fmt, "Alt+Return") == 0);
  kb.mods = MWM_MOD_LOGO | MWM_MOD_CTRL | MWM_MOD_ALT | MWM_MOD_SHIFT;
  kb.sym = 'a'; /* "Super+Ctrl+Alt+Shift+A" = 22 chars */
  CHECK(!mwm_keybind_format(&kb, fmt, 6));
  CHECK(!mwm_keybind_format(&kb, fmt, 11));
  CHECK(!mwm_keybind_format(&kb, fmt, 15));
  CHECK(!mwm_keybind_format(&kb, fmt, 21));
  CHECK(mwm_keybind_format(&kb, fmt, 23) && strcmp(fmt, "Super+Ctrl+Alt+Shift+A") == 0);
  kb.sym = 0x10; /* non-printable unknown */
  CHECK(!mwm_keybind_format(&kb, fmt, sizeof(fmt)));
  kb.sym = 0x7f;
  CHECK(!mwm_keybind_format(&kb, fmt, sizeof(fmt)));

  /* Shell metacharacter detection (including nested quotes & trailing backslash) */
  CHECK(!mwm_cmd_needs_shell(NULL));
  CHECK(!mwm_cmd_needs_shell("foot -e htop"));
  CHECK(!mwm_cmd_needs_shell("mnotify --send 'a | b ; c' \"x > y\""));
  CHECK(!mwm_cmd_needs_shell("echo \"a'b|c\" 'x\"y;z'"));
  CHECK(!mwm_cmd_needs_shell("echo foo\\;bar"));
  CHECK(!mwm_cmd_needs_shell("echo foo\\"));
  CHECK(mwm_cmd_needs_shell("a | b"));
  CHECK(mwm_cmd_needs_shell("a ; b"));
  CHECK(mwm_cmd_needs_shell("a && b"));
  CHECK(mwm_cmd_needs_shell("a > /tmp/x"));
  CHECK(mwm_cmd_needs_shell("a < /tmp/x"));
  CHECK(mwm_cmd_needs_shell("echo $HOME"));
  CHECK(mwm_cmd_needs_shell("echo `id`"));
  CHECK(mwm_cmd_needs_shell("a\nb"));
  CHECK(mwm_cmd_needs_shell("(sub)"));
  CHECK(mwm_cmd_needs_shell("a)"));
  CHECK(mwm_cmd_needs_shell("ls *.c"));
  CHECK(mwm_cmd_needs_shell("ls ?.c"));

  /* Shell-free argv tokenizer */
  char storage[128];
  char *argv[8];
  int argc = mwm_tokenize_argv("  mnotify --send \"Hello \\\"World\\\"\" 'a\\b' foo\\ bar \"\" ", storage, sizeof(storage), argv, 8);
  CHECK(argc == 6);
  CHECK(strcmp(argv[0], "mnotify") == 0);
  CHECK(strcmp(argv[1], "--send") == 0);
  CHECK(strcmp(argv[2], "Hello \"World\"") == 0);
  CHECK(strcmp(argv[3], "a\\b") == 0);
  CHECK(strcmp(argv[4], "foo bar") == 0);
  CHECK(strcmp(argv[5], "") == 0);
  CHECK(argv[6] == NULL);

  CHECK(mwm_tokenize_argv("   ", storage, sizeof(storage), argv, 8) == 0);
  CHECK(mwm_tokenize_argv(NULL, storage, sizeof(storage), argv, 8) == -1);
  CHECK(mwm_tokenize_argv("a", NULL, sizeof(storage), argv, 8) == -1);
  CHECK(mwm_tokenize_argv("a", storage, 1, argv, 8) == -1);
  CHECK(mwm_tokenize_argv("a", storage, sizeof(storage), NULL, 8) == -1);
  CHECK(mwm_tokenize_argv("a", storage, sizeof(storage), argv, 1) == -1);
  CHECK(mwm_tokenize_argv("unclosed \"quote", storage, sizeof(storage), argv, 8) == -1);
  CHECK(mwm_tokenize_argv("unclosed 'quote", storage, sizeof(storage), argv, 8) == -1);
  CHECK(mwm_tokenize_argv("trailing\\", storage, sizeof(storage), argv, 8) == -1);
  CHECK(mwm_tokenize_argv("\"trailing\\", storage, sizeof(storage), argv, 8) == -1);
  /* Exact boundary: storage_cap == 2 fits 1-char arg, rejects 2-char arg */
  char cap2[2];
  CHECK(mwm_tokenize_argv("a", cap2, sizeof(cap2), argv, 4) == 1 && strcmp(argv[0], "a") == 0);
  CHECK(mwm_tokenize_argv("ab", cap2, sizeof(cap2), argv, 4) == -1);
  /* Overflow max_args and storage_cap */
  CHECK(mwm_tokenize_argv("a b c", storage, sizeof(storage), argv, 3) == -1);
  CHECK(mwm_tokenize_argv("a b", storage, sizeof(storage), argv, 3) == 2);
  char tiny_s[4];
  CHECK(mwm_tokenize_argv("abcd", tiny_s, sizeof(tiny_s), argv, 4) == -1);
  CHECK(mwm_tokenize_argv("abc", tiny_s, sizeof(tiny_s), argv, 4) == 1);
}

static void test_ipc_proto_and_socket_security(void) {
  /* MwmErr string mapping */
  CHECK(strcmp(mwm_err_str(MWM_OK), "ok") == 0);
  CHECK(strcmp(mwm_err_str(MWM_ERR_AUTH), "auth-denied") == 0);
  CHECK(strcmp(mwm_err_str(MWM_ERR_SANDBOX), "sandbox-violation") == 0);

  /* Bounded JSON builder: NULL/zero-cap safety + exact boundary + NULL strings */
  mwm_jb_init(NULL, NULL, 0);
  MwmJsonBuf jb;
  mwm_jb_init(&jb, NULL, 0);
  mwm_jb_ch(&jb, 'x');
  CHECK(!jb.truncated && jb.len == 0);
  char untouched[2] = {'K', '\0'};
  mwm_jb_init(&jb, untouched, 0);
  CHECK(untouched[0] == 'K'); /* cap == 0 must not overwrite storage[0] */
  char one[1] = {'Q'};
  mwm_jb_init(&jb, one, 1);
  CHECK(one[0] == '\0');
  mwm_jb_ch(&jb, 'x');
  CHECK(jb.truncated && one[0] == '\0');

  char jbuf[256];
  mwm_jb_init(&jb, jbuf, sizeof(jbuf));
  mwm_jb_raw(&jb, NULL);
  mwm_jb_ch(&jb, '{');
  bool first = true;
  mwm_jb_kv_str(&jb, &first, "msg", "a\"b\\c\nd\re\tf\x07\x1f ");
  mwm_jb_kv_str(&jb, NULL, "nul", NULL);
  mwm_jb_kv_bool(&jb, &first, "ok", true);
  mwm_jb_kv_bool(&jb, &first, "no", false);
  mwm_jb_kv_int(&jb, &first, "n", -42);
  mwm_jb_kv_u32(&jb, &first, "u", 99u);
  mwm_jb_kv_double(&jb, &first, "f", 1.25);
  mwm_jb_ch(&jb, '}');
  CHECK(!jb.truncated);
  CHECK(strstr(jbuf, "\"msg\":\"a\\\"b\\\\c\\nd\\re\\tf\\u0007\\u001f \"") != NULL);
  CHECK(strstr(jbuf, "\"nul\":\"\"") != NULL);
  CHECK(strstr(jbuf, "\"ok\":true,\"no\":false,\"n\":-42,\"u\":99,\"f\":1.250") != NULL);

  /* Truncation safety + exact fit boundaries */
  mwm_jb_raw(NULL, "x");
  mwm_jb_ch(NULL, 'x');
  char tiny[8];
  mwm_jb_init(&jb, tiny, sizeof(tiny));
  mwm_jb_raw(&jb, "0123456"); /* exact cap - 1 = 7 chars: must NOT truncate */
  CHECK(!jb.truncated && jb.len == 7 && strcmp(tiny, "0123456") == 0);
  mwm_jb_raw(&jb, "X"); /* len == cap - 1 -> avail == 0, truncates without over-write */
  CHECK(jb.truncated && jb.len == 7 && strcmp(tiny, "0123456") == 0);
  mwm_jb_init(&jb, tiny, sizeof(tiny));
  mwm_jb_raw(&jb, "0123456789");
  CHECK(jb.truncated && strlen(tiny) == 7 && strcmp(tiny, "0123456") == 0);
  mwm_jb_ch(&jb, 'Z');
  CHECK(strcmp(tiny, "0123456") == 0);
  char exact3[3];
  mwm_jb_init(&jb, exact3, sizeof(exact3));
  mwm_jb_ch(&jb, 'A');
  mwm_jb_ch(&jb, 'B');
  CHECK(!jb.truncated && strcmp(exact3, "AB") == 0);
  mwm_jb_ch(&jb, 'C');
  CHECK(jb.truncated && strcmp(exact3, "AB") == 0);

  /* Request parsing: JSON + all fallback fields & bool edge cases */
  MwmIpcRequest req;
  const char *j1 = "{\"cmd\":\"workspace_sandbox\",\"workspace\":3,\"mode\":\"ephemeral\",\"net\" : true}";
  CHECK(mwm_ipc_parse_request(j1, strlen(j1), &req) == MWM_OK);
  CHECK(req.kind == MWM_IPC_CMD_WORKSPACE_SANDBOX && req.has_int_val && req.int_val == 3);
  CHECK(strcmp(req.arg2, "ephemeral") == 0 && req.has_bool_val && req.bool_val == true);

  const char *j2 = "{\"op\":\"output_set\",\"name\":\"DP-1\",\"action\":\"1920x1080@60\",\"extra\":\"1.0\",\"enabled\" : false}";
  CHECK(mwm_ipc_parse_request(j2, strlen(j2), &req) == MWM_OK);
  CHECK(req.kind == MWM_IPC_CMD_OUTPUT_SET && strcmp(req.arg1, "DP-1") == 0 &&
        strcmp(req.arg2, "1920x1080@60") == 0 && strcmp(req.arg3, "1.0") == 0 &&
        req.has_bool_val && req.bool_val == false);

  const char *j3 = "{\"command\":\"wallpaper\",\"path\":\"/tmp/a.png\"}";
  CHECK(mwm_ipc_parse_request(j3, strlen(j3), &req) == MWM_OK);
  CHECK(req.kind == MWM_IPC_CMD_WALLPAPER && strcmp(req.arg1, "/tmp/a.png") == 0);

  const char *j4 = "{\"cmd\":\"backlight\",\"delta\":-5}";
  CHECK(mwm_ipc_parse_request(j4, strlen(j4), &req) == MWM_OK);
  CHECK(req.kind == MWM_IPC_CMD_BACKLIGHT && req.has_int_val && req.int_val == -5);

  const char *j5 = "{\"cmd\":\"exec\",\"arg\":\"foot\",\"action\":\"--hold\",\"net\":trueish}";
  CHECK(mwm_ipc_parse_request(j5, strlen(j5), &req) == MWM_OK);
  CHECK(req.kind == MWM_IPC_CMD_EXEC && strcmp(req.arg1, "foot") == 0 &&
        strcmp(req.arg2, "--hold") == 0 && !req.has_bool_val);

  const char *j6 = "{\"cmd\":\"media\",\"target\":\"spotify\",\"enabled\":falsehood}";
  CHECK(mwm_ipc_parse_request(j6, strlen(j6), &req) == MWM_OK);
  CHECK(req.kind == MWM_IPC_CMD_MEDIA && strcmp(req.arg1, "spotify") == 0 && !req.has_bool_val);

  const char *j7 = "{\"cmd\":\"media\",\"action\":\"next\",\"enabled\":123}";
  CHECK(mwm_ipc_parse_request(j7, strlen(j7), &req) == MWM_OK);
  CHECK(req.kind == MWM_IPC_CMD_MEDIA && strcmp(req.arg2, "next") == 0 && !req.has_bool_val);

  const char *j8 = "{\"cmd\":\"backlight\",\"value\":75,\"enabled\" \"true\"}";
  CHECK(mwm_ipc_parse_request(j8, strlen(j8), &req) == MWM_OK);
  CHECK(req.kind == MWM_IPC_CMD_BACKLIGHT && req.has_int_val && req.int_val == 75 && !req.has_bool_val);

  /* Decoy boolean key inside a JSON string literal must not spoof top-level bool fields */
  const char *j9 = "{\"cmd\":\"sandbox\",\"arg\":\"\\\"net\\\":true\",\"net\":false}";
  CHECK(mwm_ipc_parse_request(j9, strlen(j9), &req) == MWM_OK);
  CHECK(req.kind == MWM_IPC_CMD_WORKSPACE_SANDBOX && req.has_bool_val && !req.bool_val);
  const char *j10 = "{\"cmd\":\"sandbox\",\"arg\":\"\\\"enabled\\\":true\"}";
  CHECK(mwm_ipc_parse_request(j10, strlen(j10), &req) == MWM_OK);
  CHECK(req.kind == MWM_IPC_CMD_WORKSPACE_SANDBOX && !req.has_bool_val);

  /* Request parsing: plaintext & all command aliases + int bounds */
  CHECK(mwm_ipc_parse_request("status\r\n", 8, &req) == MWM_OK && req.kind == MWM_IPC_CMD_STATUS);
  CHECK(mwm_ipc_parse_request("get_status", 10, &req) == MWM_OK && req.kind == MWM_IPC_CMD_STATUS);
  CHECK(mwm_ipc_parse_request("get_workspaces", 14, &req) == MWM_OK && req.kind == MWM_IPC_CMD_WORKSPACES);
  CHECK(mwm_ipc_parse_request("workspaces", 10, &req) == MWM_OK && req.kind == MWM_IPC_CMD_WORKSPACES);
  CHECK(mwm_ipc_parse_request("outputs", 7, &req) == MWM_OK && req.kind == MWM_IPC_CMD_OUTPUTS);
  CHECK(mwm_ipc_parse_request("get_outputs", 11, &req) == MWM_OK && req.kind == MWM_IPC_CMD_OUTPUTS);
  CHECK(mwm_ipc_parse_request("set_output DP-1 1920x1080", 25, &req) == MWM_OK &&
        req.kind == MWM_IPC_CMD_OUTPUT_SET && strcmp(req.arg1, "DP-1") == 0 &&
        strcmp(req.arg2, "1920x1080") == 0);
  CHECK(mwm_ipc_parse_request("reload", 6, &req) == MWM_OK && req.kind == MWM_IPC_CMD_RELOAD);
  CHECK(mwm_ipc_parse_request("set_wallpaper /tmp/w.png", 24, &req) == MWM_OK && req.kind == MWM_IPC_CMD_WALLPAPER);
  CHECK(mwm_ipc_parse_request("workspace\t4  ", 13, &req) == MWM_OK && req.kind == MWM_IPC_CMD_WORKSPACE_SWITCH && req.has_int_val && req.int_val == 4);
  CHECK(mwm_ipc_parse_request("switch_workspace 1000000", 24, &req) == MWM_OK && req.has_int_val && req.int_val == 1000000);
  CHECK(mwm_ipc_parse_request("switch_workspace -1000000", 25, &req) == MWM_OK && req.has_int_val && req.int_val == -1000000);
  CHECK(mwm_ipc_parse_request("switch_workspace 1000001", 24, &req) == MWM_OK && !req.has_int_val);
  CHECK(mwm_ipc_parse_request("switch_workspace -1000001", 25, &req) == MWM_OK && !req.has_int_val);
  CHECK(mwm_ipc_parse_request("sandbox 2 ephemeral", 19, &req) == MWM_OK && req.kind == MWM_IPC_CMD_WORKSPACE_SANDBOX && req.int_val == 2 && strcmp(req.arg2, "ephemeral") == 0);
  CHECK(mwm_ipc_parse_request("sandbox_wipe 2", 14, &req) == MWM_OK && req.kind == MWM_IPC_CMD_SANDBOX_WIPE && req.int_val == 2);
  CHECK(mwm_ipc_parse_request("wipe_vault 3", 12, &req) == MWM_OK && req.kind == MWM_IPC_CMD_SANDBOX_WIPE && req.int_val == 3);
  CHECK(mwm_ipc_parse_request("brightness 50", 13, &req) == MWM_OK && req.kind == MWM_IPC_CMD_BACKLIGHT && req.has_int_val && req.int_val == 50);
  CHECK(mwm_ipc_parse_request("media next", 10, &req) == MWM_OK && req.kind == MWM_IPC_CMD_MEDIA && strcmp(req.arg1, "next") == 0 && !req.has_int_val);
  CHECK(mwm_ipc_parse_request("mpris prev", 10, &req) == MWM_OK && req.kind == MWM_IPC_CMD_MEDIA && strcmp(req.arg1, "prev") == 0);
  CHECK(mwm_ipc_parse_request("screenshot   region   /tmp/s.png", 32, &req) == MWM_OK &&
        req.kind == MWM_IPC_CMD_SCREENSHOT && strcmp(req.arg1, "region") == 0 &&
        strcmp(req.arg2, "/tmp/s.png") == 0);
  CHECK(mwm_ipc_parse_request("shot full", 9, &req) == MWM_OK && req.kind == MWM_IPC_CMD_SCREENSHOT);
  CHECK(mwm_ipc_parse_request("lock", 4, &req) == MWM_OK && req.kind == MWM_IPC_CMD_LOCK);
  CHECK(mwm_ipc_parse_request("exec foot", 9, &req) == MWM_OK && req.kind == MWM_IPC_CMD_EXEC && strcmp(req.arg1, "foot") == 0);

  /* Exact MWM_IPC_MAX_MSG_BYTES length succeeds */
  char max_msg[MWM_IPC_MAX_MSG_BYTES];
  memset(max_msg, ' ', sizeof(max_msg));
  memcpy(max_msg, "status", 6);
  CHECK(mwm_ipc_parse_request(max_msg, sizeof(max_msg), &req) == MWM_OK && req.kind == MWM_IPC_CMD_STATUS);

  /* Fault injection: NULL, empty, oversized, embedded NUL, control char, unknown cmd */
  CHECK(mwm_ipc_parse_request(NULL, 4, &req) == MWM_ERR_INVALID_ARG);
  CHECK(mwm_ipc_parse_request("status", 6, NULL) == MWM_ERR_INVALID_ARG);
  CHECK(mwm_ipc_parse_request("", 0, &req) == MWM_ERR_BOUNDS);
  CHECK(mwm_ipc_parse_request("status", MWM_IPC_MAX_MSG_BYTES + 1, &req) == MWM_ERR_BOUNDS);
  CHECK(mwm_ipc_parse_request("stat\0us", 7, &req) == MWM_ERR_PARSE);
  CHECK(mwm_ipc_parse_request("stat\x07us", 7, &req) == MWM_ERR_PARSE);
  CHECK(mwm_ipc_parse_request("stat\x1fus", 7, &req) == MWM_ERR_PARSE);
  CHECK(mwm_ipc_parse_request("   \n\t", 5, &req) == MWM_ERR_PARSE);
  CHECK(mwm_ipc_parse_request("{\"nocmd\":1}", 11, &req) == MWM_ERR_PARSE);
  CHECK(mwm_ipc_parse_request("{\"cmd\":\"nope\"}", 14, &req) == MWM_ERR_NOT_FOUND);
  CHECK(mwm_ipc_parse_request("bogus_cmd", 9, &req) == MWM_ERR_NOT_FOUND);

  /* Real UNIX socketpair test for SO_PEERCRED UID verification + bounded read/write */
  signal(SIGPIPE, SIG_IGN);
  int pipefd[2] = {-1, -1};
  if (pipe(pipefd) == 0) {
    CHECK(mwm_ipc_verify_peer_uid(pipefd[0], getuid(), NULL) == MWM_ERR_AUTH);
    close(pipefd[0]);
    close(pipefd[1]);
  }
  int sv[2] = {-1, -1};
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  if (sv[0] >= 0 && sv[1] >= 0) {
    pid_t peer_pid = 0;
    CHECK(mwm_ipc_verify_peer_uid(-1, getuid(), &peer_pid) == MWM_ERR_INVALID_ARG);
    CHECK(mwm_ipc_verify_peer_uid(sv[0], getuid(), NULL) == MWM_OK);
    CHECK(mwm_ipc_verify_peer_uid(sv[0], getuid(), &peer_pid) == MWM_OK);
    CHECK(peer_pid == getpid());
    CHECK(mwm_ipc_verify_peer_uid(sv[0], getuid() + 1, &peer_pid) == MWM_ERR_AUTH);

    const char *wire = "status\n";
    CHECK(mwm_ipc_write_all(-1, wire, 7) == MWM_ERR_INVALID_ARG);
    CHECK(mwm_ipc_write_all(sv[1], NULL, 4) == MWM_ERR_INVALID_ARG);
    CHECK(mwm_ipc_write_all(sv[1], NULL, 0) == MWM_OK);
    CHECK(mwm_ipc_write_all(sv[1], wire, strlen(wire)) == MWM_OK);

    char rbuf[64];
    size_t rlen = 0;
    CHECK(mwm_ipc_read_bounded(-1, rbuf, sizeof(rbuf), 50, &rlen) == MWM_ERR_INVALID_ARG);
    CHECK(mwm_ipc_read_bounded(sv[0], NULL, sizeof(rbuf), 50, &rlen) == MWM_ERR_INVALID_ARG);
    CHECK(mwm_ipc_read_bounded(sv[0], rbuf, sizeof(rbuf), 50, NULL) == MWM_ERR_INVALID_ARG);
    CHECK(mwm_ipc_read_bounded(sv[0], rbuf, 1, 50, &rlen) == MWM_ERR_INVALID_ARG);
    CHECK(mwm_ipc_read_bounded(sv[0], rbuf, sizeof(rbuf), 100, &rlen) == MWM_OK);
    CHECK(rlen == 7 && strcmp(rbuf, "status\n") == 0);

    /* Timeout on empty socket returns MWM_ERR_PARSE */
    CHECK(mwm_ipc_read_bounded(sv[0], rbuf, sizeof(rbuf), 5, &rlen) == MWM_ERR_PARSE);
    CHECK(rlen == 0);

    /* Exact cap == 2 reads 1 byte; oversized message caps strictly at cap - 1 */
    const char *big = "0123456789ABCDEF\n";
    CHECK(mwm_ipc_write_all(sv[1], big, strlen(big)) == MWM_OK);
    char two_rbuf[2];
    CHECK(mwm_ipc_read_bounded(sv[0], two_rbuf, sizeof(two_rbuf), 100, &rlen) == MWM_OK);
    CHECK(rlen == 1 && strcmp(two_rbuf, "0") == 0);
    char small_rbuf[6];
    CHECK(mwm_ipc_read_bounded(sv[0], small_rbuf, sizeof(small_rbuf), 100, &rlen) == MWM_OK);
    CHECK(rlen == 5 && strcmp(small_rbuf, "12345") == 0);
    /* Drain remaining bytes to newline */
    CHECK(mwm_ipc_read_bounded(sv[0], rbuf, sizeof(rbuf), 100, &rlen) == MWM_OK);

    /* EOF after partial payload without newline succeeds; immediate EOF returns MWM_ERR_PARSE */
    CHECK(mwm_ipc_write_all(sv[1], "abc", 3) == MWM_OK);
    shutdown(sv[1], SHUT_WR);
    CHECK(mwm_ipc_read_bounded(sv[0], rbuf, sizeof(rbuf), 100, &rlen) == MWM_OK);
    CHECK(rlen == 3 && strcmp(rbuf, "abc") == 0);
    CHECK(mwm_ipc_read_bounded(sv[0], rbuf, sizeof(rbuf), 100, &rlen) == MWM_ERR_PARSE);
    CHECK(rlen == 0);

    close(sv[0]);
    /* Reading from closed fd returns MWM_ERR_IO; writing to closed peer returns MWM_ERR_IO */
    CHECK(mwm_ipc_read_bounded(sv[0], rbuf, sizeof(rbuf), 10, &rlen) == MWM_ERR_IO);
    CHECK(mwm_ipc_write_all(sv[1], "hi", 2) == MWM_ERR_IO);
    close(sv[1]);
  }
}

static void test_backlight_and_mpris(const char *tmp_root) {
  /* Perceptual backlight math + boundary clamps */
  CHECK(mwm_backlight_pct_from_raw(0, 1000) == 0);
  CHECK(mwm_backlight_pct_from_raw(-5, 1000) == 0);
  CHECK(mwm_backlight_pct_from_raw(1000, 1000) == 100);
  CHECK(mwm_backlight_pct_from_raw(1500, 1000) == 100);
  CHECK(mwm_backlight_pct_from_raw(999, 1000) == 100);
  CHECK(mwm_backlight_pct_from_raw(500, 1000) == 50);
  CHECK(mwm_backlight_pct_from_raw(1, 10000) == 1);
  CHECK(mwm_backlight_pct_from_raw(50, 0) == 0);
  CHECK(mwm_backlight_pct_from_raw(50, -10) == 0);

  CHECK(mwm_backlight_raw_from_pct(0, 1000) == 0);
  CHECK(mwm_backlight_raw_from_pct(-5, 1000) == 0);
  CHECK(mwm_backlight_raw_from_pct(100, 1000) == 1000);
  CHECK(mwm_backlight_raw_from_pct(150, 1000) == 1000);
  CHECK(mwm_backlight_raw_from_pct(50, 1000) == 500);
  CHECK(mwm_backlight_raw_from_pct(1, 10) == 1); /* pct > 0 clamps raw >= 1 */
  CHECK(mwm_backlight_raw_from_pct(50, 0) == 0);
  CHECK(mwm_backlight_raw_from_pct(50, -5) == 0);

  CHECK(mwm_backlight_step_raw(500, 0, 5) == 0);
  CHECK(mwm_backlight_step_raw(500, -10, 5) == 0);
  CHECK(mwm_backlight_step_raw(-10, 1000, 0) == 0);
  CHECK(mwm_backlight_step_raw(1200, 1000, 0) == 1000);
  CHECK(mwm_backlight_step_raw(500, 1000, 0) == 500);
  long up = mwm_backlight_step_raw(200, 1000, 5);
  CHECK(up > 235 && up < 255); /* gamma 1.8 curve step up from 20% */
  long down = mwm_backlight_step_raw(up, 1000, -5);
  CHECK(down == 200);
  /* Floor calculation boundary (max == 50 -> floor 1, max == 100 -> floor 1, max == 200 -> floor 2) */
  CHECK(mwm_backlight_step_raw(10, 50, -90) == 1);
  CHECK(mwm_backlight_step_raw(10, 100, -90) == 1);
  CHECK(mwm_backlight_step_raw(10, 200, -90) == 2);
  /* Guaranteed monotonic +1/-1 on small panels and floor >= 1% */
  CHECK(mwm_backlight_step_raw(50, 1000, -90) == 10);
  CHECK(mwm_backlight_step_raw(999, 1000, 50) == 1000);
  CHECK(mwm_backlight_step_raw(1, 20, -10) == 1);
  CHECK(mwm_backlight_step_raw(2, 20, -1) == 1);
  CHECK(mwm_backlight_step_raw(1, 20, 1) == 2);
  CHECK(mwm_backlight_step_raw(1, 2, 1) == 2); /* triggers delta>0 && target<=current && current<max */
  CHECK(mwm_backlight_step_raw(2, 3, -1) == 1); /* triggers delta<0 && target>=current && current>1 */
  CHECK(mwm_backlight_step_raw(2, 2, 1) == 2);
  CHECK(mwm_backlight_step_raw(99, 100, 1) == 100);
  CHECK(mwm_backlight_step_raw(2, 100, -1) == 1);

  /* Empty backlight root returns MWM_ERR_NOT_FOUND */
  char empty_bl[512];
  snprintf(empty_bl, sizeof(empty_bl), "%s/empty_backlight", tmp_root);
  CHECK(modernwm_mkdir_p(empty_bl));
  MwmBacklightInfo info;
  CHECK(mwm_backlight_probe(empty_bl, &info) == MWM_ERR_NOT_FOUND);
  CHECK(mwm_backlight_adjust(empty_bl, 5, &info) == MWM_ERR_NOT_FOUND);
  CHECK(mwm_backlight_set_pct(empty_bl, 50, &info) == MWM_ERR_NOT_FOUND);

  /* Test priority ordering: raw > platform > unknown, tie-break by larger max_brightness, skip corrupt entries */
  char bl_prio[512], d1[600], d2[600], d3[600], d4[600], d5[600], d6[600], p[640];
  snprintf(bl_prio, sizeof(bl_prio), "%s/sys_bl_prio", tmp_root);
  snprintf(d1, sizeof(d1), "%s/weird_bl", bl_prio);
  snprintf(d2, sizeof(d2), "%s/plat_bl", bl_prio);
  snprintf(d3, sizeof(d3), "%s/bad_zero", bl_prio);
  snprintf(d4, sizeof(d4), "%s/bad_neg", bl_prio);
  snprintf(d5, sizeof(d5), "%s/bad_nan", bl_prio);
  snprintf(d6, sizeof(d6), "%s/bad_empty", bl_prio);
  CHECK(modernwm_mkdir_p(d1) && modernwm_mkdir_p(d2) && modernwm_mkdir_p(d3) &&
        modernwm_mkdir_p(d4) && modernwm_mkdir_p(d5) && modernwm_mkdir_p(d6));

  /* Corrupt entries must be ignored (max==0, cur<0, non-numeric, empty max, empty cur, missing cur) */
  char d7[600], d8[600];
  snprintf(d7, sizeof(d7), "%s/bad_empty_cur", bl_prio);
  snprintf(d8, sizeof(d8), "%s/bad_missing_cur", bl_prio);
  CHECK(modernwm_mkdir_p(d7) && modernwm_mkdir_p(d8));
  snprintf(p, sizeof(p), "%s/max_brightness", d3); CHECK(write_bytes(p, "0\n", 2));
  snprintf(p, sizeof(p), "%s/brightness", d3); CHECK(write_bytes(p, "0\n", 2));
  snprintf(p, sizeof(p), "%s/max_brightness", d4); CHECK(write_bytes(p, "100\n", 4));
  snprintf(p, sizeof(p), "%s/brightness", d4); CHECK(write_bytes(p, "-5\n", 3));
  snprintf(p, sizeof(p), "%s/max_brightness", d5); CHECK(write_bytes(p, "100\n", 4));
  snprintf(p, sizeof(p), "%s/brightness", d5); CHECK(write_bytes(p, "abc\n", 4));
  snprintf(p, sizeof(p), "%s/max_brightness", d6); CHECK(write_bytes(p, "", 0));
  snprintf(p, sizeof(p), "%s/brightness", d6); CHECK(write_bytes(p, "10\n", 3));
  snprintf(p, sizeof(p), "%s/type", d7); CHECK(write_bytes(p, "firmware\n", 9));
  snprintf(p, sizeof(p), "%s/max_brightness", d7); CHECK(write_bytes(p, "99999\n", 6));
  snprintf(p, sizeof(p), "%s/brightness", d7); CHECK(write_bytes(p, "", 0));
  snprintf(p, sizeof(p), "%s/type", d8); CHECK(write_bytes(p, "firmware\n", 9));
  snprintf(p, sizeof(p), "%s/max_brightness", d8); CHECK(write_bytes(p, "99999\n", 6));

  /* Unknown type (prio 0) alone succeeds even with cur == 0 */
  snprintf(p, sizeof(p), "%s/type", d1); CHECK(write_bytes(p, "weird\n", 6));
  snprintf(p, sizeof(p), "%s/max_brightness", d1); CHECK(write_bytes(p, "9999\n", 5));
  snprintf(p, sizeof(p), "%s/brightness", d1); CHECK(write_bytes(p, "0\n", 2));
  CHECK(mwm_backlight_probe(bl_prio, &info) == MWM_OK);
  CHECK(strcmp(info.device, "weird_bl") == 0 && info.current == 0 && info.percent == 0);

  /* Explicit platform type (prio 1) beats unknown (prio 0) even with smaller max */
  snprintf(p, sizeof(p), "%s/type", d2); CHECK(write_bytes(p, "platform\n", 9));
  snprintf(p, sizeof(p), "%s/max_brightness", d2); CHECK(write_bytes(p, "100\n", 4));
  snprintf(p, sizeof(p), "%s/brightness", d2); CHECK(write_bytes(p, "50\n", 3));
  CHECK(mwm_backlight_probe(bl_prio, &info) == MWM_OK);
  CHECK(strcmp(info.device, "plat_bl") == 0);

  /* Missing/empty type file defaults to prio 1 -> tie-breaks against platform via larger max */
  char d_notype[600];
  snprintf(d_notype, sizeof(d_notype), "%s/notype_bl", bl_prio);
  CHECK(modernwm_mkdir_p(d_notype));
  snprintf(p, sizeof(p), "%s/type", d_notype); CHECK(write_bytes(p, "", 0));
  snprintf(p, sizeof(p), "%s/max_brightness", d_notype); CHECK(write_bytes(p, "200\n", 4));
  snprintf(p, sizeof(p), "%s/brightness", d_notype); CHECK(write_bytes(p, "100\n", 4));
  CHECK(mwm_backlight_probe(bl_prio, &info) == MWM_OK);
  CHECK(strcmp(info.device, "notype_bl") == 0 && info.max == 200);

  /* Raw beats platform; tie-break in BOTH directory name orderings picks larger max_brightness */
  for (int ord = 0; ord < 2; ord++) {
    char bl_tie[512], da[600], db[600];
    snprintf(bl_tie, sizeof(bl_tie), "%s/sys_bl_tie_%d", tmp_root, ord);
    snprintf(da, sizeof(da), "%s/aa_dev", bl_tie);
    snprintf(db, sizeof(db), "%s/zz_dev", bl_tie);
    CHECK(modernwm_mkdir_p(da) && modernwm_mkdir_p(db));
    const char *big_d = (ord == 0) ? da : db;
    const char *sml_d = (ord == 0) ? db : da;
    snprintf(p, sizeof(p), "%s/type", big_d); CHECK(write_bytes(p, "raw\n", 4));
    snprintf(p, sizeof(p), "%s/max_brightness", big_d); CHECK(write_bytes(p, "2000\n", 5));
    snprintf(p, sizeof(p), "%s/brightness", big_d); CHECK(write_bytes(p, "1000\n", 5));
    snprintf(p, sizeof(p), "%s/type", sml_d); CHECK(write_bytes(p, "raw\n", 4));
    snprintf(p, sizeof(p), "%s/max_brightness", sml_d); CHECK(write_bytes(p, "500\n", 4));
    snprintf(p, sizeof(p), "%s/brightness", sml_d); CHECK(write_bytes(p, "250\n", 4));
    CHECK(mwm_backlight_probe(bl_tie, &info) == MWM_OK);
    CHECK(info.max == 2000 && strcmp(info.device, (ord == 0) ? "aa_dev" : "zz_dev") == 0);
  }
  /* NULL/empty sysfs_root falls back cleanly to /sys/class/backlight (must not crash) */
  MwmErr def_err = mwm_backlight_probe(NULL, &info);
  CHECK(def_err == MWM_OK || def_err == MWM_ERR_NOT_FOUND);
  def_err = mwm_backlight_probe("", &info);
  CHECK(def_err == MWM_OK || def_err == MWM_ERR_NOT_FOUND);

  /* Fake sysfs backlight directory test (firmware > raw > platform priority) */
  char bl_root[512], d_plat[600], d_raw[600], d_fw[600];
  snprintf(bl_root, sizeof(bl_root), "%s/sys_backlight", tmp_root);
  snprintf(d_plat, sizeof(d_plat), "%s/acpi_video0", bl_root);
  snprintf(d_raw, sizeof(d_raw), "%s/intel_backlight", bl_root);
  snprintf(d_fw, sizeof(d_fw), "%s/amdgpu_bl0", bl_root);
  CHECK(modernwm_mkdir_p(d_plat));
  CHECK(modernwm_mkdir_p(d_raw));
  CHECK(modernwm_mkdir_p(d_fw));

  snprintf(p, sizeof(p), "%s/type", d_plat); CHECK(write_bytes(p, "platform\n", 9));
  snprintf(p, sizeof(p), "%s/max_brightness", d_plat); CHECK(write_bytes(p, "100\n", 4));
  snprintf(p, sizeof(p), "%s/brightness", d_plat); CHECK(write_bytes(p, "50\n", 3));

  snprintf(p, sizeof(p), "%s/type", d_raw); CHECK(write_bytes(p, "raw\n", 4));
  snprintf(p, sizeof(p), "%s/max_brightness", d_raw); CHECK(write_bytes(p, "1000\n", 5));
  snprintf(p, sizeof(p), "%s/brightness", d_raw); CHECK(write_bytes(p, "400\n", 4));

  snprintf(p, sizeof(p), "%s/type", d_fw); CHECK(write_bytes(p, "firmware\n", 9));
  snprintf(p, sizeof(p), "%s/max_brightness", d_fw); CHECK(write_bytes(p, "500\n", 4));
  snprintf(p, sizeof(p), "%s/brightness", d_fw); CHECK(write_bytes(p, "250\n", 4));

  CHECK(mwm_backlight_probe(bl_root, NULL) == MWM_ERR_INVALID_ARG);
  CHECK(mwm_backlight_probe("/no/such/backlight/root", &info) == MWM_ERR_NOT_FOUND);
  CHECK(mwm_backlight_probe(bl_root, &info) == MWM_OK);
  CHECK(strcmp(info.device, "amdgpu_bl0") == 0 && info.current == 250 && info.max == 500 && info.percent == 50);

  long expected_up = mwm_backlight_step_raw(250, 500, 10);
  CHECK(mwm_backlight_adjust(bl_root, 10, &info) == MWM_OK);
  CHECK(info.current == expected_up && info.percent == mwm_backlight_pct_from_raw(expected_up, 500));
  /* NULL out_after still succeeds and writes to disk */
  CHECK(mwm_backlight_adjust(bl_root, -10, NULL) == MWM_OK);
  CHECK(mwm_backlight_probe(bl_root, &info) == MWM_OK && info.current == 250);

  CHECK(mwm_backlight_set_pct(bl_root, 0, &info) == MWM_ERR_BOUNDS);
  CHECK(mwm_backlight_set_pct(bl_root, 101, &info) == MWM_ERR_BOUNDS);
  CHECK(mwm_backlight_set_pct(bl_root, 80, &info) == MWM_OK);
  CHECK(info.current == 400 && info.percent == 80);
  CHECK(mwm_backlight_set_pct(bl_root, 1, NULL) == MWM_OK);
  CHECK(mwm_backlight_probe(bl_root, &info) == MWM_OK && info.current == 5 && info.percent == 1);
  CHECK(mwm_backlight_set_pct(bl_root, 100, &info) == MWM_OK && info.current == 500 && info.percent == 100);

  /* MPRIS action parser & method name mapping */
  MwmMprisAction act = MWM_MPRIS_STOP;
  CHECK(mwm_mpris_parse_action("play-pause", &act) && act == MWM_MPRIS_PLAY_PAUSE);
  CHECK(mwm_mpris_parse_action("toggle", &act) && act == MWM_MPRIS_PLAY_PAUSE);
  CHECK(mwm_mpris_parse_action("playpause", &act) && act == MWM_MPRIS_PLAY_PAUSE);
  CHECK(mwm_mpris_parse_action("next", &act) && act == MWM_MPRIS_NEXT);
  CHECK(mwm_mpris_parse_action("prev", &act) && act == MWM_MPRIS_PREVIOUS);
  CHECK(mwm_mpris_parse_action("previous", &act) && act == MWM_MPRIS_PREVIOUS);
  CHECK(mwm_mpris_parse_action("stop", &act) && act == MWM_MPRIS_STOP);
  CHECK(!mwm_mpris_parse_action("rewind", &act));
  CHECK(!mwm_mpris_parse_action(NULL, &act));
  CHECK(!mwm_mpris_parse_action("", &act));
  CHECK(!mwm_mpris_parse_action("next", NULL));

  CHECK(strcmp(mwm_mpris_method_name(MWM_MPRIS_PLAY_PAUSE), "PlayPause") == 0);
  CHECK(strcmp(mwm_mpris_method_name(MWM_MPRIS_NEXT), "Next") == 0);
  CHECK(strcmp(mwm_mpris_method_name(MWM_MPRIS_PREVIOUS), "Previous") == 0);
  CHECK(strcmp(mwm_mpris_method_name(MWM_MPRIS_STOP), "Stop") == 0);
  CHECK(strcmp(mwm_mpris_method_name((MwmMprisAction)99), "PlayPause") == 0);
  char player[32] = "stale";
#ifndef MODERNWM_HAS_SYSTEMD
  CHECK(mwm_mpris_send(MWM_MPRIS_PLAY_PAUSE, NULL, 0) == MWM_ERR_UNSUPPORTED);
  CHECK(mwm_mpris_send(MWM_MPRIS_PLAY_PAUSE, player, 0) == MWM_ERR_UNSUPPORTED);
  CHECK(strcmp(player, "stale") == 0);
  CHECK(mwm_mpris_send(MWM_MPRIS_PLAY_PAUSE, player, sizeof(player)) == MWM_ERR_UNSUPPORTED);
  CHECK(player[0] == '\0');
#else
  MwmError mr = mwm_mpris_send(MWM_MPRIS_PLAY_PAUSE, player, sizeof(player));
  CHECK(mr == MWM_OK || mr == MWM_ERR_NOT_FOUND || mr == MWM_ERR_IO);
#endif
}

static void test_sandbox_policy_and_wipe(const char *tmp_root) {
  /* Mode & clipboard string conversion */
  CHECK(mwm_sandbox_parse_mode(NULL) == MWM_SANDBOX_OFF);
  CHECK(mwm_sandbox_parse_mode("") == MWM_SANDBOX_OFF);
  CHECK(mwm_sandbox_parse_mode("off") == MWM_SANDBOX_OFF);
  CHECK(mwm_sandbox_parse_mode("unknown") == MWM_SANDBOX_OFF);
  CHECK(mwm_sandbox_parse_mode("ephemeral") == MWM_SANDBOX_EPHEMERAL);
  CHECK(mwm_sandbox_parse_mode("disposable") == MWM_SANDBOX_EPHEMERAL);
  CHECK(mwm_sandbox_parse_mode("tmp") == MWM_SANDBOX_EPHEMERAL);
  CHECK(mwm_sandbox_parse_mode("on") == MWM_SANDBOX_EPHEMERAL);
  CHECK(mwm_sandbox_parse_mode("true") == MWM_SANDBOX_EPHEMERAL);
  CHECK(mwm_sandbox_parse_mode("persistent") == MWM_SANDBOX_PERSISTENT);
  CHECK(mwm_sandbox_parse_mode("vault") == MWM_SANDBOX_PERSISTENT);

  CHECK(strcmp(mwm_sandbox_mode_str(MWM_SANDBOX_OFF), "off") == 0);
  CHECK(strcmp(mwm_sandbox_mode_str(MWM_SANDBOX_EPHEMERAL), "ephemeral") == 0);
  CHECK(strcmp(mwm_sandbox_mode_str(MWM_SANDBOX_PERSISTENT), "persistent") == 0);
  CHECK(strcmp(mwm_sandbox_mode_str((MwmSandboxMode)99), "off") == 0);

  CHECK(mwm_sandbox_parse_clipboard(NULL) == MWM_CLIP_ISOLATED);
  CHECK(mwm_sandbox_parse_clipboard("") == MWM_CLIP_ISOLATED);
  CHECK(mwm_sandbox_parse_clipboard("isolated") == MWM_CLIP_ISOLATED);
  CHECK(mwm_sandbox_parse_clipboard("oneway") == MWM_CLIP_ONEWAY_PASTE);
  CHECK(mwm_sandbox_parse_clipboard("one-way") == MWM_CLIP_ONEWAY_PASTE);
  CHECK(mwm_sandbox_parse_clipboard("oneway-paste") == MWM_CLIP_ONEWAY_PASTE);
  CHECK(mwm_sandbox_parse_clipboard("shared") == MWM_CLIP_SHARED);
  CHECK(strcmp(mwm_sandbox_clipboard_str(MWM_CLIP_ISOLATED), "isolated") == 0);
  CHECK(strcmp(mwm_sandbox_clipboard_str(MWM_CLIP_ONEWAY_PASTE), "oneway-paste") == 0);
  CHECK(strcmp(mwm_sandbox_clipboard_str(MWM_CLIP_SHARED), "shared") == 0);
  CHECK(strcmp(mwm_sandbox_clipboard_str((MwmSandboxClipboard)99), "isolated") == 0);

  /* Forbidden host paths & traversal defense */
  CHECK(mwm_sandbox_is_forbidden_host_path(NULL));
  CHECK(mwm_sandbox_is_forbidden_host_path("relative/path"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/.."));
  CHECK(mwm_sandbox_is_forbidden_host_path("/tmp/a/../b"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/tmp/.."));
  CHECK(!mwm_sandbox_is_forbidden_host_path("/tmp/..hidden"));
  CHECK(!mwm_sandbox_is_forbidden_host_path("/tmp/name.."));
  CHECK(mwm_sandbox_is_forbidden_host_path("/home/u/.ssh"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/home/u/.ssh/id_ed25519"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/home/u/.gnupg/secring"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/home/u/.aws/credentials"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/home/u/.kube/config"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/home/u/.local/share/keyrings/login.keyring"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/home/u/.config/modernwm/modernwm.config"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/run/user/1000/modernwm-ipc.sock"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/run/user/1000/modernwm-ipc-12345.sock"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/tmp/modernwm-ipc-99.sock"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/etc/shadow"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/etc/gshadow"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/proc/kcore"));
  CHECK(!mwm_sandbox_is_forbidden_host_path("/etc/shadow2"));
  CHECK(!mwm_sandbox_is_forbidden_host_path("/tmp/sandboxes/ephemeral/ws-1"));
  CHECK(!mwm_sandbox_is_forbidden_host_path("/home/u/.ssh_notes/readme"));

  /* Policy init & validation */
  mwm_sandbox_policy_init(NULL, 0, MWM_SANDBOX_OFF);
  MwmSandboxPolicy pol;
  mwm_sandbox_policy_init(&pol, 0, MWM_SANDBOX_OFF);
  CHECK(mwm_sandbox_policy_validate(&pol) == MWM_OK);
  pol.workspace_idx = MODERNWM_MAX_WORKSPACES - 1;
  CHECK(mwm_sandbox_policy_validate(&pol) == MWM_OK);

  mwm_sandbox_policy_init(&pol, 2, MWM_SANDBOX_EPHEMERAL);
  CHECK(pol.workspace_idx == 2 && pol.mode == MWM_SANDBOX_EPHEMERAL && !pol.net_enabled && pol.gpu_enabled);
  CHECK(mwm_sandbox_policy_validate(NULL) == MWM_ERR_INVALID_ARG);
  CHECK(mwm_sandbox_policy_validate(&pol) == MWM_ERR_SANDBOX); /* empty vault_dir */

  pol.workspace_idx = -1;
  CHECK(mwm_sandbox_policy_validate(&pol) == MWM_ERR_BOUNDS);
  pol.workspace_idx = MODERNWM_MAX_WORKSPACES;
  CHECK(mwm_sandbox_policy_validate(&pol) == MWM_ERR_BOUNDS);
  pol.workspace_idx = 2;

  modernwm_safe_copy(pol.vault_dir, sizeof(pol.vault_dir), "/");
  CHECK(mwm_sandbox_policy_validate(&pol) == MWM_ERR_SANDBOX);
  modernwm_safe_copy(pol.vault_dir, sizeof(pol.vault_dir), "/home/u/.ssh");
  CHECK(mwm_sandbox_policy_validate(&pol) == MWM_ERR_SANDBOX);

  char resolved[512];
  CHECK(mwm_sandbox_resolve_vault_dir(tmp_root, 2, MWM_SANDBOX_EPHEMERAL, resolved, sizeof(resolved)) == MWM_OK);
  CHECK(strstr(resolved, "/sandboxes/ephemeral/ws-3") != NULL);
  CHECK(mwm_sandbox_resolve_vault_dir(tmp_root, 0, MWM_SANDBOX_PERSISTENT, resolved, sizeof(resolved)) == MWM_OK);
  CHECK(strstr(resolved, "/sandboxes/vaults/ws-1") != NULL);
  CHECK(mwm_sandbox_resolve_vault_dir(tmp_root, MODERNWM_MAX_WORKSPACES - 1, MWM_SANDBOX_PERSISTENT, resolved, sizeof(resolved)) == MWM_OK);
  CHECK(mwm_sandbox_resolve_vault_dir(NULL, 0, MWM_SANDBOX_EPHEMERAL, resolved, sizeof(resolved)) == MWM_OK);
  CHECK(strstr(resolved, "/sandboxes/ephemeral/ws-1") != NULL);
  CHECK(mwm_sandbox_resolve_vault_dir("relative/base", 0, MWM_SANDBOX_EPHEMERAL, resolved, sizeof(resolved)) == MWM_OK);
  CHECK(mwm_sandbox_resolve_vault_dir(tmp_root, 0, MWM_SANDBOX_OFF, resolved, sizeof(resolved)) == MWM_OK && resolved[0] == '\0');
  CHECK(mwm_sandbox_resolve_vault_dir("/tmp/../escape", 0, MWM_SANDBOX_EPHEMERAL, resolved, sizeof(resolved)) == MWM_ERR_SANDBOX);
  CHECK(mwm_sandbox_resolve_vault_dir(tmp_root, -1, MWM_SANDBOX_EPHEMERAL, resolved, sizeof(resolved)) == MWM_ERR_BOUNDS);
  CHECK(mwm_sandbox_resolve_vault_dir(tmp_root, MODERNWM_MAX_WORKSPACES, MWM_SANDBOX_EPHEMERAL, resolved, sizeof(resolved)) == MWM_ERR_BOUNDS);
  CHECK(mwm_sandbox_resolve_vault_dir(tmp_root, 0, MWM_SANDBOX_EPHEMERAL, NULL, sizeof(resolved)) == MWM_ERR_INVALID_ARG);
  CHECK(mwm_sandbox_resolve_vault_dir(tmp_root, 0, MWM_SANDBOX_EPHEMERAL, resolved, 31) == MWM_ERR_INVALID_ARG);
  char short_res[32];
  CHECK(mwm_sandbox_resolve_vault_dir(tmp_root, 0, MWM_SANDBOX_EPHEMERAL, short_res, sizeof(short_res)) == MWM_ERR_BOUNDS);

  /* Valid policy + Landlock allowlist rule generation */
  CHECK(mwm_sandbox_resolve_vault_dir(tmp_root, 2, MWM_SANDBOX_EPHEMERAL, pol.vault_dir, sizeof(pol.vault_dir)) == MWM_OK);
  pol.wayland_socket[0] = '\0';
  CHECK(mwm_sandbox_policy_validate(&pol) == MWM_OK);
  modernwm_safe_copy(pol.wayland_socket, sizeof(pol.wayland_socket), "/run/user/1000/modernwm-sb-ws3.sock");
  CHECK(mwm_sandbox_policy_validate(&pol) == MWM_OK);

  /* Bad wayland_socket rejected (host wayland/pipewire/pulse/at-spi/keyring & IPC sockets) */
  modernwm_safe_copy(pol.wayland_socket, sizeof(pol.wayland_socket), "/run/user/1000/wayland-1");
  CHECK(mwm_sandbox_policy_validate(&pol) == MWM_ERR_SANDBOX);
  modernwm_safe_copy(pol.wayland_socket, sizeof(pol.wayland_socket), "/run/user/1000/pipewire-0-manager");
  CHECK(mwm_sandbox_policy_validate(&pol) == MWM_ERR_SANDBOX);
  modernwm_safe_copy(pol.wayland_socket, sizeof(pol.wayland_socket), "/run/user/1000/pulse/native");
  CHECK(mwm_sandbox_policy_validate(&pol) == MWM_ERR_SANDBOX);
  modernwm_safe_copy(pol.wayland_socket, sizeof(pol.wayland_socket), "/run/user/1000/at-spi/bus");
  CHECK(mwm_sandbox_policy_validate(&pol) == MWM_ERR_SANDBOX);
  modernwm_safe_copy(pol.wayland_socket, sizeof(pol.wayland_socket), "/run/user/1000/keyring/control");
  CHECK(mwm_sandbox_policy_validate(&pol) == MWM_ERR_SANDBOX);
  modernwm_safe_copy(pol.wayland_socket, sizeof(pol.wayland_socket), "/run/user/1000/modernwm-ipc.sock");
  CHECK(mwm_sandbox_policy_validate(&pol) == MWM_ERR_SANDBOX);
  modernwm_safe_copy(pol.wayland_socket, sizeof(pol.wayland_socket), "/run/user/1000/modernwm-ipc-4242.sock");
  CHECK(mwm_sandbox_policy_validate(&pol) == MWM_ERR_SANDBOX);
  modernwm_safe_copy(pol.wayland_socket, sizeof(pol.wayland_socket), "/run/../wayland-1");
  CHECK(mwm_sandbox_policy_validate(&pol) == MWM_ERR_SANDBOX);
  modernwm_safe_copy(pol.wayland_socket, sizeof(pol.wayland_socket), "relative-sock");
  CHECK(mwm_sandbox_policy_validate(&pol) == MWM_ERR_SANDBOX);
  modernwm_safe_copy(pol.wayland_socket, sizeof(pol.wayland_socket), "/run/user/1000/modernwm-sb-ws3.sock");

  /* Overlong vault_dir (>= Landlock rule path capacity) rejected instead of truncating */
  MwmSandboxPolicy long_pol = pol;
  long_pol.vault_dir[0] = '/';
  memset(long_pol.vault_dir + 1, 'a', 260);
  long_pol.vault_dir[261] = '\0';
  CHECK(mwm_sandbox_policy_validate(&long_pol) == MWM_ERR_BOUNDS);
  MwmLandlockRule long_rules[32];
  CHECK(mwm_sandbox_build_fs_rules(&long_pol, long_rules, 32) == -1);

  MwmLandlockRule rules[32];
  CHECK(mwm_sandbox_build_fs_rules(NULL, rules, 32) == -1);
  CHECK(mwm_sandbox_build_fs_rules(&pol, NULL, 32) == -1);
  CHECK(mwm_sandbox_build_fs_rules(&pol, rules, 11) == -1);
  /* Exact capacity boundaries for GPU, audio, net, and wayland_socket rules */
  pol.gpu_enabled = false;
  pol.audio_enabled = false;
  pol.net_enabled = false;
  pol.wayland_socket[0] = '\0';
  CHECK(mwm_sandbox_build_fs_rules(&pol, rules, 12) == 12); /* 11 static (incl /dev/zero) + 1 vault */
  pol.gpu_enabled = true;
  CHECK(mwm_sandbox_build_fs_rules(&pol, rules, 12) == -1); /* /dev/dri overflows */
  CHECK(mwm_sandbox_build_fs_rules(&pol, rules, 13) == 13); /* +1 /dev/dri fits exact */
  pol.audio_enabled = true;
  CHECK(mwm_sandbox_build_fs_rules(&pol, rules, 13) == -1); /* /dev/snd overflows */
  CHECK(mwm_sandbox_build_fs_rules(&pol, rules, 14) == 14); /* +1 /dev/snd fits exact */
  pol.audio_enabled = false;
  pol.net_enabled = true;
  CHECK(mwm_sandbox_build_fs_rules(&pol, rules, 13) == -1); /* /etc/resolv.conf overflows */
  CHECK(mwm_sandbox_build_fs_rules(&pol, rules, 14) == -1); /* /etc/hosts overflows */
  CHECK(mwm_sandbox_build_fs_rules(&pol, rules, 15) == 15); /* fits exact */
  modernwm_safe_copy(pol.wayland_socket, sizeof(pol.wayland_socket), "/run/user/1000/modernwm-sb-ws3.sock");
  CHECK(mwm_sandbox_build_fs_rules(&pol, rules, 15) == -1); /* wayland_socket overflows */
  CHECK(mwm_sandbox_build_fs_rules(&pol, rules, 16) == 16); /* fits exact */

  pol.net_enabled = false;
  pol.gpu_enabled = true;
  pol.audio_enabled = true;
  int n_nonet = mwm_sandbox_build_fs_rules(&pol, rules, 32);
  CHECK(n_nonet == 15);
  bool saw_vault_rw = false, saw_dri_rw = false, saw_snd_rw = false, saw_zero_rw = false;
  bool saw_resolv = false, saw_wl = false;
  for (int i = 0; i < n_nonet; i++) {
    if (strcmp(rules[i].path, pol.vault_dir) == 0 && rules[i].read_write) saw_vault_rw = true;
    if (strcmp(rules[i].path, "/dev/dri") == 0 && rules[i].read_write) saw_dri_rw = true;
    if (strcmp(rules[i].path, "/dev/snd") == 0 && rules[i].read_write) saw_snd_rw = true;
    if (strcmp(rules[i].path, "/dev/zero") == 0 && rules[i].read_write) saw_zero_rw = true;
    if (strcmp(rules[i].path, "/etc/resolv.conf") == 0) saw_resolv = true;
    if (strcmp(rules[i].path, "/run/user/1000/modernwm-sb-ws3.sock") == 0 && rules[i].read_write) saw_wl = true;
  }
  CHECK(saw_vault_rw && saw_dri_rw && saw_snd_rw && saw_zero_rw && !saw_resolv && saw_wl);

  pol.net_enabled = true;
  pol.gpu_enabled = false;
  pol.audio_enabled = false;
  int n_net = mwm_sandbox_build_fs_rules(&pol, rules, 32);
  CHECK(n_net == n_nonet); /* +2 net rules, -1 gpu rule, -1 audio rule */
  pol.vault_dir[0] = '\0';
  CHECK(mwm_sandbox_build_fs_rules(&pol, rules, 32) == -1); /* invalid policy rejected */
  CHECK(mwm_sandbox_resolve_vault_dir(tmp_root, 2, MWM_SANDBOX_EPHEMERAL, pol.vault_dir, sizeof(pol.vault_dir)) == MWM_OK);
  pol.mode = MWM_SANDBOX_OFF;
  CHECK(mwm_sandbox_build_fs_rules(&pol, rules, 32) == 0);

  /* Symlink-safe vault wipe test: an adversarial symlink inside the vault pointing outside MUST NOT delete outside files */
  char canary_dir[512], canary_file[600];
  snprintf(canary_dir, sizeof(canary_dir), "%s/host_canary", tmp_root);
  snprintf(canary_file, sizeof(canary_file), "%s/secret.txt", canary_dir);
  CHECK(modernwm_mkdir_p(canary_dir));
  CHECK(write_bytes(canary_file, "DO_NOT_DELETE", 13));

  char vault_sub[600], vault_file[640], evil_link[640];
  snprintf(vault_sub, sizeof(vault_sub), "%s/home/sub", pol.vault_dir);
  snprintf(vault_file, sizeof(vault_file), "%s/temp.dat", vault_sub);
  snprintf(evil_link, sizeof(evil_link), "%s/escape_link", pol.vault_dir);
  CHECK(modernwm_mkdir_p(vault_sub));
  CHECK(write_bytes(vault_file, "ephemeral", 9));
  CHECK(symlink(canary_dir, evil_link) == 0);

  /* Safety guard: refusing non-sandbox path (never pass real system roots like "/" in tests) */
  CHECK(mwm_sandbox_wipe_vault_dir(canary_dir) == MWM_ERR_SANDBOX);
  CHECK(mwm_sandbox_wipe_vault_dir("relative/sandboxes/ws-1") == MWM_ERR_SANDBOX);
  CHECK(mwm_sandbox_wipe_vault_dir(NULL) == MWM_ERR_SANDBOX);

  /* Wipe vault and verify vault is gone while outside canary is untouched */
  CHECK(mwm_sandbox_wipe_vault_dir(pol.vault_dir) == MWM_OK);
  CHECK(access(pol.vault_dir, F_OK) != 0);
  CHECK(access(canary_file, R_OK) == 0);
  /* Idempotent wipe on already-deleted vault returns MWM_OK */
  CHECK(mwm_sandbox_wipe_vault_dir(pol.vault_dir) == MWM_OK);
}

static void test_waykey_policy_and_common(void) {
  /* Collection name allowlist validation */
  CHECK(waykey_validate_collection_name("login"));
  CHECK(waykey_validate_collection_name("default"));
  CHECK(waykey_validate_collection_name("Work_Keys-2026"));
  CHECK(!waykey_validate_collection_name(NULL));
  CHECK(!waykey_validate_collection_name(""));
  CHECK(!waykey_validate_collection_name("../escape"));
  CHECK(!waykey_validate_collection_name("a/b"));
  CHECK(!waykey_validate_collection_name("login.mkr"));
  CHECK(!waykey_validate_collection_name("has space"));
  char over65[66];
  memset(over65, 'a', 65);
  over65[65] = '\0';
  CHECK(!waykey_validate_collection_name(over65));

  /* Secure zeroization */
  unsigned char secret_buf[32];
  memset(secret_buf, 0xA5, sizeof(secret_buf));
  waykey_secure_zero(secret_buf, sizeof(secret_buf));
  for (size_t i = 0; i < sizeof(secret_buf); i++) {
    CHECK(secret_buf[i] == 0);
  }

  /* JSON policy engine: valid rules, escapes, matchers, non-bypassable guard, sandbox deny */
  const char *pol_json =
      "{"
      "  \"actions\": ["
      "    {"
      "      \"id\": \"org.freedesktop.policykit.exec\","
      "      \"risk\": \"high\","
      "      \"audit\": true,"
      "      \"description\": \"High risk \\\"pkexec\\\" execution\""
      "    },"
      "    {"
      "      \"id\": \"org.example.blocked.*\","
      "      \"items\": [ { \"key\": \"user.name\", \"op\": \"in\", \"value\": \"guest, anon\" } ],"
      "      \"allowed\": false,"
      "      \"description\": \"Blocked for restricted user\""
      "    },"
      "    {"
      "      \"id\": \"org.example.allowattempt\","
      "      \"allowed\": true,"
      "      \"risk\": \"elevated\","
      "      \"description\": \"Elevated action\""
      "    },"
      "    {"
      "      \"id\": \"org.example.prefix.*\","
      "      \"items\": [ { \"key\": \"caller.exe\", \"op\": \"prefix\", \"value\": \"/usr/bin/\" } ],"
      "      \"risk\": \"normal\","
      "      \"audit\": true"
      "    }"
      "  ]"
      "}";

  WaykeyPolicyEngine *eng = waykey_policy_new();
  CHECK(eng != NULL);
  char err[256] = "";
  CHECK(waykey_policy_load_string(eng, pol_json, strlen(pol_json), err, sizeof(err)));
  CHECK(waykey_policy_rule_count(eng) == 4);

  /* High-risk pkexec rule */
  WaykeyPolicyQuery q1 = {
      .action_id = "org.freedesktop.policykit.exec",
      .session_type = "wayland",
      .username = "alice",
      .seat = "seat0",
      .desktop = "modernwm",
      .caller_exe = "/usr/bin/pkexec",
      .caller_sandboxed = false,
  };
  WaykeyPolicyVerdict v1 = waykey_policy_evaluate(eng, &q1);
  CHECK(v1.decision == WAYKEY_POLICY_PROMPT);
  CHECK(v1.risk == WAYKEY_RISK_HIGH);
  CHECK(v1.audit == true);
  CHECK(strstr(v1.reason, "\"pkexec\"") != NULL);

  /* Sandboxed callers are ALWAYS denied before prompting */
  WaykeyPolicyQuery q_sb = q1;
  q_sb.action_id = "org.example.harmless";
  q_sb.caller_sandboxed = true;
  WaykeyPolicyVerdict v_sb = waykey_policy_evaluate(eng, &q_sb);
  CHECK(v_sb.decision == WAYKEY_POLICY_DENY);
  CHECK(v_sb.risk == WAYKEY_RISK_HIGH);

  /* 'in' matcher + legacy wayauth allowed:false -> DENY */
  WaykeyPolicyQuery q2 = {
      .action_id = "org.example.blocked.format",
      .username = "guest",
      .session_type = "wayland",
      .caller_sandboxed = false,
  };
  WaykeyPolicyVerdict v2 = waykey_policy_evaluate(eng, &q2);
  CHECK(v2.decision == WAYKEY_POLICY_DENY);

  /* Non-matching user falls through to default PROMPT */
  q2.username = "admin";
  WaykeyPolicyVerdict v2b = waykey_policy_evaluate(eng, &q2);
  CHECK(v2b.decision == WAYKEY_POLICY_PROMPT);

  /* allowed:true NEVER bypasses Polkit auth (always PROMPT) */
  WaykeyPolicyQuery q3 = {
      .action_id = "org.example.allowattempt",
      .username = "alice",
      .caller_sandboxed = false,
  };
  WaykeyPolicyVerdict v3 = waykey_policy_evaluate(eng, &q3);
  CHECK(v3.decision == WAYKEY_POLICY_PROMPT);
  CHECK(v3.risk == WAYKEY_RISK_ELEVATED);

  /* Prefix matcher on caller_exe */
  WaykeyPolicyQuery q4 = {
      .action_id = "org.example.prefix.sync",
      .caller_exe = "/usr/bin/systemctl",
      .caller_sandboxed = false,
  };
  WaykeyPolicyVerdict v4 = waykey_policy_evaluate(eng, &q4);
  CHECK(v4.decision == WAYKEY_POLICY_PROMPT && v4.audit == true);

  /* Malformed JSON & excessive recursion depth rejection */
  const char *bad_trailing = "{\"actions\":[]} trailing";
  CHECK(!waykey_policy_load_string(eng, bad_trailing, strlen(bad_trailing), err, sizeof(err)));
  const char *bad_str = "{\"actions\":[{\"id\":\"unterminated}]}";
  CHECK(!waykey_policy_load_string(eng, bad_str, strlen(bad_str), err, sizeof(err)));

  char deep[160];
  size_t pos = 0;
  for (int i = 0; i < 40; i++) deep[pos++] = '[';
  for (int i = 0; i < 40; i++) deep[pos++] = ']';
  deep[pos] = '\0';
  CHECK(!waykey_policy_load_string(eng, deep, pos, err, sizeof(err)));

  /* Verify packaged default waykey-policy.json loads cleanly */
  CHECK(waykey_policy_load_file(eng, "packaging/waykey/waykey-policy.json", err, sizeof(err)));
  CHECK(waykey_policy_rule_count(eng) >= 5);

  waykey_policy_free(eng);
}

static void test_waykey_vault(const char *tmp_root) {
  char vdir[512];
  snprintf(vdir, sizeof(vdir), "%s/waykey_vault", tmp_root);
  CHECK(waykey_ensure_private_dir(vdir, getuid()));

  /* Path traversal collection names must be rejected */
  CHECK(waykey_vault_new(vdir, "../evil", "Evil") == NULL);
  CHECK(waykey_vault_new(vdir, "sub/dir", "Sub") == NULL);

  WaykeyVault *v = waykey_vault_new(vdir, "login", "Login");
  CHECK(v != NULL);
  CHECK(!v->unlocked);
  CHECK(!v->exists_on_disk);

  /* Create and unlock vault */
  const char *pw = "S3cur3-ModernWM-Pass!";
  CHECK(waykey_vault_unlock(v, pw, strlen(pw), true));
  CHECK(v->unlocked);
  CHECK(v->exists_on_disk);

  /* Verify 0600 file permissions on disk */
  struct stat st;
  CHECK(stat(v->file_path, &st) == 0);
  CHECK((st.st_mode & 0777) == 0600);

  /* Store two items with attributes */
  WaykeyAttr a1[2] = {
      { .key = "service", .value = "antigravity" },
      { .key = "account", .value = "alice" },
  };
  const char *sec1 = "token-alpha-12345";
  uint64_t id1 = waykey_vault_put_item(v, "Antigravity Token",
                                       "org.freedesktop.Secret.Generic", "text/plain",
                                       a1, 2, (const uint8_t *)sec1, strlen(sec1), true);
  CHECK(id1 > 0);

  WaykeyAttr a2[2] = {
      { .key = "service", .value = "opencode" },
      { .key = "account", .value = "bob" },
  };
  const char *sec2 = "token-beta-67890";
  uint64_t id2 = waykey_vault_put_item(v, "OpenCode API Key",
                                       "org.freedesktop.Secret.Generic", "text/plain",
                                       a2, 2, (const uint8_t *)sec2, strlen(sec2), true);
  CHECK(id2 > id1);
  CHECK(v->n_items == 2);

  /* Replace existing item when attributes match */
  const char *sec1_new = "token-alpha-updated";
  uint64_t id1_rep = waykey_vault_put_item(v, "Antigravity Token v2",
                                           "org.freedesktop.Secret.Generic", "text/plain",
                                           a1, 2, (const uint8_t *)sec1_new, strlen(sec1_new), true);
  CHECK(id1_rep == id1);
  CHECK(v->n_items == 2);

  /* Search by partial attribute */
  WaykeyAttr q_ag[1] = { { .key = "service", .value = "antigravity" } };
  uint64_t ids[8];
  size_t found = waykey_vault_search(v, q_ag, 1, ids, 8);
  CHECK(found == 1 && ids[0] == id1);

  /* Update secret in place */
  const char *sec2_new = "token-beta-rotated";
  CHECK(waykey_vault_set_item_secret(v, id2, (const uint8_t *)sec2_new, strlen(sec2_new), "text/plain"));

  /* Lock vault and verify RAM key is wiped */
  waykey_vault_lock(v);
  CHECK(!v->unlocked && v->n_items == 0);
  for (size_t i = 0; i < WAYKEY_VAULT_KEY_LEN; i++) {
    CHECK(v->master_key[i] == 0);
  }

  /* Wrong password fails cleanly */
  CHECK(!waykey_vault_unlock(v, "WrongPassword!", 14, false));
  CHECK(!v->unlocked);

  /* Correct password restores both items and updated secrets */
  CHECK(waykey_vault_unlock(v, pw, strlen(pw), false));
  CHECK(v->unlocked && v->n_items == 2);
  WaykeyItem *it1 = waykey_vault_find_by_id(v, id1);
  WaykeyItem *it2 = waykey_vault_find_by_id(v, id2);
  CHECK(it1 != NULL && it1->secret_len == strlen(sec1_new) &&
        memcmp(it1->secret, sec1_new, strlen(sec1_new)) == 0);
  CHECK(it2 != NULL && it2->secret_len == strlen(sec2_new) &&
        memcmp(it2->secret, sec2_new, strlen(sec2_new)) == 0);

  /* Re-key vault with new password */
  const char *pw2 = "Rotated-Passphrase-999!";
  CHECK(waykey_vault_change_password(v, pw2, strlen(pw2)));
  waykey_vault_lock(v);
  CHECK(!waykey_vault_unlock(v, pw, strlen(pw), false));
  CHECK(waykey_vault_unlock(v, pw2, strlen(pw2), false));
  CHECK(v->n_items == 2);

  /* Delete item and verify persistence */
  CHECK(waykey_vault_delete_item(v, id1));
  CHECK(v->n_items == 1);
  waykey_vault_lock(v);
  CHECK(waykey_vault_unlock(v, pw2, strlen(pw2), false));
  CHECK(v->n_items == 1 && waykey_vault_find_by_id(v, id1) == NULL &&
        waykey_vault_find_by_id(v, id2) != NULL);

  /* Tamper detection: flipping 1 bit in header, ciphertext, or auth tag must fail unlock */
  waykey_vault_lock(v);
  FILE *fp = fopen(v->file_path, "rb");
  CHECK(fp != NULL);
  fseek(fp, 0, SEEK_END);
  long fsz = ftell(fp);
  fseek(fp, 0, SEEK_SET);
  CHECK(fsz > 80);
  uint8_t *orig = (uint8_t *)malloc((size_t)fsz);
  CHECK(orig != NULL && fread(orig, 1, (size_t)fsz, fp) == (size_t)fsz);
  fclose(fp);

  size_t offsets[3] = { 10, 64, (size_t)fsz - 1 }; /* header AAD, ciphertext, tag */
  for (int t = 0; t < 3; t++) {
    uint8_t *tampered = (uint8_t *)malloc((size_t)fsz);
    CHECK(tampered != NULL);
    memcpy(tampered, orig, (size_t)fsz);
    tampered[offsets[t]] ^= 0x01U;
    CHECK(write_bytes(v->file_path, tampered, (size_t)fsz));
    free(tampered);
    CHECK(!waykey_vault_unlock(v, pw2, strlen(pw2), false));
  }

  /* Restoring untampered bytes unlocks cleanly again */
  CHECK(write_bytes(v->file_path, orig, (size_t)fsz));
  free(orig);
  CHECK(waykey_vault_unlock(v, pw2, strlen(pw2), false));
  CHECK(v->n_items == 1);

  waykey_vault_free(v);
}

static void test_mutation_hardening_edges(const char *tmp_root) {
  /* --- 1. Sandbox forbidden host path & validation coverage --- */
  const char *orig_home = getenv("HOME");
  const char *orig_xrd = getenv("XDG_RUNTIME_DIR");
  char saved_home[256] = "";
  char saved_xrd[256] = "";
  if (orig_home) modernwm_safe_copy(saved_home, sizeof(saved_home), orig_home);
  if (orig_xrd) modernwm_safe_copy(saved_xrd, sizeof(saved_xrd), orig_xrd);

  setenv("HOME", "/home/testuser/", 1);
  setenv("XDG_RUNTIME_DIR", "/run/user/4242/", 1);

  CHECK(mwm_sandbox_is_forbidden_host_path(NULL));
  CHECK(mwm_sandbox_is_forbidden_host_path(""));
  CHECK(mwm_sandbox_is_forbidden_host_path("relative/path"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/tmp/../etc"));
  const char *roots[] = {
      "/", "/usr", "/usr/", "/etc", "/bin", "/lib", "/lib64", "/sbin",
      "/var", "/proc", "/sys", "/dev", "/root", "/root/key", "/home", "/run",
      NULL
  };
  for (int i = 0; roots[i] != NULL; i++) {
    CHECK(mwm_sandbox_is_forbidden_host_path(roots[i]));
  }
  CHECK(mwm_sandbox_is_forbidden_host_path("/home/testuser"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/home/testuser/"));
  CHECK(!mwm_sandbox_is_forbidden_host_path("/home/testuser2"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/run/user/4242"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/run/user/4242/"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/run/user/4242/bus"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/run/user/4242/wayland-0"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/run/user/4242/pipewire-0"));
  CHECK(!mwm_sandbox_is_forbidden_host_path("/run/user/4242/modernwm-sb-ws1.sock"));
  CHECK(!mwm_sandbox_is_forbidden_host_path("/run/user/42420/other"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/run/user/1000"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/run/user/1000/"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/run/user/1000/bus"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/run/user/1000/wayland-0"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/run/user/1000/pipewire-0"));
  CHECK(!mwm_sandbox_is_forbidden_host_path("/run/user/1000/modernwm-sb-ws2.sock"));

  const char *frags[] = {
      "/tmp/.ssh", "/tmp/.ssh/id_ed25519", "/tmp/.gnupg", "/tmp/.aws", "/tmp/.kube",
      "/tmp/.config/modernwm", "/tmp/modernwm-ipc.sock", "/tmp/.local/share/keyrings",
      "/tmp/.local/share/modernwm/keyring", "/tmp/waykey", "/tmp/waykey/control.sock",
      "/etc/shadow", "/etc/gshadow", "/proc/kcore",
      "/tmp/modernwm-ipc", "/tmp/modernwm-ipc/", "/tmp/modernwm-ipc-99.sock",
      NULL
  };
  for (int i = 0; frags[i] != NULL; i++) {
    CHECK(mwm_sandbox_is_forbidden_host_path(frags[i]));
  }
  /* Non-boundary fragment suffixes must NOT false-positive */
  CHECK(!mwm_sandbox_is_forbidden_host_path("/tmp/.ssh_notes"));
  CHECK(!mwm_sandbox_is_forbidden_host_path("/tmp/waykey_readme"));
  CHECK(!mwm_sandbox_is_forbidden_host_path("/tmp/modernwm-ipcx"));

  /* Non-/run/user/ XDG_RUNTIME_DIR directly exercises is_host_runtime_socket without /run/user/ masking */
  setenv("XDG_RUNTIME_DIR", "/tmp/custom_xrd/", 1);
  CHECK(mwm_sandbox_is_forbidden_host_path("/tmp/custom_xrd"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/tmp/custom_xrd/"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/tmp/custom_xrd/bus"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/tmp/custom_xrd/wayland-0"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/tmp/custom_xrd/pipewire-0"));
  CHECK(!mwm_sandbox_is_forbidden_host_path("/tmp/custom_xrd2"));
  CHECK(!mwm_sandbox_is_forbidden_host_path("/tmp/custom_xrd/modernwm-sb-ws1.sock"));
  setenv("XDG_RUNTIME_DIR", "/", 1);
  CHECK(!mwm_sandbox_is_forbidden_host_path("/tmp/safe_vault"));
  CHECK(!mwm_sandbox_is_forbidden_host_path("/bus"));

  /* Trailing-slash & root HOME/XDG_RUNTIME_DIR edges */
  CHECK(mwm_sandbox_is_forbidden_host_path("//"));
  setenv("HOME", "/", 1);
  CHECK(!mwm_sandbox_is_forbidden_host_path("/tmp/safe_vault"));
  setenv("XDG_RUNTIME_DIR", "relative/runtime", 1);
  CHECK(!mwm_sandbox_is_forbidden_host_path("/tmp/safe_vault"));

  /* Policy validation: unset HOME, root HOME, and $HOME subdirs outside/inside /sandboxes/ */
  MwmSandboxPolicy hpol;
  mwm_sandbox_policy_init(&hpol, 0, MWM_SANDBOX_EPHEMERAL);
  modernwm_safe_copy(hpol.vault_dir, sizeof(hpol.vault_dir), "/tmp/safe_non_home");
  unsetenv("HOME");
  CHECK(mwm_sandbox_policy_validate(&hpol) == MWM_OK);
  setenv("HOME", "/", 1);
  CHECK(mwm_sandbox_policy_validate(&hpol) == MWM_OK);
  setenv("HOME", "/home/testuser/", 1);
  setenv("XDG_RUNTIME_DIR", "/tmp/custom_xrd/", 1);

  modernwm_safe_copy(hpol.vault_dir, sizeof(hpol.vault_dir), "/home/testuser/Documents");
  CHECK(mwm_sandbox_policy_validate(&hpol) == MWM_ERR_SANDBOX);
  modernwm_safe_copy(hpol.vault_dir, sizeof(hpol.vault_dir), "/home/testuser2/safe_dir");
  CHECK(mwm_sandbox_policy_validate(&hpol) == MWM_OK);
  /* Exact cap boundary for mwm_sandbox_resolve_vault_dir ("/tmp/state/sandboxes/ephemeral/ws-1" == 35 chars) */
  char res_buf[64];
  CHECK(mwm_sandbox_resolve_vault_dir("/tmp/state", 0, MWM_SANDBOX_EPHEMERAL, res_buf, 35) == MWM_ERR_BOUNDS);
  CHECK(mwm_sandbox_resolve_vault_dir("/tmp/state", 0, MWM_SANDBOX_EPHEMERAL, res_buf, 36) == MWM_OK);
  /* Exact 255 vs 256 byte vault_dir length boundary */
  char len_vault[300];
  strcpy(len_vault, "/tmp/sandboxes/");
  memset(len_vault + 15, 'a', 240);
  len_vault[255] = '\0';
  modernwm_safe_copy(hpol.vault_dir, sizeof(hpol.vault_dir), len_vault);
  CHECK(mwm_sandbox_policy_validate(&hpol) == MWM_OK);
  len_vault[255] = 'b';
  len_vault[256] = '\0';
  modernwm_safe_copy(hpol.vault_dir, sizeof(hpol.vault_dir), len_vault);
  CHECK(mwm_sandbox_policy_validate(&hpol) == MWM_ERR_BOUNDS);
  modernwm_safe_copy(hpol.vault_dir, sizeof(hpol.vault_dir),
                     "/home/testuser/.local/state/modernwm/sandboxes/ephemeral/ws-1");
  CHECK(mwm_sandbox_policy_validate(&hpol) == MWM_OK);
  /* Relative and traversal wayland_socket rejected with MWM_ERR_SANDBOX */
  modernwm_safe_copy(hpol.wayland_socket, sizeof(hpol.wayland_socket), "wayland-sb-0");
  CHECK(mwm_sandbox_policy_validate(&hpol) == MWM_ERR_SANDBOX);
  modernwm_safe_copy(hpol.wayland_socket, sizeof(hpol.wayland_socket), "/tmp/../run/wayland-sb");
  CHECK(mwm_sandbox_policy_validate(&hpol) == MWM_ERR_SANDBOX);
  /* Forbidden wayland_socket rejected with MWM_ERR_SANDBOX */
  modernwm_safe_copy(hpol.wayland_socket, sizeof(hpol.wayland_socket), "/run/user/1000/wayland-0");
  CHECK(mwm_sandbox_policy_validate(&hpol) == MWM_ERR_SANDBOX);
  modernwm_safe_copy(hpol.wayland_socket, sizeof(hpol.wayland_socket), "/run/user/1000/bus");
  CHECK(mwm_sandbox_policy_validate(&hpol) == MWM_ERR_SANDBOX);
  /* Valid sandbox wayland_socket & exact max_rules boundaries */
  modernwm_safe_copy(hpol.wayland_socket, sizeof(hpol.wayland_socket), "/run/user/1000/modernwm-sb-1.sock");
  CHECK(mwm_sandbox_policy_validate(&hpol) == MWM_OK);
  MwmLandlockRule srules[20];
  hpol.gpu_enabled = false;
  hpol.net_enabled = false;
  hpol.audio_enabled = false;
  hpol.wayland_socket[0] = '\0';
  CHECK(mwm_sandbox_build_fs_rules(&hpol, srules, 11) == -1);
  CHECK(mwm_sandbox_build_fs_rules(&hpol, srules, 12) == 12);
  hpol.gpu_enabled = true;
  CHECK(mwm_sandbox_build_fs_rules(&hpol, srules, 12) == -1);
  CHECK(mwm_sandbox_build_fs_rules(&hpol, srules, 13) == 13);
  modernwm_safe_copy(hpol.wayland_socket, sizeof(hpol.wayland_socket), "/run/user/1000/modernwm-sb-1.sock");
  CHECK(mwm_sandbox_build_fs_rules(&hpol, srules, 13) == -1);
  CHECK(mwm_sandbox_build_fs_rules(&hpol, srules, 14) == 14);
  hpol.audio_enabled = true;
  CHECK(mwm_sandbox_build_fs_rules(&hpol, srules, 14) == -1);
  CHECK(mwm_sandbox_build_fs_rules(&hpol, srules, 15) == 15);
  hpol.net_enabled = true;
  CHECK(mwm_sandbox_build_fs_rules(&hpol, srules, 16) == -1);
  CHECK(mwm_sandbox_build_fs_rules(&hpol, srules, 17) == 17);

  /* Wipe vault guard on forbidden path, non-existent path, non-dir file, and depth > 32 */
  CHECK(mwm_sandbox_wipe_vault_dir("/tmp/sandboxes/.ssh") == MWM_ERR_SANDBOX);
  CHECK(mwm_sandbox_wipe_vault_dir("/tmp/sandboxes/does_not_exist_99999") == MWM_OK);
  char reg_vault[512];
  snprintf(reg_vault, sizeof(reg_vault), "%s/sandboxes/not_a_dir", tmp_root);
  char sb_parent[512];
  snprintf(sb_parent, sizeof(sb_parent), "%s/sandboxes", tmp_root);
  CHECK(modernwm_mkdir_p(sb_parent));
  CHECK(write_bytes(reg_vault, "x", 1));
  CHECK(mwm_sandbox_wipe_vault_dir(reg_vault) == MWM_ERR_IO);
  unlink(reg_vault);
  char deep_vault[512];
  snprintf(deep_vault, sizeof(deep_vault), "%s/sandboxes/deep_wipe", tmp_root);
  CHECK(modernwm_mkdir_p(deep_vault));
  char cur_deep[768];
  modernwm_safe_copy(cur_deep, sizeof(cur_deep), deep_vault);
  int created = 0;
  for (int d = 0; d < 34; d++) {
    size_t cl = strlen(cur_deep);
    if (cl + 3 >= sizeof(cur_deep)) break;
    snprintf(cur_deep + cl, sizeof(cur_deep) - cl, "/d");
    if (mkdir(cur_deep, 0700) != 0) break;
    created++;
  }
  CHECK(created == 34);
  CHECK(mwm_sandbox_wipe_vault_dir(deep_vault) != MWM_OK);
  CHECK(access(cur_deep, F_OK) == 0);
  /* Clean up deep_vault from bottom up (only levels actually created) */
  for (int d = created; d >= 0; d--) {
    (void)rmdir(cur_deep);
    char *sl = strrchr(cur_deep, '/');
    if (sl) *sl = '\0';
  }

  if (saved_home[0]) setenv("HOME", saved_home, 1); else unsetenv("HOME");
  if (saved_xrd[0]) setenv("XDG_RUNTIME_DIR", saved_xrd, 1); else unsetenv("XDG_RUNTIME_DIR");

  /* --- 2. MPRIS status & send NULL / zero-cap edge cases --- */
  char mpris_title[32] = "dirty";
  bool mpris_playing = true;
  MwmErr m_st = mwm_mpris_get_status(mpris_title, sizeof(mpris_title), &mpris_playing);
  CHECK(m_st == MWM_ERR_UNSUPPORTED || m_st == MWM_ERR_IO || m_st == MWM_ERR_NOT_FOUND || m_st == MWM_OK);
  CHECK(mpris_title[0] == '\0' && mpris_playing == false);
  char mpris_guard[4] = "XYZ";
  (void)mwm_mpris_get_status(mpris_guard, 0, NULL);
  CHECK(mpris_guard[0] == 'X');
  (void)mwm_mpris_get_status(NULL, 10, NULL);
  (void)mwm_mpris_send(MWM_MPRIS_PLAY_PAUSE, mpris_guard, 0);
  CHECK(mpris_guard[0] == 'X');
  (void)mwm_mpris_send(MWM_MPRIS_PLAY_PAUSE, NULL, 10);

  /* --- 3. Backlight priority, tie-breaker, invalid files & permission fallback --- */
  char bl_root[512];
  snprintf(bl_root, sizeof(bl_root), "%s/bl_prio", tmp_root);
  char d_unk[560], d_plat1[560], d_plat2[560], d_notype[560], d_bad[560], d_zero[560], pbuf[640];
  snprintf(d_unk, sizeof(d_unk), "%s/0_unk", bl_root);
  snprintf(d_plat1, sizeof(d_plat1), "%s/1_plat_lo", bl_root);
  snprintf(d_plat2, sizeof(d_plat2), "%s/2_plat_hi", bl_root);
  snprintf(d_notype, sizeof(d_notype), "%s/3_notype", bl_root);
  snprintf(d_bad, sizeof(d_bad), "%s/4_bad", bl_root);
  snprintf(d_zero, sizeof(d_zero), "%s/5_zero", bl_root);
  CHECK(modernwm_mkdir_p(d_unk) && modernwm_mkdir_p(d_plat1) &&
        modernwm_mkdir_p(d_plat2) && modernwm_mkdir_p(d_notype) &&
        modernwm_mkdir_p(d_bad) && modernwm_mkdir_p(d_zero));
  snprintf(pbuf, sizeof(pbuf), "%s/max_brightness", d_unk); CHECK(write_bytes(pbuf, "100\n", 4));
  snprintf(pbuf, sizeof(pbuf), "%s/brightness", d_unk); CHECK(write_bytes(pbuf, "50\n", 3));
  snprintf(pbuf, sizeof(pbuf), "%s/type", d_unk); CHECK(write_bytes(pbuf, "other\n", 6));

  snprintf(pbuf, sizeof(pbuf), "%s/max_brightness", d_plat1); CHECK(write_bytes(pbuf, "200\n", 4));
  snprintf(pbuf, sizeof(pbuf), "%s/brightness", d_plat1); CHECK(write_bytes(pbuf, "100\n", 4));
  snprintf(pbuf, sizeof(pbuf), "%s/type", d_plat1); CHECK(write_bytes(pbuf, "platform\n", 9));

  snprintf(pbuf, sizeof(pbuf), "%s/max_brightness", d_plat2); CHECK(write_bytes(pbuf, "500\n", 4));
  snprintf(pbuf, sizeof(pbuf), "%s/brightness", d_plat2); CHECK(write_bytes(pbuf, "250\n", 4));
  snprintf(pbuf, sizeof(pbuf), "%s/type", d_plat2); CHECK(write_bytes(pbuf, "platform\n", 9));

  snprintf(pbuf, sizeof(pbuf), "%s/max_brightness", d_notype); CHECK(write_bytes(pbuf, "150\n", 4));
  snprintf(pbuf, sizeof(pbuf), "%s/brightness", d_notype); CHECK(write_bytes(pbuf, "75\n", 3));

  snprintf(pbuf, sizeof(pbuf), "%s/max_brightness", d_bad); CHECK(write_bytes(pbuf, "abc\n", 4));
  snprintf(pbuf, sizeof(pbuf), "%s/brightness", d_bad); CHECK(write_bytes(pbuf, "-5\n", 3));

  /* Valid zero-brightness device with max=0 rejected, then max=100 & cur=0 accepted as firmware */
  snprintf(pbuf, sizeof(pbuf), "%s/max_brightness", d_zero); CHECK(write_bytes(pbuf, "0\n", 2));
  snprintf(pbuf, sizeof(pbuf), "%s/brightness", d_zero); CHECK(write_bytes(pbuf, "0\n", 2));
  snprintf(pbuf, sizeof(pbuf), "%s/type", d_zero); CHECK(write_bytes(pbuf, "firmware\n", 9));

  MwmBacklightInfo binfo;
  CHECK(mwm_backlight_probe(bl_root, &binfo) == MWM_OK);
  CHECK(strcmp(binfo.device, "2_plat_hi") == 0 && binfo.max == 500);
  /* Now give d_zero valid max=100 and cur=0 -> firmware beats platform & cur==0 is valid */
  snprintf(pbuf, sizeof(pbuf), "%s/max_brightness", d_zero); CHECK(write_bytes(pbuf, "100\n", 4));
  CHECK(mwm_backlight_probe(bl_root, &binfo) == MWM_OK);
  CHECK(strcmp(binfo.device, "5_zero") == 0 && binfo.current == 0);
  /* Empty brightness file skipped */
  snprintf(pbuf, sizeof(pbuf), "%s/brightness", d_zero); CHECK(write_bytes(pbuf, "", 0));
  CHECK(mwm_backlight_probe(bl_root, &binfo) == MWM_OK);
  CHECK(strcmp(binfo.device, "2_plat_hi") == 0);
  /* Negative brightness file skipped */
  snprintf(pbuf, sizeof(pbuf), "%s/brightness", d_zero); CHECK(write_bytes(pbuf, "-1\n", 3));
  CHECK(mwm_backlight_probe(bl_root, &binfo) == MWM_OK);
  CHECK(strcmp(binfo.device, "2_plat_hi") == 0);
  /* Verify raw beats platform */
  snprintf(pbuf, sizeof(pbuf), "%s/type", d_notype); CHECK(write_bytes(pbuf, "raw\n", 4));
  CHECK(mwm_backlight_probe(bl_root, &binfo) == MWM_OK);
  CHECK(strcmp(binfo.device, "3_notype") == 0);
  /* Empty type file falls back to prio 1 -> 2_plat_hi wins by max */
  snprintf(pbuf, sizeof(pbuf), "%s/type", d_notype); CHECK(write_bytes(pbuf, "", 0));
  CHECK(mwm_backlight_probe(bl_root, &binfo) == MWM_OK);
  CHECK(strcmp(binfo.device, "2_plat_hi") == 0);
  /* Read-only brightness file returns MWM_ERR_PERM (when not root) */
  if (geteuid() != 0) {
    snprintf(pbuf, sizeof(pbuf), "%s/brightness", d_plat2);
    CHECK(chmod(pbuf, 0444) == 0);
    CHECK(mwm_backlight_set_pct(bl_root, 50, NULL) == MWM_ERR_PERM);
    CHECK(mwm_backlight_adjust(bl_root, 5, NULL) == MWM_ERR_PERM);
    CHECK(chmod(pbuf, 0644) == 0);
  }
  CHECK(mwm_backlight_set_pct(bl_root, 0, NULL) == MWM_ERR_BOUNDS);
  CHECK(mwm_backlight_set_pct(bl_root, 1, NULL) == MWM_OK);
  CHECK(mwm_backlight_set_pct(bl_root, 100, NULL) == MWM_OK);
  CHECK(mwm_backlight_set_pct(bl_root, 101, NULL) == MWM_ERR_BOUNDS);
  CHECK(mwm_backlight_set_pct(bl_root, 50, NULL) == MWM_OK);
  CHECK(mwm_backlight_adjust(bl_root, 5, NULL) == MWM_OK);
  /* Exact step_raw rounding-floor & monotonic nudge boundaries */
  CHECK(mwm_backlight_step_raw(1, 100, 1) == 2);
  CHECK(mwm_backlight_step_raw(2, 100, -1) == 1);
  CHECK(mwm_backlight_step_raw(100, 100, 5) == 100);
  CHECK(mwm_backlight_step_raw(50, 100, 200) == 100);
  CHECK(mwm_backlight_step_raw(50, 100, -100) == 1);
  CHECK(mwm_backlight_step_raw(50, 500, -100) == 5);
  CHECK(mwm_backlight_step_raw(1, 50, -5) == 1);
  CHECK(mwm_backlight_step_raw(0, 0, 5) == 0);
  CHECK(mwm_backlight_raw_from_pct(1, 10) == 1);
  CHECK(mwm_backlight_pct_from_raw(1, 1000) == 1);

  /* --- 4. Keybind format & whitespace edge boundaries --- */
  MwmKeybindSpec kb_single, kb_mod, kb_sp;
  CHECK(!mwm_keybind_parse("", &kb_single));
  CHECK(!mwm_keybind_parse("   ", &kb_single));
  CHECK(!mwm_keybind_parse("Alt+   ", &kb_single));
  CHECK(mwm_keybind_parse("a", &kb_single));
  char kbuf[16];
  CHECK(!mwm_keybind_format(&kb_single, kbuf, 1));
  CHECK(mwm_keybind_format(&kb_single, kbuf, 2) && strcmp(kbuf, "A") == 0);
  CHECK(mwm_keybind_parse("Alt+a", &kb_mod));
  CHECK(!mwm_keybind_format(&kb_mod, kbuf, 4));
  CHECK(!mwm_keybind_format(&kb_mod, kbuf, 5));
  CHECK(mwm_keybind_format(&kb_mod, kbuf, 6) && strcmp(kbuf, "Alt+A") == 0);
  CHECK(mwm_keybind_parse("Alt+Return", &kb_sp));
  CHECK(!mwm_keybind_format(&kb_sp, kbuf, 10));
  CHECK(mwm_keybind_format(&kb_sp, kbuf, 11) && strcmp(kbuf, "Alt+Return") == 0);
  CHECK(!mwm_keybind_parse("Alt+\x1f", &kb_single));

  /* --- 5. IPC proto JSON depth, escapes, peer uid & read_bounded edges --- */
  MwmIpcRequest ireq;
  CHECK(mwm_ipc_parse_request(NULL, 0, &ireq) != MWM_OK);
  CHECK(mwm_ipc_parse_request("", 0, &ireq) != MWM_OK);
  CHECK(mwm_ipc_parse_request("   ", 3, &ireq) != MWM_OK);
  const char *ipc_st = "{\"command\":\"status\"}\n";
  CHECK(mwm_ipc_parse_request(ipc_st, strlen(ipc_st), &ireq) == MWM_OK);
  CHECK(ireq.kind == MWM_IPC_CMD_STATUS);
  const char *ipc_ex = "{\"command\":\"exec\",\"arg\":\"foot\"}";
  CHECK(mwm_ipc_parse_request(ipc_ex, strlen(ipc_ex), &ireq) == MWM_OK);
  CHECK(ireq.kind == MWM_IPC_CMD_EXEC);
  const char *ipc_bad_esc = "{\"command\":\"bad\\";
  CHECK(mwm_ipc_parse_request(ipc_bad_esc, strlen(ipc_bad_esc), &ireq) != MWM_OK);
  const char *ipc_nested = "{\"nested\":{\"command\":\"exit\"},\"command\":\"reload\"}";
  CHECK(mwm_ipc_parse_request(ipc_nested, strlen(ipc_nested), &ireq) == MWM_OK);
  CHECK(ireq.kind == MWM_IPC_CMD_RELOAD);
  /* extract_bool_field depth underflow guard (extra '}') & dangling escape */
  const char *ipc_bdepth = "{\"command\":\"workspace_sandbox\"}} {\"enabled\":true}";
  CHECK(mwm_ipc_parse_request(ipc_bdepth, strlen(ipc_bdepth), &ireq) == MWM_OK);
  CHECK(ireq.has_bool_val && ireq.bool_val == true);
  const char *ipc_besc = "{\"command\":\"workspace_sandbox\",\"x\":\"bad\\";
  CHECK(mwm_ipc_parse_request(ipc_besc, strlen(ipc_besc), &ireq) == MWM_OK);
  CHECK(!ireq.has_bool_val);
  /* verify_peer_uid fd==0 returns MWM_ERR_AUTH (not MWM_ERR_INVALID_ARG) */
  CHECK(mwm_ipc_verify_peer_uid(0, getuid(), NULL) == MWM_ERR_AUTH);

  int pfd[2];
  CHECK(pipe(pfd) == 0);
  CHECK(write(pfd[1], "abcdefg", 7) == 7);
  char rbuf[8];
  size_t rlen = 0;
  /* Exact cap - 1 fill without newline */
  CHECK(mwm_ipc_read_bounded(pfd[0], rbuf, sizeof(rbuf), 0, &rlen) == MWM_OK);
  CHECK(rlen == 7 && strcmp(rbuf, "abcdefg") == 0);
  /* Partial byte without newline hits short deadline and returns MWM_OK */
  CHECK(write(pfd[1], "z", 1) == 1);
  CHECK(mwm_ipc_read_bounded(pfd[0], rbuf, sizeof(rbuf), 15, &rlen) == MWM_OK);
  CHECK(rlen == 1 && rbuf[0] == 'z');
  close(pfd[0]);
  close(pfd[1]);
  /* Multi-packet SOCK_DGRAM verifies mwm_ipc_read_bounded continues until '\n' and stops immediately on '\n' */
  int dsv[2];
  CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, dsv) == 0);
  CHECK(send(dsv[1], "ab", 2, 0) == 2);
  CHECK(send(dsv[1], "cd\n", 3, 0) == 3);
  CHECK(send(dsv[1], "ef\n", 3, 0) == 3);
  char dbuf[16];
  size_t dlen = 0;
  CHECK(mwm_ipc_read_bounded(dsv[0], dbuf, sizeof(dbuf), 50, &dlen) == MWM_OK);
  CHECK(dlen == 5 && strcmp(dbuf, "abcd\n") == 0);
  close(dsv[0]);
  close(dsv[1]);

  /* --- 6. Layout Fibonacci dir 0/1/2/3 exact 160/120 threshold boundaries --- */
  MwmRect *exact_rects = (MwmRect *)malloc(5 * sizeof(MwmRect));
  CHECK(exact_rects != NULL);
  MwmLayoutSpec lspec;
  memset(&lspec, 0, sizeof(lspec));
  lspec.area_x = 0;
  lspec.area_y = 0;
  lspec.area_w = 667;
  lspec.area_h = 500;
  lspec.gaps_in = 0;
  lspec.gaps_out = 0;
  lspec.master_ratio = 0.55;
  lspec.spiral_ratio = 0.40;
  lspec.layout = MWM_LAYOUT_FIBONACCI;
  /* dir=0: w=267 (rem 400); dir=1: h=200 (rem 300); dir=2: w1==160 exact; dir=3: h1==120 exact */
  int n_fib = mwm_layout_solve(&lspec, 5, exact_rects);
  CHECK(n_fib == 5);
  CHECK(exact_rects[2].w == 160);
  CHECK(exact_rects[3].h == 120);
  free(exact_rects);

  /* --- 7. Common JSON non-numeric value & wallpaper scan cap boundaries --- */
  int jv = 99;
  CHECK(!modernwm_json_extract_int("{\"k\":}", "k", &jv));
  CHECK(!modernwm_json_extract_int("{\"k\":\"str\"}", "k", &jv));
  char wp_home[512], wp_dir[560];
  snprintf(wp_home, sizeof(wp_home), "%s/wp_home", tmp_root);
  snprintf(wp_dir, sizeof(wp_dir), "%s/Wallpapers", wp_home);
  CHECK(modernwm_mkdir_p(wp_dir));
  char wp1[600], wp2[600];
  snprintf(wp1, sizeof(wp1), "%s/a.ppm", wp_dir);
  snprintf(wp2, sizeof(wp2), "%s/b.ppm", wp_dir);
  CHECK(write_bytes(wp1, "P6\n1 1\n255\n\x01\x02\x03", 14));
  CHECK(write_bytes(wp2, "P6\n1 1\n255\n\x04\x05\x06", 14));
  const char *wp_orig_home = getenv("HOME");
  char wp_saved_home[512] = "";
  if (wp_orig_home) modernwm_safe_copy(wp_saved_home, sizeof(wp_saved_home), wp_orig_home);
  setenv("HOME", wp_home, 1);
  char wp_out[2][512];
  CHECK(modernwm_scan_wallpapers(wp_out, 0) == 0);
  CHECK(modernwm_scan_wallpapers(wp_out, 1) == 1);
  CHECK(modernwm_scan_wallpapers(wp_out, 2) >= 2);
  if (wp_saved_home[0]) setenv("HOME", wp_saved_home, 1); else unsetenv("HOME");

  /* --- 8. Image PNM token EOF & overlong token faults --- */
  uint32_t *pix = NULL;
  int iw = 0, ih = 0;
  char bad_pnm[560];
  snprintf(bad_pnm, sizeof(bad_pnm), "%s/eof_before.ppm", tmp_root);
  CHECK(write_bytes(bad_pnm, "P6\n# only comment", 17));
  CHECK(!modernwm_img_load_argb(bad_pnm, &pix, &iw, &ih));
  snprintf(bad_pnm, sizeof(bad_pnm), "%s/eof_after.ppm", tmp_root);
  CHECK(write_bytes(bad_pnm, "P6\n1 1\n255", 10));
  CHECK(!modernwm_img_load_argb(bad_pnm, &pix, &iw, &ih));
  snprintf(bad_pnm, sizeof(bad_pnm), "%s/long_tok.ppm", tmp_root);
  CHECK(write_bytes(bad_pnm, "P6\n1111111111111111111111111111111111 1\n255\nxxx", 47));
  CHECK(!modernwm_img_load_argb(bad_pnm, &pix, &iw, &ih));

  /* --- 9. Waykey JSON \uXXXX escapes --- */
  WaykeyPolicyEngine *ueng = waykey_policy_new();
  CHECK(ueng != NULL);
  const char *ujson = "{\"actions\":[{\"id\":\"org.test.u\",\"description\":\"Hi \\u0041\\u0021\"}]}";
  char uerr[128] = "";
  CHECK(waykey_policy_load_string(ueng, ujson, strlen(ujson), uerr, sizeof(uerr)));
  WaykeyPolicyQuery uq = {.action_id = "org.test.u", .caller_sandboxed = false};
  WaykeyPolicyVerdict uv = waykey_policy_evaluate(ueng, &uq);
  CHECK(strstr(uv.reason, "Hi A!") != NULL);
  /* Bad \uXXXX hex rejected */
  const char *ubad = "{\"actions\":[{\"id\":\"org.test.u\",\"description\":\"\\u00ZZ\"}]}";
  CHECK(!waykey_policy_load_string(ueng, ubad, strlen(ubad), uerr, sizeof(uerr)));
  waykey_policy_free(ueng);
}

static void test_common_audit_regressions(const char *tmp_root) {
  /* 1. JSON \uXXXX decoding */
  char out[128] = "";
  CHECK(modernwm_json_extract_str("{\"k\":\"A\\u0042\\u00e9!\"}", "k", out, sizeof(out)));
  CHECK(strcmp(out, "AB\xc3\xa9!") == 0);

  /* 2. Keybind parser rejects trailing '+' */
  MwmKeybindSpec kb;
  CHECK(!mwm_keybind_parse("Alt+F+", &kb));
  CHECK(!mwm_keybind_parse("Super+", &kb));

  /* 3. IPC plain-text exec preserves multi-token arguments, non-exec parses arg3 */
  MwmIpcRequest req;
  const char *exec_cmd = "exec foot -e htop";
  CHECK(mwm_ipc_parse_request(exec_cmd, strlen(exec_cmd), &req) == MWM_OK);
  CHECK(req.kind == MWM_IPC_CMD_EXEC);
  CHECK(strcmp(req.arg1, "foot -e htop") == 0);
  const char *out_cmd = "output_set DP-1 1920x1080@60 1.25";
  CHECK(mwm_ipc_parse_request(out_cmd, strlen(out_cmd), &req) == MWM_OK);
  CHECK(strcmp(req.arg1, "DP-1") == 0 && strcmp(req.arg2, "1920x1080@60") == 0 &&
        strcmp(req.arg3, "1.25") == 0);

  /* 4. JSON builder sanitizes non-finite doubles */
  char jbuf[128];
  MwmJsonBuf jb;
  mwm_jb_init(&jb, jbuf, sizeof(jbuf));
  mwm_jb_ch(&jb, '{');
  bool first = true;
  mwm_jb_kv_double(&jb, &first, "a", (double)NAN);
  mwm_jb_kv_double(&jb, &first, "b", (double)INFINITY);
  mwm_jb_ch(&jb, '}');
  CHECK(!jb.truncated);
  CHECK(strstr(jbuf, "\"a\":0") != NULL && strstr(jbuf, "\"b\":0") != NULL);

  /* 5. Narrow-area layout calculations stay non-negative and in-bounds */
  MwmRect rects[8];
  const MwmLayoutKind kinds[] = {
      MWM_LAYOUT_MASTER, MWM_LAYOUT_CENTERED_MASTER, MWM_LAYOUT_FIBONACCI, MWM_LAYOUT_DWINDLE};
  for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
    MwmLayoutSpec spec = {
        .area_x = 0,
        .area_y = 0,
        .area_w = 240,
        .area_h = 180,
        .gaps_in = 8,
        .gaps_out = 8,
        .smart_gaps = false,
        .monocle_fullscreen = false,
        .master_ratio = 0.55,
        .spiral_ratio = 0.55,
        .layout = kinds[k],
        .focused_idx = 0,
    };
    CHECK(mwm_layout_solve(&spec, 8, rects) == 8);
    for (int i = 0; i < 8; i++) {
      CHECK(rects[i].w >= 1 && rects[i].h >= 1);
      CHECK(rects[i].x >= 0 && rects[i].y >= 0);
    }
  }

  /* 6. Sandbox repeated forbidden fragment bypass blocked */
  CHECK(mwm_sandbox_is_forbidden_host_path("/tmp/.ssh_ok/.ssh"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/run/user/1000/wayland-0"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/run/user/1000/pulse/native"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/run/user/1000/at-spi-bus"));
  CHECK(mwm_sandbox_is_forbidden_host_path("/run/user/1000/keyring"));
  CHECK(MWM_SANDBOX_MAX_FS_RULES >= 16);

  /* 7. BMP BI_BITFIELDS custom RGBA masks & PNM maxval '#' boundary */
  char bmp_path[512];
  snprintf(bmp_path, sizeof(bmp_path), "%s/bitfields.bmp", tmp_root);
  uint8_t bmp[70];
  memset(bmp, 0, sizeof(bmp));
  bmp[0] = 'B'; bmp[1] = 'M';
  bmp[2] = 70; /* file size */
  bmp[10] = 66; /* pixel offset after 14 + 40 + 12 masks */
  bmp[14] = 40; /* DIB size */
  bmp[18] = 1;  /* width = 1 */
  bmp[22] = 1;  /* height = 1 */
  bmp[26] = 1;  /* planes */
  bmp[28] = 32; /* bpp */
  bmp[30] = 3;  /* BI_BITFIELDS */
  /* R mask = 0x000000FF, G mask = 0x0000FF00, B mask = 0x00FF0000 (ABGR order) */
  bmp[54] = 0xFF;
  bmp[59] = 0xFF;
  bmp[64] = 0xFF;
  /* Pixel: R=0x11, G=0x22, B=0x33, X=0xFF */
  bmp[66] = 0x11; bmp[67] = 0x22; bmp[68] = 0x33; bmp[69] = 0xFF;
  CHECK(write_bytes(bmp_path, (const char *)bmp, sizeof(bmp)));
  uint32_t *pix = NULL;
  int w = 0, h = 0;
  CHECK(modernwm_img_load_argb(bmp_path, &pix, &w, &h));
  CHECK(w == 1 && h == 1 && pix != NULL);
  if (pix) {
    CHECK(pix[0] == 0xFF112233u);
    free(pix);
    pix = NULL;
  }

  char ppm_path[512];
  snprintf(ppm_path, sizeof(ppm_path), "%s/hash_pixel.ppm", tmp_root);
  const char ppm_ok[] = "P6\n1 1\n255\n#AB";
  CHECK(write_bytes(ppm_path, ppm_ok, sizeof(ppm_ok) - 1));
  CHECK(modernwm_img_load_argb(ppm_path, &pix, &w, &h));
  if (pix) {
    CHECK(pix[0] == (0xFF000000u | ((uint32_t)'#' << 16) | ((uint32_t)'A' << 8) | (uint32_t)'B'));
    free(pix);
    pix = NULL;
  }

  const char ppm_bad[] = "P6\n1 1\n255#comment\nABC";
  CHECK(write_bytes(ppm_path, ppm_bad, sizeof(ppm_bad) - 1));
  CHECK(!modernwm_img_load_argb(ppm_path, &pix, &w, &h));
}

static void test_consolidation_common_and_launcher(const char *tmp_root) {
  /* 1. modernwm_trim_inplace() */
  CHECK(modernwm_trim_inplace(NULL) == NULL);
  char t1[] = "   hello world  \t\r\n";
  CHECK(strcmp(modernwm_trim_inplace(t1), "hello world") == 0);
  char t2[] = "   \t\r\n  ";
  CHECK(strcmp(modernwm_trim_inplace(t2), "") == 0);
  char t3[] = "";
  CHECK(strcmp(modernwm_trim_inplace(t3), "") == 0);
  char t4[] = "clean";
  CHECK(strcmp(modernwm_trim_inplace(t4), "clean") == 0);

  /* 2. modernwm_create_shm_file() */
  CHECK(modernwm_create_shm_file(0) == -1);
  CHECK(modernwm_create_shm_file(-16) == -1);
  int shm_fd = modernwm_create_shm_file(4096);
  CHECK(shm_fd >= 0);
  if (shm_fd >= 0) {
    struct stat st;
    CHECK(fstat(shm_fd, &st) == 0 && st.st_size == 4096);
    const char msg[] = "modernwm-shm-ok";
    CHECK(write(shm_fd, msg, sizeof(msg)) == (ssize_t)sizeof(msg));
    CHECK(lseek(shm_fd, 0, SEEK_SET) == 0);
    char rb[32] = {0};
    CHECK(read(shm_fd, rb, sizeof(msg)) == (ssize_t)sizeof(msg));
    CHECK(strcmp(rb, msg) == 0);
    close(shm_fd);
  }
  /* Verify relative XDG_RUNTIME_DIR falls back cleanly to /tmp */
  {
    const char *prev_rt = getenv("XDG_RUNTIME_DIR");
    char saved_rt[256] = {0};
    if (prev_rt) modernwm_safe_copy(saved_rt, sizeof(saved_rt), prev_rt);
    setenv("XDG_RUNTIME_DIR", "relative/bad", 1);
    int fd2 = modernwm_create_shm_file(128);
    CHECK(fd2 >= 0);
    if (fd2 >= 0) close(fd2);
    if (saved_rt[0]) setenv("XDG_RUNTIME_DIR", saved_rt, 1);
    else unsetenv("XDG_RUNTIME_DIR");
  }

  /* 3. mwm_ipc_find_socket() & mwm_ipc_client_call() */
  char reply[256] = {0};
  char found[256] = {0};
  CHECK(!mwm_ipc_find_socket(NULL, sizeof(found)));
  CHECK(!mwm_ipc_find_socket(found, 1));
  CHECK(mwm_ipc_client_call(NULL, reply, sizeof(reply), 500) == MWM_ERR_INVALID_ARG);
  CHECK(mwm_ipc_client_call("", reply, sizeof(reply), 500) == MWM_ERR_INVALID_ARG);
  CHECK(mwm_ipc_client_call("status\nget_config", reply, sizeof(reply), 500) == MWM_ERR_PARSE);
  CHECK(mwm_ipc_client_call("status\rget_config", reply, sizeof(reply), 500) == MWM_ERR_PARSE);
  CHECK(mwm_ipc_client_call("status\x01x", reply, sizeof(reply), 500) == MWM_ERR_PARSE);
  {
    char huge[MWM_IPC_MAX_MSG_BYTES + 16];
    memset(huge, 'a', sizeof(huge) - 1);
    huge[sizeof(huge) - 1] = '\0';
    CHECK(mwm_ipc_client_call(huge, reply, sizeof(reply), 500) == MWM_ERR_BOUNDS);
  }
  CHECK(mwm_ipc_client_call_path("/nonexistent/mwm-no-such.sock", "get_status",
                                 reply, sizeof(reply), 200) == MWM_ERR_IO);

  char sock_path[256];
  snprintf(sock_path, sizeof(sock_path), "%s/modernwm-ipc-test.sock", tmp_root);
  int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
  CHECK(lfd >= 0);
  if (lfd >= 0) {
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) < sizeof(addr.sun_path)) {
      memcpy(addr.sun_path, sock_path, strlen(sock_path) + 1);
      unlink(sock_path);
      if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
          listen(lfd, 8) == 0) {
        const char *prev_env = getenv("MODERNWM_IPC_SOCK");
        char saved_env[256] = {0};
        if (prev_env) modernwm_safe_copy(saved_env, sizeof(saved_env), prev_env);
        const char *prev_rt = getenv("XDG_RUNTIME_DIR");
        char saved_rt[256] = {0};
        if (prev_rt) modernwm_safe_copy(saved_rt, sizeof(saved_rt), prev_rt);

        /* Discover via XDG_RUNTIME_DIR scan when MODERNWM_IPC_SOCK is unset */
        unsetenv("MODERNWM_IPC_SOCK");
        setenv("XDG_RUNTIME_DIR", tmp_root, 1);
        CHECK(mwm_ipc_find_socket(found, sizeof(found)));
        CHECK(strcmp(found, sock_path) == 0);

        /* Discover via MODERNWM_IPC_SOCK override */
        setenv("MODERNWM_IPC_SOCK", sock_path, 1);
        found[0] = '\0';
        CHECK(mwm_ipc_find_socket(found, sizeof(found)));
        CHECK(strcmp(found, sock_path) == 0);

        pid_t pid = fork();
        if (pid == 0) {
          /* Handle socket-discovery probe connections plus 2 real commands */
          int handled = 0;
          for (int k = 0; k < 6 && handled < 2; k++) {
            int cfd = accept(lfd, NULL, NULL);
            if (cfd < 0) break;
            char inbuf[128] = {0};
            ssize_t rn = read(cfd, inbuf, sizeof(inbuf) - 1);
            if (rn > 0 && strncmp(inbuf, "get_status", 10) == 0) {
              const char *resp = "{\"ok\":true,\"active_workspace\":2}\n";
              (void)write(cfd, resp, strlen(resp));
              handled++;
            } else if (rn > 0 && strncmp(inbuf, "ping\t1", 6) == 0) {
              handled++;
            }
            close(cfd);
          }
          _exit(0);
        } else if (pid > 0) {
          memset(reply, 0, sizeof(reply));
          CHECK(mwm_ipc_client_call("get_status", reply, sizeof(reply), 1000) == MWM_OK);
          CHECK(strstr(reply, "\"active_workspace\":2") != NULL);
          /* Fire-and-forget explicit path + tab allowed */
          CHECK(mwm_ipc_client_call_path(sock_path, "ping\t1", NULL, 0, 500) == MWM_OK);
          int status = 0;
          waitpid(pid, &status, 0);
        }

        /* Unset env and point XDG_RUNTIME_DIR to empty subdir -> NOT_FOUND */
        char empty_dir[256];
        snprintf(empty_dir, sizeof(empty_dir), "%s/empty-rt", tmp_root);
        mkdir(empty_dir, 0700);
        unsetenv("MODERNWM_IPC_SOCK");
        setenv("XDG_RUNTIME_DIR", empty_dir, 1);
        CHECK(!mwm_ipc_find_socket(found, sizeof(found)));
        CHECK(mwm_ipc_client_call("get_status", reply, sizeof(reply), 200) == MWM_ERR_NOT_FOUND);
        rmdir(empty_dir);

        if (saved_env[0]) setenv("MODERNWM_IPC_SOCK", saved_env, 1);
        else unsetenv("MODERNWM_IPC_SOCK");
        if (saved_rt[0]) setenv("XDG_RUNTIME_DIR", saved_rt, 1);
        else unsetenv("XDG_RUNTIME_DIR");
      }
      unlink(sock_path);
    }
    close(lfd);
  }

  /* 4. mbar_launcher_filter() ranking & edge cases */
  MbarLauncherIndex *idx = (MbarLauncherIndex *)calloc(1, sizeof(*idx));
  CHECK(idx != NULL);
  if (idx) {
    idx->count = 5;
    idx->loaded = true;
    modernwm_safe_copy(idx->entries[0].name, sizeof(idx->entries[0].name), "Firefox");
    modernwm_safe_copy(idx->entries[0].exec, sizeof(idx->entries[0].exec), "firefox");
    modernwm_safe_copy(idx->entries[0].generic, sizeof(idx->entries[0].generic), "Web Browser");

    modernwm_safe_copy(idx->entries[1].name, sizeof(idx->entries[1].name), "Foot Terminal");
    modernwm_safe_copy(idx->entries[1].exec, sizeof(idx->entries[1].exec), "foot");
    modernwm_safe_copy(idx->entries[1].generic, sizeof(idx->entries[1].generic), "Terminal");

    modernwm_safe_copy(idx->entries[2].name, sizeof(idx->entries[2].name), "Foot");
    modernwm_safe_copy(idx->entries[2].exec, sizeof(idx->entries[2].exec), "foot");
    modernwm_safe_copy(idx->entries[2].generic, sizeof(idx->entries[2].generic), "Utility");

    modernwm_safe_copy(idx->entries[3].name, sizeof(idx->entries[3].name), "Barefoot Viewer");
    modernwm_safe_copy(idx->entries[3].exec, sizeof(idx->entries[3].exec), "barefoot");
    modernwm_safe_copy(idx->entries[3].generic, sizeof(idx->entries[3].generic), "Graphics");

    modernwm_safe_copy(idx->entries[4].name, sizeof(idx->entries[4].name), "Files");
    modernwm_safe_copy(idx->entries[4].exec, sizeof(idx->entries[4].exec), "thunar");
    modernwm_safe_copy(idx->entries[4].generic, sizeof(idx->entries[4].generic), "File Manager");

    MbarLauncherMatch out[8];
    memset(out, 0, sizeof(out));
    CHECK(mbar_launcher_filter(NULL, "foot", out, 8) == 0);
    CHECK(mbar_launcher_filter(idx, "foot", NULL, 8) == 0);
    CHECK(mbar_launcher_filter(idx, "foot", out, 0) == 0);
    CHECK(mbar_launcher_filter(idx, "", out, 8) == 5);
    /* Empty query sorts alphabetically: Barefoot Viewer (3) .. Foot Terminal (1) */
    CHECK(out[0].idx == 3 && out[4].idx == 1);

    /* Exact ("Foot") > prefix ("Foot Terminal") > substring ("Barefoot Viewer") */
    int n = mbar_launcher_filter(idx, "FOOT", out, 8);
    CHECK(n == 3);
    CHECK(out[0].idx == 2); /* exact name match */
    CHECK(out[1].idx == 1); /* prefix match */
    CHECK(out[2].idx == 3); /* substring match */
    CHECK(out[0].score > out[1].score && out[1].score > out[2].score);

    /* Fuzzy subsequence match ("fx" -> "Firefox") */
    n = mbar_launcher_filter(idx, "fx", out, 8);
    CHECK(n == 1 && out[0].idx == 0);

    /* Non-matching query returns 0 */
    CHECK(mbar_launcher_filter(idx, "zzzznotfound", out, 8) == 0);
    free(idx);
  }
}

/* -------------------------------------------------------------------------
 * Deep coverage & mutation-killing tests for waykey_common / policy / vault
 * ------------------------------------------------------------------------- */

typedef struct {
  uint32_t magic;
  uint32_t code;
  uint32_t payload_len;
} TestWkCtrlHdr;

static void test_waykey_common_deep(const char *tmp_root) {
  /* 1. Memory hygiene edge cases */
  waykey_secure_zero(NULL, 16);
  unsigned char zbuf[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  waykey_secure_zero(zbuf, 0);
  CHECK(zbuf[0] == 1);
  waykey_lock_mem(NULL, 8);
  waykey_lock_mem(zbuf, 0);
  waykey_lock_mem(zbuf, sizeof(zbuf));
  waykey_unlock_mem(NULL, 8);
  waykey_unlock_mem(zbuf, 0);
  waykey_unlock_mem(zbuf, sizeof(zbuf));

  /* Exact 64-char collection name allowed, 65 rejected */
  char name64[65];
  memset(name64, 'k', 64);
  name64[64] = '\0';
  CHECK(waykey_validate_collection_name(name64));
  CHECK(waykey_validate_collection_name("a0_-Z"));

  /* 2. waykey_ensure_private_dir() */
  CHECK(!waykey_ensure_private_dir(NULL, getuid()));
  CHECK(!waykey_ensure_private_dir("relative/dir", getuid()));
  char pdir[256], regf[256], symp[256];
  snprintf(pdir, sizeof(pdir), "%s/wk_priv", tmp_root);
  snprintf(regf, sizeof(regf), "%s/wk_regfile", tmp_root);
  snprintf(symp, sizeof(symp), "%s/wk_symlink", tmp_root);
  CHECK(mkdir(pdir, 0755) == 0);
  CHECK(waykey_ensure_private_dir(pdir, getuid()));
  struct stat st;
  CHECK(stat(pdir, &st) == 0 && (st.st_mode & 0777) == 0700);
  if (geteuid() != 0) {
    CHECK(!waykey_ensure_private_dir(pdir, getuid() + 1));
  }
  CHECK(write_bytes(regf, (const uint8_t *)"x", 1));
  CHECK(!waykey_ensure_private_dir(regf, getuid()));
  CHECK(symlink(pdir, symp) == 0);
  CHECK(!waykey_ensure_private_dir(symp, getuid()));
  unlink(symp);
  unlink(regf);

  /* Save env vars */
  const char *e_sock = getenv("WAYKEY_CONTROL_SOCK");
  const char *e_xrd  = getenv("XDG_RUNTIME_DIR");
  const char *e_vdir = getenv("WAYKEY_VAULT_DIR");
  const char *e_xdh  = getenv("XDG_DATA_HOME");
  const char *e_xcfg = getenv("XDG_CONFIG_HOME");
  const char *e_pol  = getenv("WAYKEY_POLICY_PATH");
  const char *e_home = getenv("HOME");
  char s_sock[256] = "", s_xrd[256] = "", s_vdir[256] = "", s_xdh[256] = "";
  char s_xcfg[256] = "", s_pol[256] = "", s_home[256] = "";
  if (e_sock) modernwm_safe_copy(s_sock, sizeof(s_sock), e_sock);
  if (e_xrd)  modernwm_safe_copy(s_xrd, sizeof(s_xrd), e_xrd);
  if (e_vdir) modernwm_safe_copy(s_vdir, sizeof(s_vdir), e_vdir);
  if (e_xdh)  modernwm_safe_copy(s_xdh, sizeof(s_xdh), e_xdh);
  if (e_xcfg) modernwm_safe_copy(s_xcfg, sizeof(s_xcfg), e_xcfg);
  if (e_pol)  modernwm_safe_copy(s_pol, sizeof(s_pol), e_pol);
  if (e_home) modernwm_safe_copy(s_home, sizeof(s_home), e_home);

  /* 3. waykey_get_control_socket_path() */
  char out[256];
  CHECK(!waykey_get_control_socket_path(getuid(), NULL, sizeof(out)));
  CHECK(!waykey_get_control_socket_path(getuid(), out, 32));
  setenv("WAYKEY_CONTROL_SOCK", "/tmp/wk-custom.sock", 1);
  CHECK(waykey_get_control_socket_path(getuid(), out, sizeof(out)));
  CHECK(strcmp(out, "/tmp/wk-custom.sock") == 0);
  /* Relative WAYKEY_CONTROL_SOCK ignored -> uses XDG_RUNTIME_DIR */
  setenv("WAYKEY_CONTROL_SOCK", "relative.sock", 1);
  setenv("XDG_RUNTIME_DIR", "/tmp/wk-rt", 1);
  CHECK(waykey_get_control_socket_path(getuid(), out, sizeof(out)));
  CHECK(strcmp(out, "/tmp/wk-rt/waykey/control.sock") == 0);
  /* Different UID ignores env and uses /run/user/<uid> */
  uid_t other_uid = getuid() + 42;
  CHECK(waykey_get_control_socket_path(other_uid, out, sizeof(out)));
  char expect_other[128];
  snprintf(expect_other, sizeof(expect_other), "/run/user/%lu/waykey/control.sock",
           (unsigned long)other_uid);
  CHECK(strcmp(out, expect_other) == 0);
  /* Relative XDG_RUNTIME_DIR falls back to /run/user/<uid> */
  unsetenv("WAYKEY_CONTROL_SOCK");
  setenv("XDG_RUNTIME_DIR", "rel/rt", 1);
  CHECK(waykey_get_control_socket_path(getuid(), out, sizeof(out)));
  snprintf(expect_other, sizeof(expect_other), "/run/user/%lu/waykey/control.sock",
           (unsigned long)getuid());
  CHECK(strcmp(out, expect_other) == 0);

  /* 4. waykey_get_vault_dir() */
  CHECK(!waykey_get_vault_dir(NULL, sizeof(out)));
  CHECK(!waykey_get_vault_dir(out, 32));
  char custom_vd[256];
  snprintf(custom_vd, sizeof(custom_vd), "%s/wk_vd_override/modernwm/keyring", tmp_root);
  setenv("WAYKEY_VAULT_DIR", custom_vd, 1);
  CHECK(waykey_get_vault_dir(out, sizeof(out)));
  CHECK(strcmp(out, custom_vd) == 0);
  CHECK(stat(out, &st) == 0 && (st.st_mode & 0777) == 0700);
  /* Too small buffer for override */
  CHECK(!waykey_get_vault_dir(out, 64) || strlen(custom_vd) < 64);
  unsetenv("WAYKEY_VAULT_DIR");

  char xdg_data[256];
  snprintf(xdg_data, sizeof(xdg_data), "%s/wk_xdh", tmp_root);
  setenv("XDG_DATA_HOME", xdg_data, 1);
  CHECK(waykey_get_vault_dir(out, sizeof(out)));
  char expect_vd[320];
  snprintf(expect_vd, sizeof(expect_vd), "%s/modernwm/keyring", xdg_data);
  CHECK(strcmp(out, expect_vd) == 0);
  char parent_mwm[320];
  snprintf(parent_mwm, sizeof(parent_mwm), "%s/modernwm", xdg_data);
  CHECK(stat(parent_mwm, &st) == 0 && (st.st_mode & 0777) == 0700);

  /* HOME fallback when XDG_DATA_HOME unset */
  unsetenv("XDG_DATA_HOME");
  char fake_home[256];
  snprintf(fake_home, sizeof(fake_home), "%s/wk_home", tmp_root);
  setenv("HOME", fake_home, 1);
  CHECK(waykey_get_vault_dir(out, sizeof(out)));
  snprintf(expect_vd, sizeof(expect_vd), "%s/.local/share/modernwm/keyring", fake_home);
  CHECK(strcmp(out, expect_vd) == 0);

  /* 5. waykey_get_policy_path() */
  CHECK(!waykey_get_policy_path(NULL, sizeof(out)));
  CHECK(!waykey_get_policy_path(out, 32));
  char pol_file[320];
  snprintf(pol_file, sizeof(pol_file), "%s/custom-pol.json", tmp_root);
  CHECK(write_bytes(pol_file, (const uint8_t *)"{\"actions\":[]}", 14));
  setenv("WAYKEY_POLICY_PATH", pol_file, 1);
  CHECK(waykey_get_policy_path(out, sizeof(out)));
  CHECK(strcmp(out, pol_file) == 0);
  unsetenv("WAYKEY_POLICY_PATH");

  char xdg_cfg[256], cfg_pol_dir[320], cfg_pol[360];
  snprintf(xdg_cfg, sizeof(xdg_cfg), "%s/wk_xcfg", tmp_root);
  snprintf(cfg_pol_dir, sizeof(cfg_pol_dir), "%s/modernwm", xdg_cfg);
  snprintf(cfg_pol, sizeof(cfg_pol), "%s/waykey-policy.json", cfg_pol_dir);
  CHECK(modernwm_mkdir_p(cfg_pol_dir));
  CHECK(write_bytes(cfg_pol, (const uint8_t *)"{\"actions\":[]}", 14));
  setenv("XDG_CONFIG_HOME", xdg_cfg, 1);
  CHECK(waykey_get_policy_path(out, sizeof(out)));
  CHECK(strcmp(out, cfg_pol) == 0);

  unsetenv("XDG_CONFIG_HOME");
  snprintf(cfg_pol_dir, sizeof(cfg_pol_dir), "%s/.config/modernwm", fake_home);
  snprintf(cfg_pol, sizeof(cfg_pol), "%s/waykey-policy.json", cfg_pol_dir);
  CHECK(modernwm_mkdir_p(cfg_pol_dir));
  CHECK(write_bytes(cfg_pol, (const uint8_t *)"{\"actions\":[]}", 14));
  CHECK(waykey_get_policy_path(out, sizeof(out)));
  CHECK(strcmp(out, cfg_pol) == 0);

  /* Missing everywhere (unless system policy exists) */
  unlink(cfg_pol);
  (void)waykey_get_policy_path(out, sizeof(out));

  /* 6. waykey_get_pid_exe() & waykey_is_pid_sandboxed() */
  char exe_buf[256];
  CHECK(!waykey_get_pid_exe(0, exe_buf, sizeof(exe_buf)));
  CHECK(!waykey_get_pid_exe(-5, exe_buf, sizeof(exe_buf)));
  CHECK(!waykey_get_pid_exe(getpid(), NULL, sizeof(exe_buf)));
  CHECK(!waykey_get_pid_exe(getpid(), exe_buf, 1));
  CHECK(waykey_get_pid_exe(getpid(), exe_buf, sizeof(exe_buf)));
  CHECK(exe_buf[0] == '/');
  CHECK(!waykey_get_pid_exe(99999999, exe_buf, sizeof(exe_buf)));

  CHECK(!waykey_is_pid_sandboxed(0));
  CHECK(!waykey_is_pid_sandboxed(-1));
  CHECK(!waykey_is_pid_sandboxed(getpid()));

  /* Fork child with MODERNWM_SANDBOX=off/0/ephemeral so /proc/<pid>/environ is populated */
  const char *sb_vals[3] = { "off", "0", "ephemeral" };
  bool sb_expect[3] = { false, false, true };
  for (int i = 0; i < 3; i++) {
    const char *prev_sb = getenv("MODERNWM_SANDBOX");
    char saved_sb[64] = "";
    if (prev_sb) modernwm_safe_copy(saved_sb, sizeof(saved_sb), prev_sb);
    setenv("MODERNWM_SANDBOX", sb_vals[i], 1);

    /* Exec /bin/sh so /proc/<pid>/environ contains MODERNWM_SANDBOX= */
    int ep[2] = {-1, -1}, hp[2] = {-1, -1};
    if (pipe(ep) == 0 && pipe(hp) == 0) {
      pid_t cpid = fork();
      if (cpid == 0) {
        close(ep[0]);
        close(hp[1]);
        dup2(hp[0], STDIN_FILENO);
        dup2(ep[1], STDOUT_FILENO);
        close(hp[0]);
        close(ep[1]);
        close(STDERR_FILENO);
        execl("/bin/sh", "sh", "-c", "printf R; read dummy", (char *)NULL);
        _exit(127);
      } else if (cpid > 0) {
        close(ep[1]);
        close(hp[0]);
        char rch = 0;
        if (read(ep[0], &rch, 1) == 1) {
          CHECK(waykey_is_pid_sandboxed(cpid) == sb_expect[i]);
        }
        close(ep[0]);
        close(hp[1]);
        kill(cpid, SIGKILL);
        waitpid(cpid, NULL, 0);
      } else {
        close(ep[0]);
        close(ep[1]);
        close(hp[0]);
        close(hp[1]);
      }
    } else {
      if (ep[0] >= 0) { close(ep[0]); close(ep[1]); }
      if (hp[0] >= 0) { close(hp[0]); close(hp[1]); }
    }
    if (saved_sb[0]) setenv("MODERNWM_SANDBOX", saved_sb, 1);
    else unsetenv("MODERNWM_SANDBOX");
  }

  /* 7. waykey_write_all_fd() & waykey_read_all_fd() (socketpair + pipe ENOTSOCK + timeout + EOF) */
  CHECK(!waykey_write_all_fd(-1, "abc", 3, 50));
  CHECK(!waykey_write_all_fd(1, NULL, 3, 50));
  CHECK(!waykey_read_all_fd(-1, out, 3, 50));
  CHECK(!waykey_read_all_fd(0, NULL, 3, 50));

  int sp[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0);
  const char *msg = "waykey-frame-roundtrip-0123456789";
  char rbuf[64] = {0};
  CHECK(waykey_write_all_fd(sp[0], msg, strlen(msg), 500));
  CHECK(waykey_read_all_fd(sp[1], rbuf, strlen(msg), 500));
  CHECK(strcmp(rbuf, msg) == 0);
  /* Blocking (-1 timeout) mode + 0-byte no-op */
  CHECK(waykey_write_all_fd(sp[0], msg, 0, -1));
  CHECK(waykey_read_all_fd(sp[1], rbuf, 0, -1));
  CHECK(waykey_write_all_fd(sp[0], msg, 8, -1));
  memset(rbuf, 0, sizeof(rbuf));
  CHECK(waykey_read_all_fd(sp[1], rbuf, 8, -1));
  CHECK(memcmp(rbuf, msg, 8) == 0);
  /* Read timeout when no data ready */
  CHECK(!waykey_read_all_fd(sp[1], rbuf, 4, 15));
  /* EOF when writer closes */
  close(sp[0]);
  CHECK(!waykey_read_all_fd(sp[1], rbuf, 4, 100));
  close(sp[1]);

  /* Pipe exercises ENOTSOCK fallback in waykey_write_all_fd + POLLERR on closed read end */
  int pfd[2];
  CHECK(pipe(pfd) == 0);
  CHECK(waykey_write_all_fd(pfd[1], "pipe-ok", 7, 200));
  memset(rbuf, 0, sizeof(rbuf));
  CHECK(waykey_read_all_fd(pfd[0], rbuf, 7, 200));
  CHECK(memcmp(rbuf, "pipe-ok", 7) == 0);
  close(pfd[0]);
  CHECK(!waykey_write_all_fd(pfd[1], "fail", 4, 100));
  close(pfd[1]);

  /* 8. waykey_ctrl_request / lock / unlock / sync_env against a real UNIX socket server */
  CHECK(waykey_ctrl_request(getuid(), WAYKEY_CTRL_PING, "x", WAYKEY_MAX_CTRL_FRAME + 1,
                            NULL, NULL, 100) == WAYKEY_CTRL_ERR_INVALID);
  CHECK(waykey_ctrl_request(getuid(), WAYKEY_CTRL_PING, NULL, 4,
                            NULL, NULL, 100) == WAYKEY_CTRL_ERR_INVALID);

  /* Non-socket regular file rejected */
  char bad_sock[256];
  snprintf(bad_sock, sizeof(bad_sock), "%s/not-a-sock", tmp_root);
  CHECK(write_bytes(bad_sock, (const uint8_t *)"x", 1));
  setenv("WAYKEY_CONTROL_SOCK", bad_sock, 1);
  CHECK(waykey_ctrl_request(getuid(), WAYKEY_CTRL_PING, NULL, 0, NULL, NULL, 100) ==
        WAYKEY_CTRL_ERR_GENERIC);
  unlink(bad_sock);

  /* Overlong socket path (>= sizeof(sun_path)) rejected */
  char long_sock[180];
  memset(long_sock, 'a', sizeof(long_sock) - 1);
  long_sock[0] = '/';
  long_sock[sizeof(long_sock) - 1] = '\0';
  setenv("WAYKEY_CONTROL_SOCK", long_sock, 1);
  CHECK(waykey_ctrl_request(getuid(), WAYKEY_CTRL_PING, NULL, 0, NULL, NULL, 100) ==
        WAYKEY_CTRL_ERR_GENERIC);

  /* Unlock & sync_env validation errors (never touch socket) */
  CHECK(waykey_ctrl_unlock(getuid(), "login", NULL, 5) == WAYKEY_CTRL_ERR_INVALID);
  CHECK(waykey_ctrl_unlock(getuid(), "login", "pw", 0) == WAYKEY_CTRL_ERR_INVALID);
  CHECK(waykey_ctrl_unlock(getuid(), "login", "pw", WAYKEY_MAX_PASS_LEN + 1) ==
        WAYKEY_CTRL_ERR_INVALID);
  CHECK(waykey_ctrl_unlock(getuid(), "../evil", "pw", 2) == WAYKEY_CTRL_ERR_INVALID);
  CHECK(waykey_ctrl_sync_env(getuid(), NULL, NULL, NULL) == WAYKEY_CTRL_ERR_INVALID);
  CHECK(waykey_ctrl_sync_env(getuid(), "", "", "") == WAYKEY_CTRL_ERR_INVALID);
  CHECK(waykey_ctrl_sync_env(getuid(), "wayland-0\nINJECT=1", NULL, NULL) == WAYKEY_CTRL_ERR_INVALID);
  CHECK(waykey_ctrl_sync_env(getuid(), NULL, "unix:path=/x\r\n", NULL) == WAYKEY_CTRL_ERR_INVALID);
  CHECK(waykey_ctrl_sync_env(getuid(), NULL, NULL, "42\nEVIL=1") == WAYKEY_CTRL_ERR_INVALID);
  {
    char huge_env[1100];
    memset(huge_env, 'x', sizeof(huge_env) - 1);
    huge_env[sizeof(huge_env) - 1] = '\0';
    CHECK(waykey_ctrl_sync_env(getuid(), huge_env, NULL, NULL) == WAYKEY_CTRL_ERR_INVALID);
  }

  /* Real UNIX socket server exercising all 8 frame exchanges */
  char csock[256];
  snprintf(csock, sizeof(csock), "%s/wk-ctrl.sock", tmp_root);
  int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  CHECK(lfd >= 0);
  if (lfd >= 0) {
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(csock) < sizeof(addr.sun_path)) {
      memcpy(addr.sun_path, csock, strlen(csock) + 1);
      unlink(csock);
      if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(lfd, 8) == 0) {
        setenv("WAYKEY_CONTROL_SOCK", csock, 1);
        pid_t spid = fork();
        if (spid == 0) {
          for (int k = 0; k < 8; k++) {
            int cfd = accept(lfd, NULL, NULL);
            if (cfd < 0) break;
            TestWkCtrlHdr req;
            if (!waykey_read_all_fd(cfd, &req, sizeof(req), 1000)) {
              close(cfd);
              continue;
            }
            uint8_t pbuf[1024];
            if (req.payload_len > 0 && req.payload_len <= sizeof(pbuf)) {
              if (!waykey_read_all_fd(cfd, pbuf, req.payload_len, 1000)) {
                close(cfd);
                continue;
              }
            }
            TestWkCtrlHdr rep = {.magic = WAYKEY_CTRL_MAGIC, .code = WAYKEY_CTRL_OK, .payload_len = 0};
            if (k == 0) {
              /* Ping returning payload */
              const char *rp = "PONG-OK";
              rep.payload_len = (uint32_t)strlen(rp);
              (void)waykey_write_all_fd(cfd, &rep, sizeof(rep), 1000);
              (void)waykey_write_all_fd(cfd, rp, rep.payload_len, 1000);
            } else if (k == 1) {
              /* Ping returning payload when client passes resp_out=NULL */
              const char *rp = "DISCARD";
              rep.payload_len = (uint32_t)strlen(rp);
              (void)waykey_write_all_fd(cfd, &rep, sizeof(rep), 1000);
              (void)waykey_write_all_fd(cfd, rp, rep.payload_len, 1000);
            } else if (k == 2) {
              /* Bad magic */
              rep.magic = 0xDEADBEEFU;
              (void)waykey_write_all_fd(cfd, &rep, sizeof(rep), 1000);
            } else if (k == 3) {
              /* Oversized reply */
              rep.payload_len = WAYKEY_MAX_CTRL_FRAME + 16;
              (void)waykey_write_all_fd(cfd, &rep, sizeof(rep), 1000);
            } else if (k == 4) {
              /* Truncated reply body */
              rep.payload_len = 32;
              (void)waykey_write_all_fd(cfd, &rep, sizeof(rep), 1000);
              (void)waykey_write_all_fd(cfd, "short", 5, 1000);
            } else if (k == 5) {
              /* Lock */
              rep.code = (req.code == WAYKEY_CTRL_LOCK && req.payload_len == 0)
                             ? WAYKEY_CTRL_OK : WAYKEY_CTRL_ERR_INVALID;
              (void)waykey_write_all_fd(cfd, &rep, sizeof(rep), 1000);
            } else if (k == 6) {
              /* Unlock: verify big-endian col_len + col + pw_len + pw */
              bool ok = (req.code == WAYKEY_CTRL_UNLOCK && req.payload_len == 2 + 5 + 2 + 6 &&
                         pbuf[0] == 0 && pbuf[1] == 5 && memcmp(pbuf + 2, "login", 5) == 0 &&
                         pbuf[7] == 0 && pbuf[8] == 6 && memcmp(pbuf + 9, "secr3t", 6) == 0);
              rep.code = ok ? WAYKEY_CTRL_OK : WAYKEY_CTRL_ERR_BAD_AUTH;
              (void)waykey_write_all_fd(cfd, &rep, sizeof(rep), 1000);
            } else if (k == 7) {
              /* Sync env */
              pbuf[req.payload_len < sizeof(pbuf) ? req.payload_len : sizeof(pbuf) - 1] = 0;
              bool ok = (req.code == WAYKEY_CTRL_SYNC_ENV &&
                         strstr((char *)pbuf, "WAYLAND_DISPLAY=wayland-1\n") != NULL &&
                         strstr((char *)pbuf, "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/bus\n") != NULL &&
                         strstr((char *)pbuf, "XDG_SESSION_ID=7\n") != NULL);
              rep.code = ok ? WAYKEY_CTRL_OK : WAYKEY_CTRL_ERR_INVALID;
              (void)waykey_write_all_fd(cfd, &rep, sizeof(rep), 1000);
            }
            close(cfd);
          }
          _exit(0);
        } else if (spid > 0) {
          uint8_t *resp = NULL;
          size_t rlen = 0;
          CHECK(waykey_ctrl_request(getuid(), WAYKEY_CTRL_PING, "hi", 2, &resp, &rlen, 1000) ==
                WAYKEY_CTRL_OK);
          CHECK(resp != NULL && rlen == 7 && strcmp((char *)resp, "PONG-OK") == 0);
          free(resp);

          CHECK(waykey_ctrl_request(getuid(), WAYKEY_CTRL_PING, NULL, 0, NULL, NULL, 1000) ==
                WAYKEY_CTRL_OK);
          CHECK(waykey_ctrl_request(getuid(), WAYKEY_CTRL_PING, NULL, 0, NULL, NULL, 1000) ==
                WAYKEY_CTRL_ERR_GENERIC);
          CHECK(waykey_ctrl_request(getuid(), WAYKEY_CTRL_PING, NULL, 0, NULL, NULL, 1000) ==
                WAYKEY_CTRL_ERR_GENERIC);
          CHECK(waykey_ctrl_request(getuid(), WAYKEY_CTRL_PING, NULL, 0, &resp, &rlen, 1000) ==
                WAYKEY_CTRL_ERR_GENERIC);
          CHECK(resp == NULL);

          CHECK(waykey_ctrl_lock(getuid()) == WAYKEY_CTRL_OK);
          CHECK(waykey_ctrl_unlock(getuid(), NULL, "secr3t", 6) == WAYKEY_CTRL_OK);
          CHECK(waykey_ctrl_sync_env(getuid(), "wayland-1", "unix:path=/run/bus", "7") ==
                WAYKEY_CTRL_OK);
          waitpid(spid, NULL, 0);
        }
      }
      unlink(csock);
    }
    close(lfd);
  }

  /* Restore env vars */
  if (s_sock[0]) setenv("WAYKEY_CONTROL_SOCK", s_sock, 1); else unsetenv("WAYKEY_CONTROL_SOCK");
  if (s_xrd[0])  setenv("XDG_RUNTIME_DIR", s_xrd, 1); else unsetenv("XDG_RUNTIME_DIR");
  if (s_vdir[0]) setenv("WAYKEY_VAULT_DIR", s_vdir, 1); else unsetenv("WAYKEY_VAULT_DIR");
  if (s_xdh[0])  setenv("XDG_DATA_HOME", s_xdh, 1); else unsetenv("XDG_DATA_HOME");
  if (s_xcfg[0]) setenv("XDG_CONFIG_HOME", s_xcfg, 1); else unsetenv("XDG_CONFIG_HOME");
  if (s_pol[0])  setenv("WAYKEY_POLICY_PATH", s_pol, 1); else unsetenv("WAYKEY_POLICY_PATH");
  if (s_home[0]) setenv("HOME", s_home, 1); else unsetenv("HOME");
}

static void test_waykey_policy_deep(const char *tmp_root) {
  CHECK(waykey_policy_rule_count(NULL) == 0);
  waykey_policy_free(NULL);

  /* 1. Risk classifier heuristics & labels */
  CHECK(waykey_policy_default_risk(NULL) == WAYKEY_RISK_NORMAL);
  CHECK(waykey_policy_default_risk("") == WAYKEY_RISK_NORMAL);
  CHECK(waykey_policy_default_risk("org.freedesktop.policykit.exec") == WAYKEY_RISK_HIGH);
  CHECK(waykey_policy_default_risk("org.freedesktop.udisks2.modify-device-system") == WAYKEY_RISK_HIGH);
  CHECK(waykey_policy_default_risk("org.freedesktop.udisks2.encrypted-unlock-system") == WAYKEY_RISK_HIGH);
  CHECK(waykey_policy_default_risk("org.freedesktop.systemd1.manage-unit-files") == WAYKEY_RISK_HIGH);
  CHECK(waykey_policy_default_risk("org.freedesktop.accounts.user-administration") == WAYKEY_RISK_HIGH);
  CHECK(waykey_policy_default_risk("org.freedesktop.fwupd.update-internal") == WAYKEY_RISK_HIGH);
  CHECK(waykey_policy_default_risk("org.freedesktop.packagekit.package-install") == WAYKEY_RISK_HIGH);
  CHECK(waykey_policy_default_risk("org.freedesktop.packagekit.system-update") == WAYKEY_RISK_HIGH);
  CHECK(waykey_policy_default_risk("org.freedesktop.systemd1.manage-units") == WAYKEY_RISK_ELEVATED);
  CHECK(waykey_policy_default_risk("org.freedesktop.NetworkManager.enable-disable-wifi") == WAYKEY_RISK_ELEVATED);
  CHECK(waykey_policy_default_risk("org.freedesktop.udisks2.filesystem-mount") == WAYKEY_RISK_ELEVATED);
  CHECK(waykey_policy_default_risk("org.freedesktop.login1.reboot") == WAYKEY_RISK_ELEVATED);
  CHECK(waykey_policy_default_risk("org.freedesktop.timedate1.set-time") == WAYKEY_RISK_ELEVATED);
  CHECK(waykey_policy_default_risk("org.example.ordinary") == WAYKEY_RISK_NORMAL);

  CHECK(strcmp(waykey_risk_label(WAYKEY_RISK_HIGH), "HIGH RISK") == 0);
  CHECK(strcmp(waykey_risk_label(WAYKEY_RISK_ELEVATED), "ELEVATED") == 0);
  CHECK(strcmp(waykey_risk_label(WAYKEY_RISK_NORMAL), "STANDARD") == 0);

  WaykeyPolicyEngine *eng = waykey_policy_new();
  CHECK(eng != NULL);
  char err[256] = "";

  /* 2. Null/empty & malformed JSON rejection */
  CHECK(!waykey_policy_load_string(NULL, "{}", 2, err, sizeof(err)));
  CHECK(!waykey_policy_load_string(eng, NULL, 2, err, sizeof(err)));
  CHECK(!waykey_policy_load_string(eng, "{}", 0, err, sizeof(err)));

  const char *bad_cases[] = {
      "[]",                                                          /* non-object root */
      "{}",                                                          /* missing actions */
      "{\"actions\":123}",                                           /* non-array actions */
      "{\"actions\":[123]}",                                         /* non-object action */
      "{\"actions\":[{}]}",                                          /* missing id */
      "{\"actions\":[{\"id\":\"\"}]}",                               /* empty id */
      "{\"actions\":[{\"id\":123}]}",                                /* non-string id */
      "{\"actions\":[{\"id\":\"a\",\"deny\":\"yes\"}]}",             /* non-bool deny */
      "{\"actions\":[{\"id\":\"a\",\"allowed\":\"no\"}]}",           /* non-bool allowed */
      "{\"actions\":[{\"id\":\"a\",\"audit\":1}]}",                  /* non-bool audit */
      "{\"actions\":[{\"id\":\"a\",\"risk\":\"bogus\"}]}",           /* invalid risk */
      "{\"actions\":[{\"id\":\"a\",\"risk\":5}]}",                   /* non-string risk */
      "{\"actions\":[{\"id\":\"a\",\"items\":\"bad\"}]}",            /* non-array items */
      "{\"actions\":[{\"id\":\"a\",\"items\":[1]}]}",                /* non-object item */
      "{\"actions\":[{\"id\":\"a\",\"items\":[{\"key\":\"\",\"op\":\"equals\",\"value\":\"x\"}]}]}",
      "{\"actions\":[{\"id\":\"a\",\"items\":[{\"key\":\"user.name\",\"op\":\"regex\",\"value\":\"x\"}]}]}",
      "{\"actions\":[{\"id\":\"a\",\"items\":[{\"key\":\"user.name\",\"op\":\"equals\",\"value\":[]}]}]}",
      "{\"actions\":[{\"id\":\"a\",\"items\":[{\"key\":\"user.name\",\"op\":\"equals\",\"value\":{}}]}]}",
      "{\"actions\":[{\"id\":\"a\",\"items\":[{\"key\":\"user.name\",\"op\":\"gt\",\"value\":\"str\"}]}]}",
      "{\"actions\":[{\"id\":\"a\",\"items\":[{\"key\":\"user.name\",\"op\":\"lt\",\"value\":true}]}]}",
      /* JSON syntax / escape / unicode / number faults */
      "{\"actions\":[{\"id\":\"a\",\"description\":\"bad\\escape\"}]}",
      "{\"actions\":[{\"id\":\"a\",\"description\":\"trail\\",
      "{\"actions\":[{\"id\":\"a\",\"description\":\"ctrl\x01char\"}]}",
      "{\"actions\":[{\"id\":\"a\",\"description\":\"\\u0000\"}]}",
      "{\"actions\":[{\"id\":\"a\",\"description\":\"\\u123G\"}]}",
      "{\"actions\":[{\"id\":\"a\",\"description\":\"\\u12\"}]}",
      "{\"actions\":[{\"id\":\"a\",\"description\":\"\\uD800\"}]}",
      "{\"actions\":[{\"id\":\"a\",\"description\":\"\\uD800\\u0041\"}]}",
      "{\"actions\":[{\"id\":\"a\",\"description\":\"\\uDC00\"}]}",
      "{\"actions\":[{\"id\":\"a\",\"items\":[{\"key\":\"k\",\"op\":\"gt\",\"value\":01}]}]}",
      "{\"actions\":[{\"id\":\"a\",\"items\":[{\"key\":\"k\",\"op\":\"gt\",\"value\":-01}]}]}",
      "{\"actions\":[{\"id\":\"a\",\"items\":[{\"key\":\"k\",\"op\":\"gt\",\"value\":1.}]}]}",
      "{\"actions\":[{\"id\":\"a\",\"items\":[{\"key\":\"k\",\"op\":\"gt\",\"value\":1e}]}]}",
      "{\"actions\":[{\"id\":\"a\",\"items\":[{\"key\":\"k\",\"op\":\"gt\",\"value\":1e+}]}]}",
      "{\"actions\":[{\"id\":\"a\",\"items\":[{\"key\":\"k\",\"op\":\"gt\",\"value\":-}]}]}",
      "{\"actions\":[{\"id\":\"a\",\"items\":[{\"key\":\"k\",\"op\":\"gt\",\"value\":1e500}]}]}",
      "{\"actions\":[{\"id\":\"a\",\"deny\":trueX}]}",
      "{\"actions\":[{\"id\":\"a\",\"deny\":false1}]}",
      "{\"actions\":[{\"id\":\"a\",\"extra\":nullZ}]}",
      "{\"actions\":[{\"id\":\"a\",\"extra\":xyz}]}",
      "{\"actions\":[{\"id\" \"missing-colon\"}]}",
      "{\"actions\":[{\"id\":\"a\",}]}",
      "{\"actions\":[{\"id\":\"a\" \"missing-comma\":\"b\"}]}",
      "{\"actions\":[{\"id\":\"a\"} \"missing-arr-comma\"]}",
      NULL,
  };
  for (int i = 0; bad_cases[i]; i++) {
    CHECK(!waykey_policy_load_string(eng, bad_cases[i], strlen(bad_cases[i]), err, sizeof(err)));
  }

  /* Deep object recursion (> 32) rejected */
  char deep_obj[512];
  size_t dp = 0;
  for (int i = 0; i < 36; i++) {
    memcpy(deep_obj + dp, "{\"a\":", 5);
    dp += 5;
  }
  deep_obj[dp++] = '0';
  for (int i = 0; i < 36; i++) deep_obj[dp++] = '}';
  deep_obj[dp] = '\0';
  CHECK(!waykey_policy_load_string(eng, deep_obj, dp, err, sizeof(err)));

  /* > WAYKEY_MAX_ITEMS (33 items) rejected */
  char many_items[4096];
  int mp = snprintf(many_items, sizeof(many_items), "{\"actions\":[{\"id\":\"a\",\"items\":[");
  for (int i = 0; i < 33; i++) {
    mp += snprintf(many_items + mp, sizeof(many_items) - (size_t)mp,
                   "%s{\"key\":\"user.name\",\"op\":\"equals\",\"value\":\"x\"}", i ? "," : "");
  }
  mp += snprintf(many_items + mp, sizeof(many_items) - (size_t)mp, "]}]}");
  CHECK(!waykey_policy_load_string(eng, many_items, (size_t)mp, err, sizeof(err)));

  /* 3. Valid complex JSON: all escapes, 1/2/3/4-byte UTF-8, numbers, bools, null, >4 elems/keys */
  const char *rich_json =
      "{"
      "  \"meta1\": 0,"
      "  \"meta2\": -42,"
      "  \"meta3\": 3.14,"
      "  \"meta4\": 1.5e+2,"
      "  \"meta5\": 2E-1,"
      "  \"meta6\": null,"
      "  \"meta7\": [1, 2, 3, 4, 5, 6],"
      "  \"actions\": ["
      "    {"
      "      \"id\": \"*\","
      "      \"description\": \"catchall \\\\ \\/ \\b \\f \\n \\r \\t \\u0041 \\u00E9 \\u20AC \\uD83D\\uDE00 long-description-over-32-bytes-for-realloc\","
      "      \"risk\": \"low\","
      "      \"audit\": false,"
      "      \"items\": []"
      "    },"
      "    {"
      "      \"id\": \"org.test.exact\","
      "      \"deny\": true,"
      "      \"risk\": \"critical\","
      "      \"description\": \"Exact overrides wildcard\""
      "    },"
      "    {"
      "      \"id\": \"org.test.ops\","
      "      \"risk\": \"medium\","
      "      \"deny\": true,"
      "      \"items\": ["
      "        { \"key\": \"action.id\", \"op\": \"equals\", \"value\": \"org.test.ops\" },"
      "        { \"key\": \"session.type\", \"op\": \"neq\", \"value\": \"x11\" },"
      "        { \"key\": \"desktop\", \"op\": \"contains\", \"value\": \"modern\" },"
      "        { \"key\": \"caller.exe\", \"op\": \"prefix\", \"value\": \"/usr/\" },"
      "        { \"key\": \"seat\", \"op\": \"in\", \"value\": \" seat1 , seat0 \" },"
      "        { \"key\": \"caller.sandboxed\", \"op\": \"equals\", \"value\": false }"
      "      ]"
      "    },"
      "    {"
      "      \"id\": \"org.test.num.gt\","
      "      \"deny\": true,"
      "      \"items\": [ { \"key\": \"user.name\", \"op\": \"gt\", \"value\": 10.5 } ]"
      "    },"
      "    {"
      "      \"id\": \"org.test.num.lt\","
      "      \"deny\": true,"
      "      \"items\": [ { \"key\": \"user.name\", \"op\": \"lt\", \"value\": 5 } ]"
      "    },"
      "    {"
      "      \"id\": \"org.test.nullval\","
      "      \"deny\": true,"
      "      \"items\": [ { \"key\": \"user.name\", \"op\": \"equals\", \"value\": null } ]"
      "    },"
      "    {"
      "      \"id\": \"org.test.unknownkey\","
      "      \"deny\": true,"
      "      \"items\": [ { \"key\": \"no.such.key\", \"op\": \"equals\", \"value\": \"x\" } ]"
      "    }"
      "  ]"
      "}";
  CHECK(waykey_policy_load_string(eng, rich_json, strlen(rich_json), err, sizeof(err)));
  CHECK(waykey_policy_rule_count(eng) == 7);

  /* Null query / null engine */
  WaykeyPolicyVerdict vn = waykey_policy_evaluate(eng, NULL);
  CHECK(vn.decision == WAYKEY_POLICY_PROMPT && vn.risk == WAYKEY_RISK_NORMAL);
  WaykeyPolicyQuery q = {.action_id = "org.test.exact", .caller_sandboxed = false};
  WaykeyPolicyVerdict v_noeng = waykey_policy_evaluate(NULL, &q);
  CHECK(v_noeng.decision == WAYKEY_POLICY_PROMPT);

  /* Pass-1 exact wins over earlier catch-all '*' */
  WaykeyPolicyVerdict ve = waykey_policy_evaluate(eng, &q);
  CHECK(ve.decision == WAYKEY_POLICY_DENY && ve.risk == WAYKEY_RISK_HIGH && ve.audit);
  CHECK(strcmp(ve.reason, "Exact overrides wildcard") == 0);

  /* Catch-all '*' matches unmatched action & decodes UTF-8 escapes */
  WaykeyPolicyQuery qc = {.action_id = "org.unmatched.anything", .caller_sandboxed = false};
  WaykeyPolicyVerdict vc = waykey_policy_evaluate(eng, &qc);
  CHECK(vc.decision == WAYKEY_POLICY_PROMPT && vc.risk == WAYKEY_RISK_NORMAL && !vc.audit);
  CHECK(strstr(vc.reason, "A \xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80") != NULL);

  /* All 6 string/bool operators + default seat0 */
  WaykeyPolicyQuery qops = {
      .action_id = "org.test.ops",
      .session_type = "wayland",
      .desktop = "modernwm",
      .caller_exe = "/usr/bin/app",
      .seat = NULL, /* defaults to "seat0" */
      .caller_sandboxed = false,
  };
  WaykeyPolicyVerdict vops = waykey_policy_evaluate(eng, &qops);
  CHECK(vops.decision == WAYKEY_POLICY_DENY && vops.risk == WAYKEY_RISK_ELEVATED);
  /* Flip one matcher -> falls through to catch-all PROMPT */
  qops.session_type = "x11";
  CHECK(waykey_policy_evaluate(eng, &qops).decision == WAYKEY_POLICY_PROMPT);
  qops.session_type = "wayland";
  qops.seat = "seat9";
  CHECK(waykey_policy_evaluate(eng, &qops).decision == WAYKEY_POLICY_PROMPT);

  /* Numeric gt / lt + equal/miss/non-numeric/nan */
  WaykeyPolicyQuery qnum = {.action_id = "org.test.num.gt", .username = "11", .caller_sandboxed = false};
  CHECK(waykey_policy_evaluate(eng, &qnum).decision == WAYKEY_POLICY_DENY);
  qnum.username = "10.5";
  CHECK(waykey_policy_evaluate(eng, &qnum).decision == WAYKEY_POLICY_PROMPT);
  qnum.username = "abc";
  CHECK(waykey_policy_evaluate(eng, &qnum).decision == WAYKEY_POLICY_PROMPT);
  qnum.username = "nan";
  CHECK(waykey_policy_evaluate(eng, &qnum).decision == WAYKEY_POLICY_PROMPT);

  qnum.action_id = "org.test.num.lt";
  qnum.username = "4.9";
  CHECK(waykey_policy_evaluate(eng, &qnum).decision == WAYKEY_POLICY_DENY);
  qnum.username = "5";
  CHECK(waykey_policy_evaluate(eng, &qnum).decision == WAYKEY_POLICY_PROMPT);

  /* Null value -> "null" & unknown key -> never matches */
  WaykeyPolicyQuery qnull = {.action_id = "org.test.nullval", .username = "null", .caller_sandboxed = false};
  CHECK(waykey_policy_evaluate(eng, &qnull).decision == WAYKEY_POLICY_DENY);
  WaykeyPolicyQuery qunk = {.action_id = "org.test.unknownkey", .username = "x", .caller_sandboxed = false};
  CHECK(waykey_policy_evaluate(eng, &qunk).decision == WAYKEY_POLICY_PROMPT);

  /* 4. waykey_policy_load_file() fault cases */
  CHECK(!waykey_policy_load_file(NULL, "x", err, sizeof(err)));
  CHECK(!waykey_policy_load_file(eng, NULL, err, sizeof(err)));
  CHECK(!waykey_policy_load_file(eng, "/nonexistent/waykey-policy.json", err, sizeof(err)));
  CHECK(!waykey_policy_load_file(eng, tmp_root, err, sizeof(err))); /* directory, not regular */
  char empty_pol[256];
  snprintf(empty_pol, sizeof(empty_pol), "%s/empty-pol.json", tmp_root);
  CHECK(write_bytes(empty_pol, (const uint8_t *)"", 0));
  CHECK(!waykey_policy_load_file(eng, empty_pol, err, sizeof(err)));
  unlink(empty_pol);

  waykey_policy_free(eng);
}

static void test_waykey_vault_deep(const char *tmp_root) {
  char vdir[256];
  snprintf(vdir, sizeof(vdir), "%s/wk_vault_deep", tmp_root);
  CHECK(waykey_ensure_private_dir(vdir, getuid()));

  /* 1. Lifecycle & validation edge cases */
  waykey_vault_free(NULL);
  waykey_vault_lock(NULL);
  CHECK(!waykey_vault_save(NULL));
  CHECK(waykey_vault_new(NULL, "login", "L") == NULL);
  CHECK(waykey_vault_new("", "login", "L") == NULL);
  char over_label[140];
  memset(over_label, 'L', sizeof(over_label) - 1);
  over_label[sizeof(over_label) - 1] = '\0';
  CHECK(waykey_vault_new(vdir, "login", over_label) == NULL);

  /* Non-OpenSSL host build stubs return false cleanly */
  uint8_t *spub = NULL, *ct = NULL, *pt = NULL;
  size_t spub_len = 0, ct_len = 0, pt_len = 0;
  uint8_t k16[WAYKEY_AES128_KEY_LEN] = {0}, iv16[WAYKEY_AES128_IV_LEN] = {0};
  CHECK(!waykey_dh_negotiate(k16, sizeof(k16), &spub, &spub_len, k16));
  CHECK(!waykey_aes128_cbc_encrypt(k16, k16, 4, iv16, &ct, &ct_len));
  CHECK(!waykey_aes128_cbc_decrypt(k16, iv16, k16, 16, &pt, &pt_len));

  /* Default label when NULL/empty */
  WaykeyVault *v = waykey_vault_new(vdir, "deep", NULL);
  CHECK(v != NULL && strcmp(v->label, "deep") == 0);

  /* Locked vault rejects all mutators/queries */
  CHECK(!waykey_vault_save(v));
  CHECK(waykey_vault_find_by_id(v, 1) == NULL);
  CHECK(waykey_vault_search(v, NULL, 0, NULL, 0) == 0);
  CHECK(!waykey_item_matches_attrs(NULL, NULL, 0));
  CHECK(waykey_vault_put_item(v, "L", "T", "text/plain", NULL, 0, (const uint8_t *)"x", 1, false) == 0);
  CHECK(!waykey_vault_set_item_secret(v, 1, (const uint8_t *)"x", 1, "text/plain"));
  CHECK(!waykey_vault_set_label(v, "New"));
  CHECK(!waykey_vault_set_item_label(v, 1, "New"));
  CHECK(!waykey_vault_set_item_attrs(v, 1, NULL, 0));
  CHECK(!waykey_vault_delete_item(v, 1));
  CHECK(!waykey_vault_change_password(v, "newpw", 5));

  /* Unlock invalid inputs & missing file with create_if_missing=false */
  CHECK(!waykey_vault_unlock(NULL, "pw", 2, true));
  CHECK(!waykey_vault_unlock(v, NULL, 2, true));
  CHECK(!waykey_vault_unlock(v, "pw", 0, true));
  CHECK(!waykey_vault_unlock(v, "pw", WAYKEY_MAX_PASS_LEN + 1, true));
  CHECK(!waykey_vault_unlock(v, "pw", 2, false));

  /* Symlink and directory at vault file path rejected */
  char sym_target[300];
  snprintf(sym_target, sizeof(sym_target), "%s/target.mkr", vdir);
  CHECK(write_bytes(sym_target, (const uint8_t *)"dummy", 5));
  CHECK(symlink(sym_target, v->file_path) == 0);
  CHECK(!waykey_vault_unlock(v, "pw", 2, false));
  unlink(v->file_path);
  unlink(sym_target);
  CHECK(mkdir(v->file_path, 0700) == 0);
  CHECK(!waykey_vault_unlock(v, "pw", 2, false));
  rmdir(v->file_path);

  /* Corrupt header fault-injection */
  uint8_t bad_hdr[80];
  memset(bad_hdr, 0, sizeof(bad_hdr));
  /* 1) Too small (< 72 bytes) */
  CHECK(write_bytes(v->file_path, bad_hdr, 40));
  CHECK(!waykey_vault_unlock(v, "pw", 2, false));
  /* 2) Bad magic */
  memcpy(bad_hdr, "BAD1", 4);
  CHECK(write_bytes(v->file_path, bad_hdr, 72));
  CHECK(!waykey_vault_unlock(v, "pw", 2, false));
  /* 3) Bad version */
  memcpy(bad_hdr, "WKY1", 4);
  bad_hdr[7] = 2; /* ver=2 */
  bad_hdr[11] = 0xFF; /* kdf_id */
  CHECK(write_bytes(v->file_path, bad_hdr, 72));
  CHECK(!waykey_vault_unlock(v, "pw", 2, false));
  /* 4) kdf_id == 0 */
  bad_hdr[7] = 1;
  bad_hdr[11] = 0;
  CHECK(write_bytes(v->file_path, bad_hdr, 72));
  CHECK(!waykey_vault_unlock(v, "pw", 2, false));
  /* 5) Unknown kdf_id == 99 */
  bad_hdr[11] = 99;
  CHECK(write_bytes(v->file_path, bad_hdr, 72));
  CHECK(!waykey_vault_unlock(v, "pw", 2, false));
  /* 6) Argon2id (1) with out-of-range mem/iters/lanes */
  bad_hdr[11] = 1;
  CHECK(write_bytes(v->file_path, bad_hdr, 72));
  CHECK(!waykey_vault_unlock(v, "pw", 2, false));
  /* 7) PBKDF2 (2) with out-of-range iters (0) */
  bad_hdr[11] = 2;
  CHECK(write_bytes(v->file_path, bad_hdr, 72));
  CHECK(!waykey_vault_unlock(v, "pw", 2, false));
  /* 8) payload_len mismatch vs file size */
  bad_hdr[11] = 0xFF;
  bad_hdr[55] = 8; /* claims 8 payload bytes in 72-byte file */
  CHECK(write_bytes(v->file_path, bad_hdr, 72));
  CHECK(!waykey_vault_unlock(v, "pw", 2, false));
  unlink(v->file_path);

  /* 2. Create real vault & test all CRUD, bounds, defaults, realloc growth, and search */
  const char *pw = "Deep-Vault-Pass-2026!";
  CHECK(waykey_vault_unlock(v, pw, strlen(pw), true));

  /* Field validation guards (prevents vault corruption & NULL-secret UB) */
  char s513[514], s257[258], s129[130], s2049[2050];
  memset(s513, 'a', 513); s513[513] = '\0';
  memset(s257, 'b', 257); s257[257] = '\0';
  memset(s129, 'c', 129); s129[129] = '\0';
  memset(s2049, 'd', 2049); s2049[2049] = '\0';
  CHECK(waykey_vault_put_item(v, "ok", "t", "c", NULL, 0, NULL, 4, false) == 0);
  CHECK(waykey_vault_put_item(v, "ok", "t", "c", NULL, 0, (const uint8_t *)"x", WAYKEY_MAX_SECRET_LEN + 1, false) == 0);
  CHECK(waykey_vault_put_item(v, "ok", "t", "c", NULL, WAYKEY_VAULT_MAX_ATTRS + 1, (const uint8_t *)"x", 1, false) == 0);
  CHECK(waykey_vault_put_item(v, s513, "t", "c", NULL, 0, (const uint8_t *)"x", 1, false) == 0);
  CHECK(waykey_vault_put_item(v, "ok", s257, "c", NULL, 0, (const uint8_t *)"x", 1, false) == 0);
  CHECK(waykey_vault_put_item(v, "ok", "t", s129, NULL, 0, (const uint8_t *)"x", 1, false) == 0);
  CHECK(waykey_vault_put_item(v, "ok", "t", "c", NULL, 1, (const uint8_t *)"x", 1, false) == 0);
  WaykeyAttr bad_a1 = {.key = NULL, .value = "v"};
  WaykeyAttr bad_a2 = {.key = "k", .value = NULL};
  WaykeyAttr bad_a3 = {.key = s257, .value = "v"};
  WaykeyAttr bad_a4 = {.key = "k", .value = s2049};
  CHECK(waykey_vault_put_item(v, "ok", "t", "c", &bad_a1, 1, (const uint8_t *)"x", 1, false) == 0);
  CHECK(waykey_vault_put_item(v, "ok", "t", "c", &bad_a2, 1, (const uint8_t *)"x", 1, false) == 0);
  CHECK(waykey_vault_put_item(v, "ok", "t", "c", &bad_a3, 1, (const uint8_t *)"x", 1, false) == 0);
  CHECK(waykey_vault_put_item(v, "ok", "t", "c", &bad_a4, 1, (const uint8_t *)"x", 1, false) == 0);

  /* Default label/type/content_type + 0-length secret */
  uint64_t id_empty = waykey_vault_put_item(v, NULL, "", NULL, NULL, 0, NULL, 0, false);
  CHECK(id_empty == 1);
  WaykeyItem *ie = waykey_vault_find_by_id(v, id_empty);
  CHECK(ie != NULL && strcmp(ie->label, "Secret") == 0 &&
        strcmp(ie->type, "org.freedesktop.Secret.Generic") == 0 &&
        strcmp(ie->content_type, "text/plain") == 0 && ie->secret_len == 0);
  CHECK(waykey_vault_find_by_id(v, 0) == NULL);
  CHECK(waykey_vault_find_by_id(v, 9999) == NULL);

  /* Add 18 items to exceed initial cap=16 (realloc v->items) AND WkBuf 512B growth */
  uint64_t bulk_ids[18];
  for (int i = 0; i < 18; i++) {
    char lbl[32], val[32], sec[64];
    snprintf(lbl, sizeof(lbl), "Item-%02d", i);
    snprintf(val, sizeof(val), "u%02d", i);
    snprintf(sec, sizeof(sec), "secret-payload-value-for-item-%02d", i);
    WaykeyAttr at[2] = {{.key = "group", .value = "bulk"}, {.key = "idx", .value = val}};
    bulk_ids[i] = waykey_vault_put_item(v, lbl, "t", "text/plain", at, 2,
                                        (const uint8_t *)sec, strlen(sec), false);
    CHECK(bulk_ids[i] > 0);
  }
  CHECK(v->n_items == 19);

  /* Search: out_ids == NULL returns full count; max_out caps writes; NULL query key skipped */
  WaykeyAttr q_bulk[2] = {{.key = NULL, .value = "ignored"}, {.key = "group", .value = "bulk"}};
  CHECK(waykey_vault_search(v, q_bulk, 2, NULL, 0) == 18);
  uint64_t cap_ids[3] = {0, 0, 0};
  CHECK(waykey_vault_search(v, q_bulk, 2, cap_ids, 3) == 18);
  CHECK(cap_ids[0] == bulk_ids[0] && cap_ids[2] == bulk_ids[2]);
  WaykeyAttr q_miss = {.key = "group", .value = "nope"};
  CHECK(waykey_vault_search(v, &q_miss, 1, cap_ids, 3) == 0);

  /* set_label / set_item_label / set_item_secret / set_item_attrs validation + updates */
  CHECK(!waykey_vault_set_label(v, NULL));
  CHECK(!waykey_vault_set_label(v, ""));
  CHECK(!waykey_vault_set_label(v, over_label));
  CHECK(waykey_vault_set_label(v, "Primary Keyring"));
  CHECK(strcmp(v->label, "Primary Keyring") == 0);

  CHECK(!waykey_vault_set_item_label(v, id_empty, NULL));
  CHECK(!waykey_vault_set_item_label(v, id_empty, s513));
  CHECK(!waykey_vault_set_item_label(v, 9999, "ok"));
  CHECK(waykey_vault_set_item_label(v, id_empty, "")); /* defaults to "Secret" */
  CHECK(waykey_vault_set_item_label(v, id_empty, "Renamed Item"));

  CHECK(!waykey_vault_set_item_secret(v, id_empty, NULL, 4, "text/plain"));
  CHECK(!waykey_vault_set_item_secret(v, id_empty, (const uint8_t *)"x", WAYKEY_MAX_SECRET_LEN + 1, "text/plain"));
  CHECK(!waykey_vault_set_item_secret(v, id_empty, (const uint8_t *)"x", 1, s129));
  CHECK(!waykey_vault_set_item_secret(v, 9999, (const uint8_t *)"x", 1, "text/plain"));
  CHECK(waykey_vault_set_item_secret(v, id_empty, (const uint8_t *)"updated", 7, NULL)); /* preserves ct */
  CHECK(waykey_vault_set_item_secret(v, id_empty, NULL, 0, "application/octet-stream"));

  CHECK(!waykey_vault_set_item_attrs(v, id_empty, NULL, 1));
  CHECK(!waykey_vault_set_item_attrs(v, id_empty, &bad_a3, 1));
  CHECK(!waykey_vault_set_item_attrs(v, id_empty, NULL, WAYKEY_VAULT_MAX_ATTRS + 1));
  CHECK(!waykey_vault_set_item_attrs(v, 9999, NULL, 0));
  WaykeyAttr new_a[2] = {{.key = "env", .value = "prod"}, {.key = "empty", .value = ""}};
  CHECK(waykey_vault_set_item_attrs(v, id_empty, new_a, 2));
  /* Query with NULL value matches "" attribute value */
  WaykeyAttr q_empty_val = {.key = "empty", .value = NULL};
  CHECK(waykey_vault_search(v, &q_empty_val, 1, cap_ids, 3) == 1 && cap_ids[0] == id_empty);
  /* Clear attributes (n_attrs = 0) */
  CHECK(waykey_vault_set_item_attrs(v, bulk_ids[0], NULL, 0));
  CHECK(waykey_vault_find_by_id(v, bulk_ids[0])->n_attrs == 0);

  /* Delete middle item (exercises memmove) & missing/zero IDs */
  CHECK(!waykey_vault_delete_item(v, 0));
  CHECK(!waykey_vault_delete_item(v, 9999));
  CHECK(waykey_vault_delete_item(v, bulk_ids[5]));
  CHECK(v->n_items == 18 && waykey_vault_find_by_id(v, bulk_ids[5]) == NULL);

  /* Re-open fresh vault handle from disk & verify persisted state */
  waykey_vault_free(v);
  v = waykey_vault_new(vdir, "deep", "IgnoredWhenOnDisk");
  CHECK(v != NULL && v->exists_on_disk);
  CHECK(waykey_vault_unlock(v, pw, strlen(pw), false));
  CHECK(strcmp(v->label, "Primary Keyring") == 0);
  CHECK(v->n_items == 18);
  ie = waykey_vault_find_by_id(v, id_empty);
  CHECK(ie != NULL && strcmp(ie->label, "Renamed Item") == 0 &&
        strcmp(ie->content_type, "application/octet-stream") == 0 && ie->n_attrs == 2);

  /* 3. Disk-failure rollback paths (works for both root and non-root via uncreatable dir) */
  char saved_path[sizeof(v->file_path)];
  memcpy(saved_path, v->file_path, sizeof(saved_path));
  snprintf(v->file_path, sizeof(v->file_path), "%s/no-such-dir/deep.mkr", tmp_root);

  size_t count_before = v->n_items;
  CHECK(waykey_vault_put_item(v, "FailAdd", "t", "c", NULL, 0, (const uint8_t *)"z", 1, false) == 0);
  CHECK(v->n_items == count_before);
  CHECK(waykey_vault_put_item(v, "FailRep", "t", "c", new_a, 2, (const uint8_t *)"z", 1, true) == 0);
  CHECK(strcmp(waykey_vault_find_by_id(v, id_empty)->label, "Renamed Item") == 0);
  CHECK(!waykey_vault_set_item_secret(v, id_empty, (const uint8_t *)"fail", 4, "text/xml"));
  CHECK(strcmp(waykey_vault_find_by_id(v, id_empty)->content_type, "application/octet-stream") == 0);
  CHECK(!waykey_vault_set_label(v, "FailVaultLabel"));
  CHECK(strcmp(v->label, "Primary Keyring") == 0);
  CHECK(!waykey_vault_set_item_label(v, id_empty, "FailItemLabel"));
  CHECK(strcmp(waykey_vault_find_by_id(v, id_empty)->label, "Renamed Item") == 0);
  WaykeyAttr fail_a = {.key = "k", .value = "v"};
  CHECK(!waykey_vault_set_item_attrs(v, id_empty, &fail_a, 1));
  CHECK(waykey_vault_find_by_id(v, id_empty)->n_attrs == 2);
  CHECK(!waykey_vault_delete_item(v, id_empty));
  CHECK(v->n_items == count_before && waykey_vault_find_by_id(v, id_empty) != NULL);
  CHECK(!waykey_vault_change_password(v, "FailNewPw", 9));
  CHECK(!waykey_vault_change_password(v, NULL, 5));
  CHECK(!waykey_vault_change_password(v, "pw", 0));
  CHECK(!waykey_vault_change_password(v, "pw", WAYKEY_MAX_PASS_LEN + 1));

  /* Restore real path and verify old password & vault remain intact */
  memcpy(v->file_path, saved_path, sizeof(saved_path));
  waykey_vault_lock(v);
  CHECK(waykey_vault_unlock(v, pw, strlen(pw), false));
  CHECK(v->n_items == count_before);
  waykey_vault_free(v);
}

int main(void) {
  /* Hard kernel-enforced watchdog so tests/mutants can never hang indefinitely */
  unsigned int timeout_sec = 5;
  const char *env_to = getenv("MWM_TEST_TIMEOUT_SEC");
  if (env_to && env_to[0]) {
    errno = 0;
    char *end_to = NULL;
    long v = strtol(env_to, &end_to, 10);
    if (errno == 0 && end_to != env_to && *end_to == '\0' && v >= 1 && v <= 60) {
      timeout_sec = (unsigned int)v;
    }
  }
  alarm(timeout_sec);

  const char *tmp_base = getenv("TMPDIR");
  if (!tmp_base || tmp_base[0] != '/') tmp_base = "/tmp";
  char tmpl[512];
  snprintf(tmpl, sizeof(tmpl), "%s/modernwm-test-XXXXXX", tmp_base);
  char *tmp_root = mkdtemp(tmpl);
  if (!tmp_root) {
    perror("mkdtemp");
    return 2;
  }

  test_safe_copy();
  test_mkdir_and_atomic_write(tmp_root);
  test_paths_and_xdg();
  test_hex_parsers();
  test_json_extractors();
  test_wallpaper_modes_and_scan(tmp_root);
  test_img_bmp_valid_and_faults(tmp_root);
  test_img_pnm_and_scaler(tmp_root);
  test_layout_and_tx_coalescing();
  test_keybind_and_argv_tokenizer();
  test_ipc_proto_and_socket_security();
  test_backlight_and_mpris(tmp_root);
  test_sandbox_policy_and_wipe(tmp_root);
  test_waykey_policy_and_common();
  test_waykey_vault(tmp_root);
  test_mutation_hardening_edges(tmp_root);
  test_common_audit_regressions(tmp_root);
  test_consolidation_common_and_launcher(tmp_root);
  test_waykey_common_deep(tmp_root);
  test_waykey_policy_deep(tmp_root);
  test_waykey_vault_deep(tmp_root);

  cleanup_tmp_root(tmp_root);

  if (g_failures > 0) {
    fprintf(stderr, "[modernwm-test] FAILED: %d/%d assertions failed\n",
            g_failures, g_tests_run);
    return 1;
  }
  printf("[modernwm-test] PASS: %d assertions passed\n", g_tests_run);
  return 0;
}
