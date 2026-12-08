#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "modernwm-img.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef MODERNWM_HAS_CAIRO_PANGO
#if defined(__has_include) && __has_include(<cairo/cairo.h>)
#include <cairo/cairo.h>
#else
#include <cairo.h>
#endif
#endif

#ifdef MODERNWM_HAS_LIBJPEG
#include <jpeglib.h>
#endif

#define MODERNWM_IMG_MAX_DIM 16384
#define MODERNWM_IMG_MAX_PIXELS (134217728ULL) /* 128M pixels (~512 MB ARGB cap) */

static inline uint32_t img_make_argb(uint8_t a, uint8_t r, uint8_t g, uint8_t b) {
  return ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

_Static_assert(MODERNWM_IMG_MAX_PIXELS <= (uint64_t)(SIZE_MAX / sizeof(uint32_t)),
               "MODERNWM_IMG_MAX_PIXELS exceeds size_t byte capacity");

static bool img_dims_safe(int w, int h, size_t *out_bytes) {
  if (w <= 0 || h <= 0 || w > MODERNWM_IMG_MAX_DIM || h > MODERNWM_IMG_MAX_DIM) {
    return false;
  }
  uint64_t npix = (uint64_t)w * (uint64_t)h;
  if (npix > MODERNWM_IMG_MAX_PIXELS) {
    return false;
  }
  if (out_bytes) *out_bytes = (size_t)npix * sizeof(uint32_t);
  return true;
}

#if defined(MODERNWM_HAS_CAIRO_PANGO) || defined(MODERNWM_HAS_LIBJPEG)
static uint32_t img_rd_be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static bool img_u32_dims_safe(uint32_t w, uint32_t h) {
  if (w == 0 || h == 0 || w > (uint32_t)MODERNWM_IMG_MAX_DIM ||
      h > (uint32_t)MODERNWM_IMG_MAX_DIM) {
    return false;
  }
  return (uint64_t)w * (uint64_t)h <= MODERNWM_IMG_MAX_PIXELS;
}
#endif

#ifdef MODERNWM_HAS_CAIRO_PANGO
/* Pre-decode PNG dimension check (audit F7): * 1 = IHDR dims within caps,
 * -1 = IHDR dims over caps (reject BEFORE the decoder allocates),
 *  0 = dims undetermined (fall through to the decoder; the post-decode
 *      img_dims_safe() check remains as defence in depth). */
static int img_png_precheck(FILE *fp) {
  if (!fp || fseek(fp, 0, SEEK_SET) != 0) return 0;
  static const uint8_t k_sig[8] = {0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au};
  uint8_t sig[8];
  if (fread(sig, 1, sizeof(sig), fp) != sizeof(sig) ||
      memcmp(sig, k_sig, sizeof(k_sig)) != 0) {
    return 0;
  }
  uint8_t hdr[8];
  if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr) ||
      memcmp(hdr + 4, "IHDR", 4) != 0 || img_rd_be32(hdr) < 13u) {
    return 0;
  }
  uint8_t dim[8];
  if (fread(dim, 1, sizeof(dim), fp) != sizeof(dim)) return 0;
  return img_u32_dims_safe(img_rd_be32(dim), img_rd_be32(dim + 4)) ? 1 : -1;
}
#endif

#ifdef MODERNWM_HAS_LIBJPEG
/* Pre-decode JPEG dimension check (audit F7): scan markers for the first
 * SOFn segment (C0..CF except C4/C8/CC) and apply the same caps before
 * libjpeg allocates anything. Tri-state as img_png_precheck(). */
static int img_jpeg_precheck(FILE *fp) {
  if (!fp || fseek(fp, 0, SEEK_SET) != 0) return 0;
  if (fgetc(fp) != 0xFF || fgetc(fp) != 0xD8) return 0; /* SOI */
  for (int seg = 0; seg < 4096; seg++) {
    int c;
    do {
      c = fgetc(fp);
      if (c == EOF) return 0;
    } while (c != 0xFF);
    int marker;
    do {
      marker = fgetc(fp);
      if (marker == EOF) return 0;
    } while (marker == 0xFF); /* skip fill bytes */
    if (marker == 0x00) continue;                    /* stuffed FF, not a marker */
    if (marker == 0xD9) return 0;                    /* EOI before any SOF */
    if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue; /* no length */
    int hi = fgetc(fp), lo = fgetc(fp);
    if (hi == EOF || lo == EOF) return 0;
    int seglen = (hi << 8) | lo;                     /* includes the 2 length bytes */
    if (seglen < 2) return 0;
    bool sof = (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 &&
                marker != 0xC8 && marker != 0xCC);
    if (sof) {
      if (seglen < 7) return 0; /* precision + height + width need 5 payload bytes */
      int b0 = fgetc(fp), b1 = fgetc(fp), b2 = fgetc(fp), b3 = fgetc(fp), b4 = fgetc(fp);
      if (b0 == EOF || b1 == EOF || b2 == EOF || b3 == EOF || b4 == EOF) return 0;
      uint32_t h = (uint32_t)((b1 << 8) | b2);
      uint32_t w = (uint32_t)((b3 << 8) | b4);
      return img_u32_dims_safe(w, h) ? 1 : -1;
    }
    if (marker == 0xDA) return 0; /* SOS begins: SOF must precede it */
    if (fseek(fp, (long)(seglen - 2), SEEK_CUR) != 0) return 0;
  }
  return 0;
}
#endif

#ifdef MODERNWM_HAS_CAIRO_PANGO
static cairo_status_t mwm_cairo_read_fp(void *closure, unsigned char *data,
                                        unsigned int length) {
  FILE *fp = (FILE *)closure;
  if (!fp) return CAIRO_STATUS_READ_ERROR;
  return (fread(data, 1, length, fp) == length) ? CAIRO_STATUS_SUCCESS
                                                : CAIRO_STATUS_READ_ERROR;
}

static bool load_png_cairo(FILE *fp, uint32_t **out_pixels,
                           int *out_w, int *out_h) {
  cairo_surface_t *surf = cairo_image_surface_create_from_png_stream(mwm_cairo_read_fp, fp);
  if (!surf || cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
    if (surf) cairo_surface_destroy(surf);
    return false;
  }
  int sw = cairo_image_surface_get_width(surf);
  int sh = cairo_image_surface_get_height(surf);
  size_t nbytes = 0;
  if (!img_dims_safe(sw, sh, &nbytes)) {
    cairo_surface_destroy(surf);
    return false;
  }

  cairo_surface_t *argb = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, sw, sh);
  if (!argb || cairo_surface_status(argb) != CAIRO_STATUS_SUCCESS) {
    if (argb) cairo_surface_destroy(argb);
    cairo_surface_destroy(surf);
    return false;
  }

  cairo_t *cr = cairo_create(argb);
  if (!cr || cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
    if (cr) cairo_destroy(cr);
    cairo_surface_destroy(argb);
    cairo_surface_destroy(surf);
    return false;
  }
  cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_surface(cr, surf, 0, 0);
  cairo_paint(cr);
  cairo_destroy(cr);
  cairo_surface_flush(argb);
  cairo_surface_destroy(surf);

  uint32_t *pix = malloc(nbytes);
  if (!pix) {
    cairo_surface_destroy(argb);
    return false;
  }

  const unsigned char *data = cairo_image_surface_get_data(argb);
  int stride = cairo_image_surface_get_stride(argb);
  if (!data || stride < sw * 4) {
    free(pix);
    cairo_surface_destroy(argb);
    return false;
  }
  for (int y = 0; y < sh; y++) {
    const uint32_t *srow = (const uint32_t *)(data + (size_t)y * (size_t)stride);
    uint32_t *drow = pix + (size_t)y * (size_t)sw;
    for (int x = 0; x < sw; x++) {
      uint32_t c = srow[x];
      uint32_t a = (c >> 24) & 0xFFu;
      uint32_t r = (c >> 16) & 0xFFu;
      uint32_t g = (c >> 8) & 0xFFu;
      uint32_t b = c & 0xFFu;
      if (a > 0u && a < 255u) {
        r = (r * 255u + a / 2u) / a;
        g = (g * 255u + a / 2u) / a;
        b = (b * 255u + a / 2u) / a;
        if (r > 255u) r = 255u;
        if (g > 255u) g = 255u;
        if (b > 255u) b = 255u;
      } else if (a == 0u) {
        r = g = b = 0u;
      }
      drow[x] = img_make_argb((uint8_t)a, (uint8_t)r, (uint8_t)g, (uint8_t)b);
    }
  }

  cairo_surface_destroy(argb);
  *out_pixels = pix;
  *out_w = sw;
  *out_h = sh;
  return true;
}
#endif

#ifdef MODERNWM_HAS_LIBJPEG
struct mwm_jpeg_err_mgr {
  struct jpeg_error_mgr pub;
  jmp_buf setjmp_buf;
};

static void mwm_jpeg_error_exit(j_common_ptr cinfo) {
  struct mwm_jpeg_err_mgr *err = (struct mwm_jpeg_err_mgr *)cinfo->err;
  longjmp(err->setjmp_buf, 1);
}

static void mwm_jpeg_output_message(j_common_ptr cinfo) {
  (void)cinfo; /* Silence libjpeg stderr spam on malformed files */
}

static bool load_jpeg_turbo(FILE *fp, uint32_t **out_pixels,
                            int *out_w, int *out_h) {
  if (!fp) return false;

  struct jpeg_decompress_struct cinfo;
  memset(&cinfo, 0, sizeof(cinfo));
  struct mwm_jpeg_err_mgr jerr;
  uint32_t *volatile pix = NULL;
  unsigned char *volatile rowbuf = NULL;
  volatile bool created = false;

  cinfo.err = jpeg_std_error(&jerr.pub);
  jerr.pub.error_exit = mwm_jpeg_error_exit;
  jerr.pub.output_message = mwm_jpeg_output_message;

  if (setjmp(jerr.setjmp_buf)) {
    if (created) jpeg_destroy_decompress(&cinfo);
    free((void *)rowbuf);
    free((void *)pix);
    return false;
  }

  jpeg_create_decompress(&cinfo);
  created = true;
  jpeg_stdio_src(&cinfo, fp);
  if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
    jpeg_destroy_decompress(&cinfo);
    return false;
  }

  cinfo.out_color_space = JCS_RGB;
  jpeg_start_decompress(&cinfo);

  int sw = (int)cinfo.output_width;
  int sh = (int)cinfo.output_height;
  int ncomp = (int)cinfo.output_components;
  size_t nbytes = 0;
  if (ncomp != 3 || !img_dims_safe(sw, sh, &nbytes)) {
    jpeg_destroy_decompress(&cinfo);
    return false;
  }

  pix = malloc(nbytes);
  rowbuf = malloc((size_t)sw * 3u);
  if (!pix || !rowbuf) {
    jpeg_destroy_decompress(&cinfo);
    free((void *)rowbuf);
    free((void *)pix);
    return false;
  }

  int y = 0;
  while (cinfo.output_scanline < cinfo.output_height && y < sh) {
    JSAMPROW rowptr = (JSAMPROW)(unsigned char *)rowbuf;
    jpeg_read_scanlines(&cinfo, &rowptr, 1);
    uint32_t *drow = (uint32_t *)pix + (size_t)y * (size_t)sw;
    const unsigned char *s = (const unsigned char *)rowbuf;
    for (int x = 0; x < sw; x++) {
      drow[x] = img_make_argb(255u, s[x * 3 + 0], s[x * 3 + 1], s[x * 3 + 2]);
    }
    y++;
  }

  jpeg_finish_decompress(&cinfo);
  jpeg_destroy_decompress(&cinfo);
  free((void *)rowbuf);

  *out_pixels = (uint32_t *)pix;
  *out_w = sw;
  *out_h = sh;
  return true;
}
#endif

static uint16_t rd_le16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint8_t bmp_extract_mask(uint32_t pixel, uint32_t mask) {
  if (mask == 0u) return 0u;
  unsigned int shift = 0u;
  uint32_t m = mask;
  while ((m & 1u) == 0u) {
    m >>= 1u;
    shift++;
  }
  uint32_t val = (pixel & mask) >> shift;
  if (m == 0xFFu) return (uint8_t)val;
  return (uint8_t)(((uint64_t)val * 255u + (m / 2u)) / m);
}

static bool load_bmp_native(FILE *fp, uint64_t file_size, uint32_t **out_pixels,
                            int *out_w, int *out_h) {
  uint8_t hdr[54];
  if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
    return false;
  }

  uint32_t pix_off = rd_le32(hdr + 10);
  uint32_t dib_sz = rd_le32(hdr + 14);
  int32_t raw_w = (int32_t)rd_le32(hdr + 18);
  int32_t raw_h = (int32_t)rd_le32(hdr + 22);
  uint16_t planes = rd_le16(hdr + 26);
  uint16_t bpp = rd_le16(hdr + 28);
  uint32_t comp = rd_le32(hdr + 30);

  if (dib_sz < 40u || pix_off < 54u || planes != 1u || (bpp != 24u && bpp != 32u) ||
      (comp != 0u && !(comp == 3u && bpp == 32u))) {
    return false;
  }

  /* Parse BI_BITFIELDS channel masks when present after the 54-byte header */
  uint32_t r_mask = 0x00FF0000u;
  uint32_t g_mask = 0x0000FF00u;
  uint32_t b_mask = 0x000000FFu;
  uint32_t a_mask = 0xFF000000u;
  bool use_masks = false;
  if (comp == 3u && pix_off >= 66u && file_size >= 66u) {
    uint8_t mbuf[16] = {0};
    size_t mread = (pix_off >= 70u && dib_sz >= 56u && file_size >= 70u) ? 16u : 12u;
    if (fread(mbuf, 1, mread, fp) != mread) {
      return false;
    }
    r_mask = rd_le32(mbuf + 0);
    g_mask = rd_le32(mbuf + 4);
    b_mask = rd_le32(mbuf + 8);
    a_mask = (mread == 16u) ? rd_le32(mbuf + 12) : 0u;
    if (r_mask == 0u || g_mask == 0u || b_mask == 0u ||
        (r_mask & g_mask) != 0u || (r_mask & b_mask) != 0u || (g_mask & b_mask) != 0u) {
      return false;
    }
    use_masks = true;
  }

  if (raw_h == INT32_MIN) {
    return false;
  }
  bool top_down = (raw_h < 0);
  int sw = raw_w;
  int sh = top_down ? -raw_h : raw_h;
  size_t nbytes = 0;
  if (!img_dims_safe(sw, sh, &nbytes)) {
    return false;
  }

  size_t row_bytes = (bpp == 24u) ? ((((size_t)sw * 3u) + 3u) & ~3u)
                                  : ((size_t)sw * 4u);
  uint64_t need_bytes = (uint64_t)pix_off + (uint64_t)row_bytes * (uint64_t)sh;
  if (need_bytes > file_size) {
    return false;
  }
  if (fseek(fp, (long)pix_off, SEEK_SET) != 0) {
    return false;
  }

  uint32_t *pix = malloc(nbytes);
  uint8_t *row = malloc(row_bytes);
  if (!pix || !row) {
    free(row);
    free(pix);
    return false;
  }

  for (int y = 0; y < sh; y++) {
    if (fread(row, 1, row_bytes, fp) != row_bytes) {
      free(row);
      free(pix);
      return false;
    }
    int dy = top_down ? y : (sh - 1 - y);
    uint32_t *drow = pix + (size_t)dy * (size_t)sw;
    if (bpp == 24u) {
      for (int x = 0; x < sw; x++) {
        uint8_t b = row[x * 3 + 0];
        uint8_t g = row[x * 3 + 1];
        uint8_t r = row[x * 3 + 2];
        drow[x] = img_make_argb(255u, r, g, b);
      }
    } else if (use_masks) {
      bool any_alpha = false;
      if (a_mask != 0u) {
        for (int x = 0; x < sw; x++) {
          if ((rd_le32(row + (size_t)x * 4u) & a_mask) != 0u) {
            any_alpha = true;
            break;
          }
        }
      }
      for (int x = 0; x < sw; x++) {
        uint32_t px = rd_le32(row + (size_t)x * 4u);
        uint8_t r = bmp_extract_mask(px, r_mask);
        uint8_t g = bmp_extract_mask(px, g_mask);
        uint8_t b = bmp_extract_mask(px, b_mask);
        uint8_t a = (a_mask != 0u && any_alpha) ? bmp_extract_mask(px, a_mask) : 255u;
        drow[x] = img_make_argb(a, r, g, b);
      }
    } else {
      bool any_alpha = false;
      for (int x = 0; x < sw; x++) {
        if (row[x * 4 + 3] != 0u) {
          any_alpha = true;
          break;
        }
      }
      for (int x = 0; x < sw; x++) {
        uint8_t b = row[x * 4 + 0];
        uint8_t g = row[x * 4 + 1];
        uint8_t r = row[x * 4 + 2];
        uint8_t a = any_alpha ? row[x * 4 + 3] : 255u;
        drow[x] = img_make_argb(a, r, g, b);
      }
    }
  }

  free(row);
  *out_pixels = pix;
  *out_w = sw;
  *out_h = sh;
  return true;
}

static bool pnm_next_token(FILE *fp, char *buf, size_t cap, bool allow_trailing_comment) {
  int c;
  for (;;) {
    c = fgetc(fp);
    if (c == EOF) return false;
    if (c == '#') {
      while ((c = fgetc(fp)) != EOF && c != '\n') {}
      continue;
    }
    if (!isspace(c)) break;
  }
  size_t len = 0;
  while (c != EOF && !isspace(c) && !(allow_trailing_comment && c == '#')) {
    if (len + 1 >= cap) return false;
    buf[len++] = (char)c;
    c = fgetc(fp);
  }
  if (allow_trailing_comment && c == '#') {
    while ((c = fgetc(fp)) != EOF && c != '\n') {}
  }
  if (c == EOF) return false;
  if (!allow_trailing_comment && !isspace(c)) return false;
  buf[len] = '\0';
  return true;
}

static bool pnm_parse_pos_int(const char *tok, int *out) {
  if (!isdigit((unsigned char)tok[0])) return false;
  errno = 0;
  char *endp = NULL;
  long v = strtol(tok, &endp, 10);
  if (errno == ERANGE || *endp != '\0' || v <= 0 || v > INT_MAX) {
    return false;
  }
  *out = (int)v;
  return true;
}

static bool load_pnm_native(FILE *fp, uint64_t file_size, uint32_t **out_pixels,
                            int *out_w, int *out_h) {
  char magic[16], ws[32], hs[32], ms[32];
  if (!pnm_next_token(fp, magic, sizeof(magic), true) ||
      (strcmp(magic, "P6") != 0 && strcmp(magic, "P5") != 0) ||
      !pnm_next_token(fp, ws, sizeof(ws), true) ||
      !pnm_next_token(fp, hs, sizeof(hs), true) ||
      !pnm_next_token(fp, ms, sizeof(ms), false)) {
    return false;
  }

  int sw = 0, sh = 0, maxval = 0;
  size_t nbytes = 0;
  if (!pnm_parse_pos_int(ws, &sw) ||
      !pnm_parse_pos_int(hs, &sh) ||
      !pnm_parse_pos_int(ms, &maxval) ||
      maxval > 255 || !img_dims_safe(sw, sh, &nbytes)) {
    return false;
  }

  bool is_rgb = (magic[1] == '6');
  size_t row_bytes = (size_t)sw * (is_rgb ? 3u : 1u);
  long data_pos = ftell(fp);
  if (data_pos < 0 ||
      (uint64_t)data_pos + (uint64_t)row_bytes * (uint64_t)sh > file_size) {
    return false;
  }

  uint32_t *pix = malloc(nbytes);
  uint8_t *row = malloc(row_bytes);
  if (!pix || !row) {
    free(row);
    free(pix);
    return false;
  }

  unsigned umax = (unsigned)maxval;
  for (int y = 0; y < sh; y++) {
    if (fread(row, 1, row_bytes, fp) != row_bytes) {
      free(row);
      free(pix);
      return false;
    }
    uint32_t *drow = pix + (size_t)y * (size_t)sw;
    if (is_rgb) {
      for (int x = 0; x < sw; x++) {
        unsigned rv = row[x * 3 + 0];
        unsigned gv = row[x * 3 + 1];
        unsigned bv = row[x * 3 + 2];
        if (rv > umax) rv = umax;
        if (gv > umax) gv = umax;
        if (bv > umax) bv = umax;
        uint8_t r = (uint8_t)((rv * 255u + umax / 2u) / umax);
        uint8_t g = (uint8_t)((gv * 255u + umax / 2u) / umax);
        uint8_t b = (uint8_t)((bv * 255u + umax / 2u) / umax);
        drow[x] = img_make_argb(255u, r, g, b);
      }
    } else {
      for (int x = 0; x < sw; x++) {
        unsigned vv = row[x];
        if (vv > umax) vv = umax;
        uint8_t v = (uint8_t)((vv * 255u + umax / 2u) / umax);
        drow[x] = img_make_argb(255u, v, v, v);
      }
    }
  }

  free(row);
  *out_pixels = pix;
  *out_w = sw;
  *out_h = sh;
  return true;
}

bool modernwm_img_load_argb(const char *path, uint32_t **out_pixels,
                            int *out_w, int *out_h) {
  if (!out_pixels || !out_w || !out_h) return false;
  *out_pixels = NULL;
  *out_w = 0;
  *out_h = 0;
  if (!path || !path[0]) return false;

  FILE *fp = fopen(path, "rb");
  if (!fp) return false;
  struct stat st;
  if (fstat(fileno(fp), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 8) {
    fclose(fp);
    return false;
  }
  uint8_t magic[8] = {0};
  size_t nr = fread(magic, 1, sizeof(magic), fp);
  if (nr < 4) {
    fclose(fp);
    return false;
  }

  /* PNG signature: 89 50 4E 47 0D 0A 1A 0A */
  if (nr >= 8 && magic[0] == 0x89u && magic[1] == 'P' && magic[2] == 'N' &&
      magic[3] == 'G' && magic[4] == 0x0Du && magic[5] == 0x0Au &&
      magic[6] == 0x1Au && magic[7] == 0x0Au) {
#ifdef MODERNWM_HAS_CAIRO_PANGO
    if (img_png_precheck(fp) < 0) { /* over-cap IHDR: reject pre-decode */
      fclose(fp);
      return false;
    }
    rewind(fp);
    bool ok = load_png_cairo(fp, out_pixels, out_w, out_h);
    fclose(fp);
    return ok;
#else
    fclose(fp);
    return false;
#endif
  }

  /* JPEG signature: FF D8 FF */
  if (magic[0] == 0xFFu && magic[1] == 0xD8u && magic[2] == 0xFFu) {
#ifdef MODERNWM_HAS_LIBJPEG
    if (img_jpeg_precheck(fp) < 0) { /* over-cap SOF: reject pre-decode */
      fclose(fp);
      return false;
    }
    rewind(fp);
    bool ok = load_jpeg_turbo(fp, out_pixels, out_w, out_h);
    fclose(fp);
    return ok;
#else
    fclose(fp);
    return false;
#endif
  }

  /* BMP signature: "BM" */
  if (magic[0] == 'B' && magic[1] == 'M') {
    rewind(fp);
    bool ok = load_bmp_native(fp, (uint64_t)st.st_size, out_pixels, out_w, out_h);
    fclose(fp);
    return ok;
  }

  /* PNM binary signature: "P6" / "P5" */
  if (magic[0] == 'P' && (magic[1] == '6' || magic[1] == '5')) {
    rewind(fp);
    bool ok = load_pnm_native(fp, (uint64_t)st.st_size, out_pixels, out_w, out_h);
    fclose(fp);
    return ok;
  }

  fclose(fp);
  return false;
}

static uint32_t sample_bilinear_rgba(const uint32_t *src, int sw, int sh,
                                     double u, double v) {
  if (!isfinite(u) || u < 0.0) u = 0.0;
  if (!isfinite(v) || v < 0.0) v = 0.0;
  if (u > (double)(sw - 1)) u = (double)(sw - 1);
  if (v > (double)(sh - 1)) v = (double)(sh - 1);

  int x0 = (int)floor(u);
  int y0 = (int)floor(v);
  int x1 = (x0 + 1 < sw) ? (x0 + 1) : x0;
  int y1 = (y0 + 1 < sh) ? (y0 + 1) : y0;
  double fx = u - (double)x0;
  double fy = v - (double)y0;

  uint32_t c00 = src[(size_t)y0 * (size_t)sw + (size_t)x0];
  uint32_t c10 = src[(size_t)y0 * (size_t)sw + (size_t)x1];
  uint32_t c01 = src[(size_t)y1 * (size_t)sw + (size_t)x0];
  uint32_t c11 = src[(size_t)y1 * (size_t)sw + (size_t)x1];

  double w00 = (1.0 - fx) * (1.0 - fy);
  double w10 = fx * (1.0 - fy);
  double w01 = (1.0 - fx) * fy;
  double w11 = fx * fy;

  double a = w00 * ((c00 >> 24) & 0xFFu) + w10 * ((c10 >> 24) & 0xFFu) +
             w01 * ((c01 >> 24) & 0xFFu) + w11 * ((c11 >> 24) & 0xFFu);
  double r = w00 * ((c00 >> 16) & 0xFFu) + w10 * ((c10 >> 16) & 0xFFu) +
             w01 * ((c01 >> 16) & 0xFFu) + w11 * ((c11 >> 16) & 0xFFu);
  double g = w00 * ((c00 >> 8) & 0xFFu) + w10 * ((c10 >> 8) & 0xFFu) +
             w01 * ((c01 >> 8) & 0xFFu) + w11 * ((c11 >> 8) & 0xFFu);
  double b = w00 * (c00 & 0xFFu) + w10 * (c10 & 0xFFu) +
             w01 * (c01 & 0xFFu) + w11 * (c11 & 0xFFu);

  int ia = (int)llround(a);
  int ir = (int)llround(r);
  int ig = (int)llround(g);
  int ib = (int)llround(b);
  if (ia < 0) ia = 0; else if (ia > 255) ia = 255;
  if (ir < 0) ir = 0; else if (ir > 255) ir = 255;
  if (ig < 0) ig = 0; else if (ig > 255) ig = 255;
  if (ib < 0) ib = 0; else if (ib > 255) ib = 255;
  return img_make_argb((uint8_t)ia, (uint8_t)ir, (uint8_t)ig, (uint8_t)ib);
}

bool modernwm_img_load_scaled_argb(const char *path, int dst_w, int dst_h,
                                   bool preserve_aspect, bool cover_crop,
                                   uint32_t **out_pixels,
                                   int *out_w, int *out_h) {
  if (!out_pixels || !out_w || !out_h) return false;
  *out_pixels = NULL;
  *out_w = 0;
  *out_h = 0;
  if (!path || !path[0] || !img_dims_safe(dst_w, dst_h, NULL)) return false;
  uint32_t *src = NULL;
  int sw = 0, sh = 0;
  if (!modernwm_img_load_argb(path, &src, &sw, &sh)) return false;

  int tw = dst_w;
  int th = dst_h;
  double src_x0 = 0.0, src_y0 = 0.0, src_w = (double)sw, src_h = (double)sh;

  if (cover_crop) {
    double dst_ar = (double)dst_w / (double)dst_h;
    double src_ar = (double)sw / (double)sh;
    if (src_ar > dst_ar) {
      src_w = (double)sh * dst_ar;
      src_x0 = ((double)sw - src_w) * 0.5;
    } else {
      src_h = (double)sw / dst_ar;
      src_y0 = ((double)sh - src_h) * 0.5;
    }
  } else if (preserve_aspect) {
    double sx = (double)dst_w / (double)sw;
    double sy = (double)dst_h / (double)sh;
    double sc = (sx < sy) ? sx : sy;
    tw = (int)llround((double)sw * sc);
    th = (int)llround((double)sh * sc);
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;
    if (tw > dst_w) tw = dst_w;
    if (th > dst_h) th = dst_h;
  }

  size_t nbytes = (size_t)tw * (size_t)th * sizeof(uint32_t);
  uint32_t *dst = malloc(nbytes);
  if (!dst) {
    free(src);
    return false;
  }

  for (int y = 0; y < th; y++) {
    double v = src_y0 + (((double)y + 0.5) * src_h / (double)th) - 0.5;
    uint32_t *drow = dst + (size_t)y * (size_t)tw;
    for (int x = 0; x < tw; x++) {
      double u = src_x0 + (((double)x + 0.5) * src_w / (double)tw) - 0.5;
      drow[x] = sample_bilinear_rgba(src, sw, sh, u, v);
    }
  }

  free(src);
  *out_pixels = dst;
  *out_w = tw;
  *out_h = th;
  return true;
}
