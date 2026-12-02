/* video.c: the window and the picture. The VGA (vga.c) gives the game's screen as 8-bit pixels and a palette; this file turns it
 * into ARGB and draws it with OpenGL (video_gl.c: sharp scaling, CRT scanlines, soft CRT, MiSTer and custom looks) or with SDL's
 * renderer, keeps the settings in hockey94.ini next to the program, and answers the menu commands. Taken from the NHL 95 PC port
 * (port/video.c of its sdl2-port branch) without its VESA emulation: here the screens are 320x200 (class 1, "lo-res") and, rarely,
 * 640x480 (class 0, "hi-res"). */
#include "machine.h"
#include "host.h"
#include "bindings.h"
#include "overbar_client.h"
#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <SDL.h>
#include <overbar/plat.h>
#include <overbar/screen.h>

static SDL_Window *win;
static SDL_Renderer *ren;
static SDL_Texture *tex;
static int tex_w, tex_h;
static int use_gl;
#include <overbar/gl.h>

static uint8_t pix[800 * 600];
static uint32_t argb[800 * 600];
static int mode_w = 320, mode_h = 200;

/* ---- the settings ---- */
static int present_hz = 70, vsync_on = 0, osd_on, vrr_on = 1;      /* by default: draw each new image, vsync off */
static int overbar_busy;
static void overbar_capture_host(void);
static void title_refresh(void);
static int ntsc_on;   /* CRT TV colors: the palette mapped as an NTSC TV showed it, with any scaling */
static int hires_mode, lores_mode, vscale_hi, vscale_lo;
#define NHIRES NHIRES_ITEMS
#define NLORES NLORES_ITEMS
static const char *hires_names[NHIRES] = { "1x", "2x", "3x", "4x", "crt-light", "crt-medium", "crt-strong", "crt-soft", "crt-soft-grille", "mister", "custom" };
static const char *lores_names[NLORES] = { "3x", "5x", "7x", "11x", "crt-light", "crt-medium", "crt-strong", "crt-soft", "crt-soft-grille", "mister", "custom" };
static const char *ptr_names[3] = { "auto", "show", "hide" };
static int ptr_mode;
static const char *vscale_names[4] = { "fit", "integer", "overscan", "auto-crop" };

/* ---- the MiSTer look ----
 * It uses the scaler's own files, as on the MiSTer: a horizontal filter (64 phases of 4 taps), an adaptive vertical (scanline) filter (256 phases of
 * 4 taps, for dark and for bright pixels), a gamma curve (256 values) and a shadow mask (cells of 3 hex digits: colour, intensity on, intensity off,
 * with a pattern for each output resolution). The paths are in the ini, relative to the program's folder (the files come from the MiSTer's
 * filters, gamma and Shadow_Masks folders). A file that is missing is replaced by a plain stand-in. */
#define DEF_HORIZ "mister/Filters/Upscaling - Recommended/GS_Sharpness_060.txt"
#define DEF_VERT "mister/Filters/Scanlines - Adaptive/SLA_Dk_030_Br_070.txt"
#define DEF_GAMMA "mister/Gamma/Pure_Gamma/gamma_113.txt"
#define DEF_MASK "mister/Shadow_Masks/Simple (Monochrome)/JVC 001 (Generic).txt"
static struct { char horiz[260], vert[260], gamma[260], mask[260]; int mask_scale; float bright; } mcfg[2];
static int lores_khz31;                          /* the 320x200 screens: 0 single scan (15 kHz, TV), 1 double scan (31 kHz, VGA) for every CRT look */
static float c_dark = 0.30f, c_gamma = 1.13f, c_mask = 0.12f, c_sharp = 0.60f;   /* the custom look: in the ini */
static int sharp_pre[2] = { 1, 3 };          /* integer scale before the window fit: hi-res 1x, lo-res 3x by default */

static void mister_defaults(int c)
{
  snprintf(mcfg[c].horiz, sizeof mcfg[c].horiz, "%s", DEF_HORIZ); snprintf(mcfg[c].vert, sizeof mcfg[c].vert, "%s", DEF_VERT);
  snprintf(mcfg[c].gamma, sizeof mcfg[c].gamma, "%s", DEF_GAMMA); snprintf(mcfg[c].mask, sizeof mcfg[c].mask, "%s", DEF_MASK);
  mcfg[c].mask_scale = 1; mcfg[c].bright = 1.0f;
}

static FILE *open_rel(const char *path)
{
  char full[1100];
  FILE *f;
  char *base = SDL_GetBasePath();
  if (path[0] == '/' || (path[0] && path[1] == ':')) snprintf(full, sizeof full, "%s", path);
  else snprintf(full, sizeof full, "%s%s", base ? base : "", path);
  SDL_free(base);
  f = fopen(full, "r");
  if (!f) f = fopen(path, "r");
  return f;
}





/* a preset of the MiSTer scaler (an .ini: hfilter, vfilter, sfilter, gamma, mask, maskmode), paths relative to its Filters, Gamma and Shadow_Masks folders */
static void apply_preset(int cls, const char *rel)
{
  char line[512], hf[260] = "", vf[260] = "same", gm[260] = "off", mk[260] = "", mm[32] = "off";
  FILE *f = open_rel(rel);
  if (!f) return;
  while (fgets(line, sizeof line, f)) {
    char *k = line, *v = strchr(line, '='), *e;
    if (!v || line[0] == '#') continue;
    *v++ = 0;
    for (e = v + strlen(v); e > v && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' '); ) *--e = 0;
    if (!strcmp(k, "hfilter")) snprintf(hf, sizeof hf, "%s", v);
    else if (!strcmp(k, "vfilter")) snprintf(vf, sizeof vf, "%s", v);
    else if (!strcmp(k, "gamma")) snprintf(gm, sizeof gm, "%s", v);
    else if (!strcmp(k, "mask")) snprintf(mk, sizeof mk, "%s", v);
    else if (!strcmp(k, "maskmode")) snprintf(mm, sizeof mm, "%s", v);
  }
  fclose(f);
  snprintf(mcfg[cls].horiz, sizeof mcfg[cls].horiz, "mister/Filters/%.240s", hf);
  if (!strcmp(vf, "same")) memcpy(mcfg[cls].vert, mcfg[cls].horiz, sizeof mcfg[cls].vert);
  else snprintf(mcfg[cls].vert, sizeof mcfg[cls].vert, "mister/Filters/%.240s", vf);
  if (!strcmp(gm, "off") || !gm[0]) mcfg[cls].gamma[0] = 0; else snprintf(mcfg[cls].gamma, sizeof mcfg[cls].gamma, "mister/Gamma/%.240s", gm);
  if (!strcmp(mm, "off") || !mk[0]) mcfg[cls].mask[0] = 0; else snprintf(mcfg[cls].mask, sizeof mcfg[cls].mask, "mister/Shadow_Masks/%.240s", mk);
  mcfg[cls].mask_scale = mm[0] >= '1' && mm[0] <= '4' ? mm[0] - '0' : 1;
}

const char *settings_path(void)
{
  static char path[1100];
  if (!path[0]) {
    const char *e = getenv("NHL94_INI");
    char *base = SDL_GetBasePath();
    if (e) snprintf(path, sizeof path, "%s", e);
    else snprintf(path, sizeof path, "%s%s", base ? base : "", "hockey94.ini");
    SDL_free(base);
  }
  return path;
}

static int name_index(const char *v, const char **names, int n, int def)
{
  for (int i = 0; i < n; i++) if (!strcmp(v, names[i])) return i;
  return def;
}

static void settings_load(void)
{
  char line[400];
  FILE *f;
  mister_defaults(0); mister_defaults(1);
  f = fopen(settings_path(), "r");
  if (!f) return;
  while (fgets(line, sizeof line, f)) {
    char *k = line, *v = strchr(line, '='), *e;
    if (!v || line[0] == ';' || line[0] == '[') continue;
    *v++ = 0;
    while (*k == ' ') k++;
    for (e = k + strlen(k); e > k && e[-1] == ' '; ) *--e = 0;
    while (*v == ' ') v++;
    for (e = v + strlen(v); e > v && (e[-1] == ' ' || e[-1] == '\n' || e[-1] == '\r'); ) *--e = 0;
    if (!strcmp(k, "refresh")) { if (!strcmp(v, "70")) present_hz = 70, vrr_on = 0; else if (!strcmp(v, "vrr")) vrr_on = 1; else present_hz = 60, vrr_on = 0; }
    else if (!strcmp(k, "vsync")) vsync_on = strcmp(v, "off") != 0;
    else if (!strcmp(k, "stats")) osd_on = !strcmp(v, "on");
    else if (!strcmp(k, "ntsc_colors")) ntsc_on = atoi(v) != 0;
    else if (!strcmp(k, "hires_scaling")) hires_mode = name_index(v, hires_names, NHIRES, 0);
    else if (!strcmp(k, "lores_scaling")) lores_mode = name_index(v, lores_names, NLORES, 0);
    else if (!strcmp(k, "lores_scan")) lores_khz31 = atoi(v) == 31;
    else if (!strncmp(k, "hires_mister_", 13) || !strncmp(k, "lores_mister_", 13)) {
      int c = k[0] == 'l';
      const char *key = k + 13;
      if (!strcmp(key, "horizontal_filter")) snprintf(mcfg[c].horiz, sizeof mcfg[c].horiz, "%s", v);
      else if (!strcmp(key, "vertical_filter")) snprintf(mcfg[c].vert, sizeof mcfg[c].vert, "%s", v);
      else if (!strcmp(key, "gamma")) snprintf(mcfg[c].gamma, sizeof mcfg[c].gamma, "%s", v);
      else if (!strcmp(key, "shadow_mask")) snprintf(mcfg[c].mask, sizeof mcfg[c].mask, "%s", v);
      else if (!strcmp(key, "mask_scale")) mcfg[c].mask_scale = atoi(v) < 1 ? 1 : atoi(v) > 4 ? 4 : atoi(v);
      else if (!strcmp(key, "brightness")) mcfg[c].bright = (float)atof(v);
    }
    else if (!strcmp(k, "custom_scanline_darkness")) c_dark = (float)atof(v);
    else if (!strcmp(k, "custom_gamma")) c_gamma = (float)atof(v);
    else if (!strcmp(k, "custom_mask_strength")) c_mask = (float)atof(v);
    else if (!strcmp(k, "custom_sharpness")) c_sharp = (float)atof(v);
    else if (!strcmp(k, "system_pointer")) ptr_mode = name_index(v, ptr_names, 3, 0);
    else if (!strcmp(k, "hires_picture_height")) vscale_hi = name_index(v, vscale_names, 4, 0);
    else if (!strcmp(k, "lores_picture_height")) vscale_lo = name_index(v, vscale_names, 4, 0);
  }
  fclose(f);
  if (hires_mode < 4) sharp_pre[0] = hires_mode + 1;
  if (lores_mode < 4) {
    static const int lo_pre[4] = { 3, 5, 7, 11 };
    sharp_pre[1] = lo_pre[lores_mode];
  }
}

static void settings_save(void)
{
  FILE *f;
  if (getenv("NHL94_NOSAVE")) return;
  f = fopen(settings_path(), "w");
  if (!f) return;
  fprintf(f, "; NHL Hockey '94 (SDL2 port) settings. Changed from the window menu (Windows) or edited here.\n[video]\n");
  fprintf(f, "; refresh: 60, 70 or vrr (draw whenever the game's picture changes, for variable refresh rate monitors)\nrefresh=%s\n", vrr_on ? "vrr" : present_hz == 70 ? "70" : "60");
  fprintf(f, "; vsync: on or off\nvsync=%s\n", vsync_on ? "on" : "off");
  fprintf(f, "; stats: on or off (pictures per second, CPU and GPU use, in the top right corner; the ` key)\nstats=%s\n", osd_on ? "on" : "off");
  fprintf(f, "; ntsc_colors: 1 maps the colors the way an NTSC TV showed them (with any scaling)\nntsc_colors=%d\n", ntsc_on);
  fprintf(f, "; lores_scaling (the 320x200 screens: all of the game's own): 3x, 5x, 7x, 11x, crt-light, crt-medium, crt-strong, crt-soft, crt-soft-grille, mister, custom\nlores_scaling=%s\n", lores_names[lores_mode]);
  fprintf(f, "; hires_scaling (640x480 screens, if any): 1x, 2x, 3x, 4x, crt-light, crt-medium, crt-strong, crt-soft, crt-soft-grille, mister, custom\nhires_scaling=%s\n", hires_names[hires_mode]);
  fprintf(f, "; lores_picture_height and hires_picture_height: fit (the window), integer (the biggest whole multiple of the source lines that fits: even scanlines),\n; overscan (the next multiple up, a little cut off) or auto-crop (the next multiple up when 6 (320x200) or 10 (640x480) window rows or fewer are cut off, else integer;\n; overscan and auto-crop never cut off columns: when the next multiple up is wider than the window they use integer)\nlores_picture_height=%s\nhires_picture_height=%s\n", vscale_names[vscale_lo], vscale_names[vscale_hi]);
  fprintf(f, "; the MiSTer look uses the MiSTer scaler's own files: paths relative to this folder, starting with the folder of the MiSTer SD card they come from\n");
  fprintf(f, "; (Filters, Gamma, Shadow_Masks; empty gamma or shadow mask: none), the mask scale (1-4) and the brightness (1.0 is the files' own)\n");
  for (int c = 1; c >= 0; c--) {
    const char *pre = c ? "lores" : "hires";
    fprintf(f, "%s_mister_horizontal_filter=%s\n%s_mister_vertical_filter=%s\n%s_mister_gamma=%s\n%s_mister_shadow_mask=%s\n%s_mister_mask_scale=%d\n%s_mister_brightness=%.2f\n",
            pre, mcfg[c].horiz, pre, mcfg[c].vert, pre, mcfg[c].gamma, pre, mcfg[c].mask, pre, mcfg[c].mask_scale, pre, mcfg[c].bright);
  }
  fprintf(f, "; lores_scan: 15 (single scan, a TV) or 31 (double scan, a VGA monitor: the 320x200 picture is doubled to 320x400) for the CRT looks\nlores_scan=%d\n", lores_khz31 ? 31 : 15);
  fprintf(f, "; the custom look: scanline gap darkness (0-1), gamma, RGB mask strength (0-0.3), horizontal sharpness (0 bilinear, 1 bicubic)\n");
  fprintf(f, "custom_scanline_darkness=%.2f\ncustom_gamma=%.2f\ncustom_mask_strength=%.2f\ncustom_sharpness=%.2f\n", c_dark, c_gamma, c_mask, c_sharp);
  fprintf(f, "; system_pointer: auto (hidden over the picture where the game draws its glove), show or hide\nsystem_pointer=%s\n", ptr_names[ptr_mode]);
  bindings_save(f);
  fclose(f);
}

void settings_save_all(void) { settings_save(); }

double video_present_interval(void) { return 1.0 / present_hz; }
int video_vrr(void) { return vrr_on; }
/* the box (a full-window screen) is drawn once per refresh of the display, vsync on, whatever the refresh and vsync settings say
   (they are kept, not saved over, and come back when it closes) */
static int box_vsync;
double video_box_interval(void) { return 1.0 / ob_window_hz(win); }
void video_box_vsync(int on)
{
  if (on == box_vsync) return;
  box_vsync = on;
  if (use_gl) ob_gl_set_vsync(on || vsync_on);
  else if (ren) SDL_RenderSetVSync(ren, on || vsync_on);
}
int video_pointer_mode(void) { return ptr_mode; }
void *video_window(void) { return win; }

int video_mister_preset_active(int cls, const char *rel)
{
  char save[sizeof mcfg[0]];
  int same;
  memcpy(save, &mcfg[cls], sizeof save);
  apply_preset(cls, rel);
  same = !strcmp(mcfg[cls].horiz, ((typeof(mcfg[0]) *)save)->horiz) && !strcmp(mcfg[cls].vert, ((typeof(mcfg[0]) *)save)->vert) &&
         !strcmp(mcfg[cls].gamma, ((typeof(mcfg[0]) *)save)->gamma) && !strcmp(mcfg[cls].mask, ((typeof(mcfg[0]) *)save)->mask) &&
         mcfg[cls].mask_scale == ((typeof(mcfg[0]) *)save)->mask_scale;
  memcpy(&mcfg[cls], save, sizeof save);
  return same;
}

/* any change to the MiSTer filters turns the MiSTer look on for that kind of screen (with auto crop, as for any look with scanlines) */
static void mister_on(int cls)
{
  if (cls == 0 && hires_mode != 9) { hires_mode = 9; vscale_hi = 3; }
  if (cls == 1 && lores_mode != 9) { lores_mode = 9; vscale_lo = 3; }
}

const char *video_mister_path(int cls, int kind) { return kind == 0 ? mcfg[cls].horiz : kind == 1 ? mcfg[cls].vert : kind == 2 ? mcfg[cls].gamma : mcfg[cls].mask; }

void video_mister_pick(int cls, int kind, const char *rel)
{
  if (kind == 4) apply_preset(cls, rel);
  else snprintf(kind == 0 ? mcfg[cls].horiz : kind == 1 ? mcfg[cls].vert : kind == 2 ? mcfg[cls].gamma : mcfg[cls].mask, 260, "%s", rel);
  mister_on(cls);
  settings_save();
  menu_sync();
  if (!overbar_busy) overbar_capture_host();
}

/* Overlay choices land on the same commands as the menu bar. This game is lo-res, so hi-res is left to the bar. */
static int ob_look_to_mode(const ob_look *l, int hires)
{
  if (l->mode == OB_MODE_MISTER) return 9;
  if (l->mode == OB_MODE_CRT) return l->crt >= OB_CRT_CUSTOM ? 10 : 4 + (int)l->crt;
  {   /* Sharp: hi-res steps 1x-4x are the first four menu steps; lo-res maps to the nearest of 3x, 5x, 7x, 11x */
        int mul = ob_sharp_mul(l->sharp);
        if (hires) return mul > 4 ? 3 : mul - 1;
        return mul <= 3 ? 0 : mul <= 5 ? 1 : mul <= 6 ? 2 : 3;
    }
}

static void ob_mode_to_look(ob_look *l, int mode, int height)
{
  l->height = (ob_picture_height)height;
  if (mode < 4) { l->mode = OB_MODE_SHARP; l->sharp = mode; }
    else if (mode == 9) l->mode = OB_MODE_MISTER;
  else if (mode == 10) { l->mode = OB_MODE_CRT; l->crt = OB_CRT_CUSTOM; }
  else { l->mode = OB_MODE_CRT; l->crt = (ob_crt_look)(mode - 4); }
}

static void overbar_capture_host(void)
{
  ob_host *h = overbar_client_host();
  int k;
  if (!h || overbar_busy) return;
  h->refresh = vrr_on ? OB_REFRESH_VRR : present_hz == 70 ? OB_REFRESH_70 : OB_REFRESH_60;
  h->vsync = vsync_on;
  h->stats = osd_on;
  h->pointer = video_pointer_mode();
  ob_mode_to_look(&h->hires, hires_mode, vscale_hi);
  ob_mode_to_look(&h->lores, lores_mode, vscale_lo);
  h->hires.sharp = ob_sharp_index(sharp_pre[0]);
  h->lores.sharp = ob_sharp_index(sharp_pre[1]);
  h->lores.khz31 = lores_khz31;
  h->hires.ntsc = h->lores.ntsc = ntsc_on;
  h->hires.c_dark = h->lores.c_dark = c_dark;              /* the custom look (in the ini only) */
  h->hires.c_gamma = h->lores.c_gamma = c_gamma;
  h->hires.c_mask = h->lores.c_mask = c_mask;
  h->hires.c_sharp = h->lores.c_sharp = c_sharp;
  h->hires.mask_scale = mcfg[0].mask_scale;
  h->lores.mask_scale = mcfg[1].mask_scale;
  h->hires.bright = (int)(mcfg[0].bright * 100.0f + 0.5f);
  h->lores.bright = (int)(mcfg[1].bright * 100.0f + 0.5f);
  for (k = 0; k < 4; k++) {
    const char *hp = video_mister_path(0, k), *lp = video_mister_path(1, k);
    if (!strncmp(hp, "mister/", 7)) hp += 7;
    if (!strncmp(lp, "mister/", 7)) lp += 7;
    snprintf(h->hires.mister_path[k], sizeof h->hires.mister_path[k], "%s", hp);
    snprintf(h->lores.mister_path[k], sizeof h->lores.mister_path[k], "%s", lp);
  }
}

static void apply_mister_paths(int cls, const ob_look *look)
{
  static char last_preset[2][192];
  int k;
  if (look->mode != OB_MODE_MISTER) return;
  for (k = 0; k < 5; k++) {
    char full[220];
    const char *rel = look->mister_path[k];
    if (!rel[0]) {
      if (k == 4) last_preset[cls][0] = 0;
      else if (video_mister_path(cls, k)[0]) video_mister_pick(cls, k, "");
      continue;
    }
    if (!strncmp(rel, "mister/", 7)) snprintf(full, sizeof full, "%s", rel);
    else snprintf(full, sizeof full, "mister/%s", rel);
    if (k == 4) {
      if (strcmp(last_preset[cls], full)) {
        video_mister_pick(cls, 4, full);
        snprintf(last_preset[cls], sizeof last_preset[cls], "%s", full);
      }
    } else if (strcmp(video_mister_path(cls, k), full))
      video_mister_pick(cls, k, full);
  }
}

static void overbar_apply_host(ob_host *h)
{
  int hi, lo, b;
  if (!h) return;
  overbar_busy = 1;
  if (h->refresh == OB_REFRESH_VRR) video_command(CMD_REFRESH_VRR);
  else if (h->refresh == OB_REFRESH_70) video_command(CMD_REFRESH_70);
  else video_command(CMD_REFRESH_60);
  if (h->vsync != video_command_checked(CMD_VSYNC)) video_command(CMD_VSYNC);
  if (h->stats != video_command_checked(CMD_STATS)) video_command(CMD_STATS);
  if (h->has_hires) {
    ntsc_on = h->lores.ntsc;
    hi = ob_look_to_mode(&h->hires, 1);
    if (hi != hires_mode) video_command(CMD_HIRES + hi);
    video_command(CMD_VSCALE_HI + (h->hires.height % 4));
    if (h->hires.mode == OB_MODE_MISTER) {
      b = (h->hires.bright - 70) / 10;
      if (b < 0) b = 0;
      if (b > 8) b = 8;
      video_command(CMD_MBRIGHT_HI + b);
      video_command(CMD_MSCALE_HI + ((h->hires.mask_scale < 1 ? 1 : h->hires.mask_scale) - 1) % 4);
      apply_mister_paths(0, &h->hires);
    }
  }
  lo = ob_look_to_mode(&h->lores, 0);
  if (lo != lores_mode) video_command(CMD_LORES + lo);
  video_command(CMD_VSCALE_LO + (h->lores.height % 4));
  if (ob_mode_has_khz(h->lores.mode))
    video_command(h->lores.khz31 ? CMD_MKHZ + 1 : CMD_MKHZ);
  if (h->lores.mode == OB_MODE_MISTER) {
    b = (h->lores.bright - 70) / 10;
    if (b < 0) b = 0;
    if (b > 8) b = 8;
    video_command(CMD_MBRIGHT_LO + b);
    video_command(CMD_MSCALE_LO + ((h->lores.mask_scale < 1 ? 1 : h->lores.mask_scale) - 1) % 4);
    apply_mister_paths(1, &h->lores);
  }
  sharp_pre[0] = ob_sharp_mul(h->hires.sharp);
  sharp_pre[1] = ob_sharp_mul(h->lores.sharp);
  if (video_pointer_mode() != (h->pointer % 3))
    video_command(CMD_POINTER + (h->pointer % 3));
  overbar_busy = 0;
}

void video_command(int id)
{
  if (id == CMD_REFRESH_60) { present_hz = 60; vrr_on = 0; }
  else if (id == CMD_REFRESH_70) { present_hz = 70; vrr_on = 0; }
  else if (id == CMD_REFRESH_VRR) { vrr_on = 1; vsync_on = 0; }
  else if (id == CMD_VSYNC) vsync_on = !vsync_on;
  else if (id == CMD_STATS) osd_on = !osd_on;
  else if (id >= CMD_HIRES && id < CMD_HIRES + NHIRES) {
    hires_mode = id - CMD_HIRES; vscale_hi = hires_mode >= 4 ? 3 : 0;
    if (hires_mode < 4) sharp_pre[0] = hires_mode + 1;
  }
  else if (id >= CMD_LORES && id < CMD_LORES + NLORES) {
    static const int lo_pre[4] = { 3, 5, 7, 11 };
    lores_mode = id - CMD_LORES; vscale_lo = lores_mode >= 4 ? 3 : 0;
    if (lores_mode < 4) sharp_pre[1] = lo_pre[lores_mode];
  }
  else if (id >= CMD_POINTER && id < CMD_POINTER + 3) ptr_mode = id - CMD_POINTER;
  else if (id >= CMD_MBRIGHT_HI && id < CMD_MBRIGHT_HI + 9) { mcfg[0].bright = 0.7f + 0.1f * (id - CMD_MBRIGHT_HI); mister_on(0); }
  else if (id >= CMD_MBRIGHT_LO && id < CMD_MBRIGHT_LO + 9) { mcfg[1].bright = 0.7f + 0.1f * (id - CMD_MBRIGHT_LO); mister_on(1); }
  else if (id >= CMD_MSCALE_HI && id < CMD_MSCALE_HI + 4) { mcfg[0].mask_scale = id - CMD_MSCALE_HI + 1; mister_on(0); }
  else if (id >= CMD_MSCALE_LO && id < CMD_MSCALE_LO + 4) { mcfg[1].mask_scale = id - CMD_MSCALE_LO + 1; mister_on(1); }
  else if (id == CMD_MKHZ || id == CMD_MKHZ + 1) lores_khz31 = id - CMD_MKHZ;
  else if (id == CMD_MRESET_HI) { mister_defaults(0); mister_on(0); }
  else if (id == CMD_MRESET_LO) { mister_defaults(1); mister_on(1); }
  else if (id >= CMD_VSCALE_HI && id < CMD_VSCALE_HI + 4) vscale_hi = id - CMD_VSCALE_HI;
  else if (id >= CMD_VSCALE_LO && id < CMD_VSCALE_LO + 4) vscale_lo = id - CMD_VSCALE_LO;
  else return;
  if (use_gl) ob_gl_set_vsync(vsync_on);
  settings_save();
  menu_sync();
  title_refresh();
  if (!overbar_busy) overbar_capture_host();
}

int video_command_checked(int id)
{
  if (id == CMD_REFRESH_60) return !vrr_on && present_hz == 60;
  if (id == CMD_REFRESH_70) return !vrr_on && present_hz == 70;
  if (id == CMD_REFRESH_VRR) return vrr_on;
  if (id == CMD_VSYNC) return vsync_on;
  if (id == CMD_STATS) return osd_on;
  if (id >= CMD_HIRES && id < CMD_HIRES + NHIRES) return id - CMD_HIRES == hires_mode;
  if (id >= CMD_LORES && id < CMD_LORES + NLORES) return id - CMD_LORES == lores_mode;
  if (id >= CMD_POINTER && id < CMD_POINTER + 3) return id - CMD_POINTER == ptr_mode;
  if (id == CMD_MKHZ || id == CMD_MKHZ + 1) return lores_khz31 == id - CMD_MKHZ;
  if (id >= CMD_MBRIGHT_HI && id < CMD_MBRIGHT_HI + 9) return fabsf(mcfg[0].bright - (0.7f + 0.1f * (id - CMD_MBRIGHT_HI))) < 0.01f;
  if (id >= CMD_MBRIGHT_LO && id < CMD_MBRIGHT_LO + 9) return fabsf(mcfg[1].bright - (0.7f + 0.1f * (id - CMD_MBRIGHT_LO))) < 0.01f;
  if (id >= CMD_MSCALE_HI && id < CMD_MSCALE_HI + 4) return id - CMD_MSCALE_HI + 1 == mcfg[0].mask_scale;
  if (id >= CMD_MSCALE_LO && id < CMD_MSCALE_LO + 4) return id - CMD_MSCALE_LO + 1 == mcfg[1].mask_scale;
  if (id >= CMD_VSCALE_HI && id < CMD_VSCALE_HI + 4) return id - CMD_VSCALE_HI == vscale_hi;
  if (id >= CMD_VSCALE_LO && id < CMD_VSCALE_LO + 4) return id - CMD_VSCALE_LO == vscale_lo;
  return 0;
}

static char base_title[96] = "NHL Hockey '94";
static int shown, changed, cpu_pct = -1, gpu_pct = -1;
static double title_at;

/* the game's picture into argb[] (and its size) */
static uint32_t render(void)
{
  uint32_t pal[256], hash = 0;
  vga_render(pix, &mode_w, &mode_h, pal);
  if (ntsc_on) for (int i = 0; i < 256; i++) pal[i] = ob_ntsc_color(pal[i]);   /* CRT TV colors */
  for (int i = 0; i < mode_w * mode_h; i++) argb[i] = pal[pix[i]];
  for (int i = 0; i < mode_w * mode_h; i += 5) hash = hash * 31 + argb[i];
  return hash;
}

/* VRR: the window is drawn when the game's picture has changed, not on a timer. Looked at when the VGA saw a write, at most every 2 ms. */
static uint32_t last_hash;
static int fresh;                              /* argb[] holds a new picture not yet drawn */
int video_changed(void)
{
  static double at;
  double now = host_time();
  uint32_t h;
  if (!vga_dirty || now - at < 0.002) return 0;
  at = now;
  vga_dirty = 0;
  h = render();
  if (h == last_hash) return 0;
  fresh = 1;
  return 1;
}

static void title_refresh(void)
{
  if (win) SDL_SetWindowTitle(win, base_title);
  if (use_gl) {
    char l1[32], l2[32], l3[32];
    snprintf(l1, sizeof l1, "FPS %d  NEW %d", shown, changed);
    if (vrr_on) snprintf(l2, sizeof l2, "VRR VSYNC %s", vsync_on ? "ON" : "OFF");
    else snprintf(l2, sizeof l2, "%dHZ VSYNC %s", present_hz, vsync_on ? "ON" : "OFF");
    if (cpu_pct < 0) snprintf(l3, sizeof l3, "CPU --"); else snprintf(l3, sizeof l3, "CPU %d%%", cpu_pct);
    if (gpu_pct >= 0) snprintf(l3 + strlen(l3), sizeof l3 - strlen(l3), " GPU %d%%", gpu_pct); else snprintf(l3 + strlen(l3), sizeof l3 - strlen(l3), " GPU --");
    ob_gl_osd_set(osd_on ? l1 : NULL, osd_on ? l2 : NULL, osd_on ? l3 : NULL);
  }
}

static void client_size(int *w, int *h)
{
  if (!menu_client_size(w, h) && win) SDL_GetWindowSize(win, w, h);
}

/* where the picture sits in the window: the largest 4:3 rectangle, centred, or a whole number of window rows per line (picture height) */
/* The look Overbar draws this screen with: the game's settings are mirrored into the Overbar host (overbar_capture_host), and Overbar's
 * one rendering path (ob_render_plan_get, ob_gl_render, ob_render_cpu) does all the scaling and the looks. */
static const ob_look *cur_look(int w, ob_class *cls)
{
  ob_host *h = overbar_client_host();
  *cls = w <= 320 ? OB_CLASS_LORES : OB_CLASS_HIRES;
  return *cls == OB_CLASS_LORES ? &h->lores : &h->hires;
}

void video_view(int *vx, int *vy, int *vw, int *vh)
{
  int ww = 960, wh = 720, vs = mode_w <= 320 ? vscale_lo : vscale_hi;
  ob_class cls;
  const ob_look *lk = cur_look(mode_w, &cls);
  ob_render_plan plan;
  if (win) client_size(&ww, &wh);
  ob_render_plan_get(lk, cls, mode_w, mode_h, ww, wh, &plan);
  overbar_client_view(mode_w, mode_h, ww, wh, vs, plan.period == 2, vx, vy, vw, vh);
}

void video_mode_size(int *w, int *h) { *w = mode_w; *h = mode_h; }
void video_client_size(int *w, int *h) { *w = *h = 0; client_size(w, h); }

void video_confine_mouse(int on)
{
  static int was, px, py, pw, ph;
  int vx, vy, vw, vh;
  if (!win) return;
  video_view(&vx, &vy, &vw, &vh);
  if (on == was && (!on || (vx == px && vy == py && vw == pw && vh == ph))) return;
  was = on; px = vx; py = vy; pw = vw; ph = vh;
  if (on) { SDL_Rect r = { vx, vy, vw, vh }; SDL_SetWindowMouseRect(win, &r); }
  else SDL_SetWindowMouseRect(win, NULL);
}

static int fullscreen;
void video_toggle_fullscreen(void)
{
  if (!win) return;
  fullscreen = !fullscreen;
  if (!fullscreen) menu_show(1);
  SDL_SetWindowFullscreen(win, fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
  if (fullscreen) menu_show(0);
}

int video_is_fullscreen(void) { return fullscreen; }

void video_init(int want_gl)
{
  int ww = getenv("NHL94_WINDOW_W") ? atoi(getenv("NHL94_WINDOW_W")) : 960, wh = getenv("NHL94_WINDOW_H") ? atoi(getenv("NHL94_WINDOW_H")) : 720;
  if (!getenv("NHL94_WINDOW_W")) {             /* DPI aware: the first window as big on screen as before, inside the display */
    float k = ob_plat_dpi_scale(0);
    SDL_Rect u;
    ww = (int)(ww * k); wh = (int)(wh * k);
    if (SDL_GetDisplayUsableBounds(0, &u) == 0 && u.w > 0 && u.h > 0) {
      int mh = u.h - (int)(80 * k);              /* room for the title and the bar */
      if (wh > mh) { ww = ww * mh / wh; wh = mh; }
      if (ww > u.w) { wh = wh * u.w / ww; ww = u.w; }
    }
  }
  settings_load();
  ob_present_apply_hints(ob_profile_detect(SDL_GetCurrentVideoDriver(), ob_handheld_env()));
  overbar_client_init(ob_profile_detect(SDL_GetCurrentVideoDriver(), ob_handheld_env()), overbar_apply_host);
  overbar_capture_host();
  bindings_load();
  if (getenv("NHL94_LOOK")) lores_mode = name_index(getenv("NHL94_LOOK"), lores_names, NLORES, lores_mode);   /* a test aid */
  if (getenv("NHL94_PRESET")) { const char *t = getenv("NHL94_PRESET"); apply_preset(t[0] == 'l', t + 2); mister_on(t[0] == 'l'); }
  ob_gl_filter = getenv("NHL94_FILTER");
  ob_render_set_filter(ob_gl_filter);
  SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "nearest");
  if (want_gl && !getenv("NHL94_NOGL") && SDL_strcmp(SDL_GetCurrentVideoDriver(), "dummy")) {
    win = shell_open(base_title, ww, wh, 1);
    if (win && ob_gl_init(win)) {
      use_gl = 1; ob_gl_set_vsync(vsync_on); title_refresh();
      if (getenv("NHL94_MAXIMIZE")) SDL_MaximizeWindow(win);
      return;
    }
    fprintf(stderr, "OpenGL scaling is not available, using SDL's renderer\n");
    if (win) shell_close();
    win = 0;
    SDL_FlushEvent(SDL_QUIT);
    SDL_FlushEvent(SDL_WINDOWEVENT);
  }
  win = shell_open(base_title, ww, wh, 0);
  if (!win) { fprintf(stderr, "SDL window: %s\n", SDL_GetError()); exit(1); }
  ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | (vsync_on ? SDL_RENDERER_PRESENTVSYNC : 0));
  if (!ren) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
  if (!ren) { fprintf(stderr, "SDL renderer: %s\n", SDL_GetError()); exit(1); }
  title_refresh();
}

/* NHL94_DUMP=dir: a PPM of the picture (called twice a second) */
void video_dump(const char *dir)
{
  static int n;
  char path[1100];
  FILE *f;
  if (!fresh) render();
  snprintf(path, sizeof path, "%s/shot%04d.ppm", dir, n++);
  f = fopen(path, "wb");
  if (!f) return;
  fprintf(f, "P6\n%d %d\n255\n", mode_w, mode_h);
  for (int i = 0; i < mode_w * mode_h; i++) { uint8_t px[3] = { argb[i] >> 16, argb[i] >> 8, argb[i] }; fwrite(px, 1, 3, f); }
  fclose(f);
}

/* a full-window screen an add-on put up (overbar/screen.h): drawn at the window's size, the overlay over it, the game held (main.c) */
static int screen_present(void)
{
  static uint32_t *px;
  static long cap;
  static SDL_Texture *stex;
  static int sw, sh;
  int ww = 0, wh = 0;
  client_size(&ww, &wh);
  if (ww < 16 || wh < 16) return 0;
  if ((long)ww * wh > cap) {
    uint32_t *n = (uint32_t *)realloc(px, (size_t)ww * wh * 4);
    if (!n) return 0;
    px = n; cap = (long)ww * wh;
  }
  ob_screen_draw(px, ww, wh, ww);
  if (overbar_client_open() && !ob_plat_overlay_layered()) overbar_client_draw(px, ww, wh, ww);
  if (use_gl) {
    int dw, dh;
    SDL_GL_GetDrawableSize(win, &dw, &dh);
    ob_gl_set_target(dw, dh);
    ob_gl_layer(ob_plat_overlay_layer(ww, wh), ww, wh);    /* the vector overlay over the window */
    ob_gl_render(win, ob_screen_look(), OB_CLASS_HIRES, px, ww, wh, 0, 0, dw, dh);
  } else {
    if (!stex || sw != ww || sh != wh) {
      if (stex) SDL_DestroyTexture(stex);
      stex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, ww, wh);
      sw = ww; sh = wh;
      if (!stex) return 0;
      SDL_SetTextureScaleMode(stex, SDL_ScaleModeLinear);
    }
    SDL_UpdateTexture(stex, 0, px, ww * 4);
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
    SDL_RenderClear(ren);
    SDL_RenderCopy(ren, stex, 0, 0);
    { int lw = 0, lh = 0; client_size(&lw, &lh); ob_plat_overlay_render(ren, lw, lh); }
    ob_plat_test_dump(ren);
    SDL_RenderPresent(ren);
  }
  return 1;
}

/* pictures drawn and new pictures per second (the stats display), also while a full-window screen is up */
static void stats_tick(int is_new)
{
  static int n_shown, n_changed;
  double now = host_time();
  n_shown++; if (is_new) n_changed++;
  if (now - title_at >= 1.0) {
    shown = (int)(n_shown / (now - title_at) + 0.5); changed = (int)(n_changed / (now - title_at) + 0.5);
    n_shown = n_changed = 0; title_at = now;
    if (osd_on) { cpu_pct = plat_cpu_percent(); gpu_pct = plat_gpu_percent(); }
    title_refresh();
  }
}

void video_present(void)
{
  int w, h;
  uint32_t hash;
  if (!ren && !use_gl) return;
  if (ob_screen_up() && screen_present()) { stats_tick(1); return; }
  fresh = 0;
  hash = render();
  w = mode_w; h = mode_h;
  if (!use_gl && (w != tex_w || h != tex_h)) {
    if (tex) SDL_DestroyTexture(tex);
    tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, w, h);
    tex_w = w; tex_h = h;
  }
  stats_tick(hash != last_hash);
  last_hash = hash;
  if (!overbar_client_open()) overbar_client_set_class(w <= 320);
  if (overbar_client_open() && !ob_plat_overlay_layered()) overbar_client_draw(argb, w, h, w);
  if (ob_plat_osk_is_open()) ob_plat_osk_draw(argb, w, h, w);
  {
    int vx, vy, vw, vh;
    video_view(&vx, &vy, &vw, &vh);
    if (use_gl) {                             /* the view in drawable pixels, origin at the bottom left */
      int ww, wh, dw, dh;
      client_size(&ww, &wh);
      SDL_GL_GetDrawableSize(win, &dw, &dh);
      if (ww <= 0 || wh <= 0) return;
      {
        ob_class cls;
        const ob_look *lk = cur_look(w, &cls);
        ob_gl_set_target(dw, dh);
        ob_gl_layer(ob_plat_overlay_layer(ww, wh), ww, wh);    /* the vector overlay over the window */
        ob_gl_render(win, lk, cls, argb, w, h, vx * dw / ww, (wh - vy - vh) * dh / wh, vw * dw / ww, vh * dh / wh);
      }
    } else {
      SDL_Rect dst = { vx, vy, vw, vh };
      int ow, oh, ww, wh;
      SDL_GetRendererOutputSize(ren, &ow, &oh); client_size(&ww, &wh);
      if (ww > 0 && wh > 0) { dst.x = vx * ow / ww; dst.y = vy * oh / wh; dst.w = vw * ow / ww; dst.h = vh * oh / wh; }
      static SDL_Texture *rtex;                 /* the software renderer's picture, at the view's size */
      static int rw, rh;
      ob_class cls;
      const ob_look *lk = cur_look(w, &cls);
      uint32_t *px = NULL;
      int pw = 0, ph = 0;
      SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
      SDL_RenderClear(ren);
      if (dst.w > 0 && dst.h > 0 && ob_render_cpu(lk, cls, argb, w, h, w, dst.w, dst.h, &px, &pw, &ph)) {
        if (!rtex || rw != pw || rh != ph) {
          if (rtex) SDL_DestroyTexture(rtex);
          rtex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, pw, ph);
          rw = pw; rh = ph;
          if (rtex) SDL_SetTextureScaleMode(rtex, SDL_ScaleModeLinear);
        }
      }
      if (rtex && px && rw == pw && rh == ph) { SDL_UpdateTexture(rtex, 0, px, pw * 4); SDL_RenderCopy(ren, rtex, 0, &dst); }
      else { SDL_UpdateTexture(tex, 0, argb, w * 4); SDL_RenderCopy(ren, tex, 0, &dst); }
      { int lw = 0, lh = 0; client_size(&lw, &lh); ob_plat_overlay_render(ren, lw, lh); }
      ob_plat_test_dump(ren);
      SDL_RenderPresent(ren);
    }
  }
}

void video_set_title(const char *title)
{
  snprintf(base_title, sizeof base_title, "%s", title);
  title_refresh();
}
