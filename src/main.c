#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#define __BSD_VISIBLE 1

#include <GLES2/gl2.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <libinput.h>
#ifdef __linux__
#include <linux/input-event-codes.h>
#else
#include <dev/evdev/input-event-codes.h>
#endif
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <xkbcommon/xkbcommon.h>

#include <ft2build.h>
#include FT_FREETYPE_H

#include "wls.h"
#include "wlr-layer-shell-unstable-v1-protocol.h"

#define MAX_VARS 128
#define MAX_BINDS 256
#define MAX_WS 10
#define TITLEBAR_H 22
#define BAR_H 24

enum sw_layout {
L_SPLITH = 0,
L_SPLITV = 1,
L_TABBED = 2,
L_STACKING = 3,
};

enum sw_dir {
DIR_LEFT = 0,
DIR_DOWN,
DIR_UP,
DIR_RIGHT,
};

struct sw_var {
char name[64];
char val[256];
};

struct sw_bind {
char mode[64];
uint32_t mods;
xkb_keysym_t sym;
bool locked;
char cmd[512];
};

struct sw_colors {
float border[4];
float bg[4];
float text[4];
float indicator[4];
};

struct sw_node {
bool is_container;
enum sw_layout layout;
double percent; /* weight among siblings */
struct wls_box geom;

struct sw_node *parent;
struct sw_node **children;
int num_children;
int cap_children;
int active_tab; /* for tabbed/stacking */

/* Leaf view fields */
struct wls_view *view;
bool is_floating;
bool is_fullscreen;
bool is_scratchpad;
struct wls_box float_geom;
struct wls_box saved_geom;
};

struct sw_workspace {
int num;
char name[32];
struct sw_node *root;
struct sw_node *focused;
};

struct sw_wm {
struct wls_server srv;
struct wls_renderer renderer;
struct wls_seat seat;
struct wls_xwayland xwayland;
struct wls_clipboard clipboard;
struct wls_session_lock lock;

struct sw_var vars[MAX_VARS];
int num_vars;
struct sw_bind binds[MAX_BINDS];
int num_binds;

char current_mode[64];
uint32_t floating_mod;
bool floating_inverse;
int border_px;
int gaps_inner;
int gaps_outer;

struct sw_colors col_focused;
struct sw_colors col_inactive;
struct sw_colors col_unfocused;
struct sw_colors col_urgent;

struct sw_workspace ws[MAX_WS];
int cur_ws;
int prev_ws;
struct sw_node *focused;

struct sw_node **floating;
int num_floating;

/* Bar & status_command */
bool bar_enabled;
bool bar_bottom;
char bar_cmd[512];
char bar_status[512];
int bar_fd;
pid_t bar_pid;
struct wl_event_source *bar_ev;

/* IPC socket (SWAYSOCK) */
int ipc_fd;
char ipc_path[108];
struct wl_event_source *ipc_ev;

/* Pointer grab */
int grab_mode; /* 0=none, 1=move, 2=resize */
struct sw_node *grab_node;
int grab_ox, grab_oy, grab_ow, grab_oh;
double grab_cx, grab_cy;
uint32_t mods;

/* Font */
struct wls_texture font_tex;
int glyph_w, glyph_h;
bool font_ready;
};

static struct sw_wm g_sw;

static void exec_sway_cmd(struct sw_wm *wm, const char *cmdline);
static void arrange_all(struct sw_wm *wm);
static void focus_node(struct sw_wm *wm, struct sw_node *n);

static uint32_t now_msec(void) {
struct timespec ts;
clock_gettime(CLOCK_MONOTONIC, &ts);
return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

static void damage_all(struct sw_wm *wm) {
struct wls_output *out;
wl_list_for_each(out, &wm->srv.outputs, link) {
wls_output_damage(out);
}
}

static struct wls_output *primary_output(struct sw_wm *wm) {
if (wl_list_empty(&wm->srv.outputs)) return NULL;
return wl_container_of(wm->srv.outputs.next, (struct wls_output *)NULL, link);
}

static void parse_hex_color(const char *s, float out[4]) {
if (!s) return;
if (*s == '#') s++;
size_t len = strlen(s);
unsigned int v = (unsigned int)strtoul(s, NULL, 16);
if (len == 6) {
out[0] = ((v >> 16) & 0xFF) / 255.0f;
out[1] = ((v >> 8) & 0xFF) / 255.0f;
out[2] = (v & 0xFF) / 255.0f;
out[3] = 1.0f;
} else if (len == 8) {
out[0] = ((v >> 24) & 0xFF) / 255.0f;
out[1] = ((v >> 16) & 0xFF) / 255.0f;
out[2] = ((v >> 8) & 0xFF) / 255.0f;
out[3] = (v & 0xFF) / 255.0f;
}
}

static void set_var(struct sw_wm *wm, const char *name, const char *val) {
for (int i = 0; i < wm->num_vars; i++) {
if (strcmp(wm->vars[i].name, name) == 0) {
snprintf(wm->vars[i].val, sizeof(wm->vars[i].val), "%s", val);
return;
}
}
if (wm->num_vars < MAX_VARS) {
snprintf(wm->vars[wm->num_vars].name, sizeof(wm->vars[0].name), "%s", name);
snprintf(wm->vars[wm->num_vars].val, sizeof(wm->vars[0].val), "%s", val);
wm->num_vars++;
}
}

static void expand_vars(struct sw_wm *wm, const char *in, char *out, size_t out_sz) {
size_t oi = 0;
for (size_t i = 0; in[i] && oi + 1 < out_sz; ) {
if (in[i] == '$') {
int best = -1;
size_t best_len = 0;
for (int v = 0; v < wm->num_vars; v++) {
size_t len = strlen(wm->vars[v].name);
if (strncmp(in + i, wm->vars[v].name, len) == 0 && len > best_len) {
best = v;
best_len = len;
}
}
if (best >= 0) {
size_t vlen = strlen(wm->vars[best].val);
if (oi + vlen >= out_sz) vlen = out_sz - 1 - oi;
memcpy(out + oi, wm->vars[best].val, vlen);
oi += vlen;
i += best_len;
continue;
}
}
out[oi++] = in[i++];
}
out[oi] = '\0';
}

static uint32_t parse_mod_token(const char *tok) {
if (strcmp(tok, "Shift") == 0) return WLS_MOD_SHIFT;
if (strcmp(tok, "Control") == 0 || strcmp(tok, "Ctrl") == 0) return WLS_MOD_CTRL;
if (strcmp(tok, "Mod1") == 0 || strcmp(tok, "Alt") == 0) return WLS_MOD_ALT;
if (strcmp(tok, "Mod4") == 0 || strcmp(tok, "Super") == 0 || strcmp(tok, "Logo") == 0) return WLS_MOD_LOGO;
return 0;
}

static bool parse_key_combo(const char *combo, uint32_t *out_mods, xkb_keysym_t *out_sym) {
char buf[128];
snprintf(buf, sizeof(buf), "%s", combo);
uint32_t mods = 0;
xkb_keysym_t sym = XKB_KEY_NoSymbol;

char *save = NULL;
for (char *tok = strtok_r(buf, "+", &save); tok; tok = strtok_r(NULL, "+", &save)) {
uint32_t m = parse_mod_token(tok);
if (m) {
mods |= m;
} else {
sym = xkb_keysym_from_name(tok, XKB_KEYSYM_NO_FLAGS);
if (sym == XKB_KEY_NoSymbol) {
sym = xkb_keysym_from_name(tok, XKB_KEYSYM_CASE_INSENSITIVE);
}
}
}
if (sym == XKB_KEY_NoSymbol) return false;
*out_mods = mods;
*out_sym = sym;
return true;
}

static char *trim_ws(char *s) {
while (*s && isspace((unsigned char)*s)) s++;
char *end = s + strlen(s);
while (end > s && isspace((unsigned char)end[-1])) *--end = '\0';
return s;
}

static void parse_config_file(struct sw_wm *wm, const char *path, const char *mode_ctx);

static void parse_config_line(struct sw_wm *wm, char *raw, char *mode_ctx, size_t mode_sz, bool *in_bar, bool *in_bar_colors) {
char *line = trim_ws(raw);
if (!line[0] || line[0] == '#') return;

if (*in_bar) {
if (strcmp(line, "}") == 0) {
if (*in_bar_colors) *in_bar_colors = false;
else *in_bar = false;
return;
}
if (strncmp(line, "colors", 6) == 0 && strchr(line, '{')) {
*in_bar_colors = true;
return;
}
if (!*in_bar_colors) {
if (strncmp(line, "position ", 9) == 0) {
wm->bar_bottom = (strcmp(trim_ws(line + 9), "bottom") == 0);
} else if (strncmp(line, "status_command ", 15) == 0) {
expand_vars(wm, trim_ws(line + 15), wm->bar_cmd, sizeof(wm->bar_cmd));
}
}
return;
}

if (mode_ctx[0] && strcmp(line, "}") == 0) {
mode_ctx[0] = '\0';
return;
}

if (strncmp(line, "set ", 4) == 0) {
char *p = trim_ws(line + 4);
char *sp = p;
while (*sp && !isspace((unsigned char)*sp)) sp++;
if (*sp) {
*sp++ = '\0';
char exp[256];
expand_vars(wm, trim_ws(sp), exp, sizeof(exp));
set_var(wm, p, exp);
}
return;
}

char exp[1024];
expand_vars(wm, line, exp, sizeof(exp));
line = trim_ws(exp);

if (strncmp(line, "bar", 3) == 0 && strchr(line, '{')) {
*in_bar = true;
wm->bar_enabled = true;
return;
}

if (strncmp(line, "mode ", 5) == 0 && strchr(line, '{')) {
char *q1 = strchr(line, '"');
char *q2 = q1 ? strchr(q1 + 1, '"') : NULL;
if (q1 && q2) {
*q2 = '\0';
snprintf(mode_ctx, mode_sz, "%s", q1 + 1);
}
return;
}

if (strncmp(line, "bindsym ", 8) == 0) {
char *p = trim_ws(line + 8);
bool locked = false;
while (strncmp(p, "--", 2) == 0) {
if (strncmp(p, "--locked", 8) == 0) locked = true;
while (*p && !isspace((unsigned char)*p)) p++;
p = trim_ws(p);
}
char *sp = p;
while (*sp && !isspace((unsigned char)*sp)) sp++;
if (*sp) {
*sp++ = '\0';
uint32_t mods = 0;
xkb_keysym_t sym = XKB_KEY_NoSymbol;
if (parse_key_combo(p, &mods, &sym) && wm->num_binds < MAX_BINDS) {
struct sw_bind *b = &wm->binds[wm->num_binds++];
snprintf(b->mode, sizeof(b->mode), "%s", mode_ctx[0] ? mode_ctx : "default");
b->mods = mods;
b->sym = sym;
b->locked = locked;
snprintf(b->cmd, sizeof(b->cmd), "%s", trim_ws(sp));
}
}
return;
}

if (strncmp(line, "floating_modifier ", 18) == 0) {
char *p = trim_ws(line + 18);
char *sp = p;
while (*sp && !isspace((unsigned char)*sp)) sp++;
if (*sp) {
*sp++ = '\0';
wm->floating_inverse = (strcmp(trim_ws(sp), "inverse") == 0);
}
uint32_t m = parse_mod_token(p);
if (m) wm->floating_mod = m;
return;
}

if (strncmp(line, "default_border ", 15) == 0) {
char *p = trim_ws(line + 15);
if (strcmp(p, "none") == 0) wm->border_px = 0;
else if (strncmp(p, "pixel ", 6) == 0) wm->border_px = atoi(p + 6);
else if (strncmp(p, "normal", 6) == 0) wm->border_px = 2;
return;
}

if (strncmp(line, "gaps ", 5) == 0) {
char *p = trim_ws(line + 5);
if (strncmp(p, "inner ", 6) == 0) wm->gaps_inner = atoi(p + 6);
else if (strncmp(p, "outer ", 6) == 0) wm->gaps_outer = atoi(p + 6);
return;
}

if (strncmp(line, "client.", 7) == 0) {
char cls[32], c1[16], c2[16], c3[16], c4[16];
if (sscanf(line + 7, "%31s %15s %15s %15s %15s", cls, c1, c2, c3, c4) >= 4) {
struct sw_colors *dst = NULL;
if (strcmp(cls, "focused") == 0) dst = &wm->col_focused;
else if (strcmp(cls, "focused_inactive") == 0) dst = &wm->col_inactive;
else if (strcmp(cls, "unfocused") == 0) dst = &wm->col_unfocused;
else if (strcmp(cls, "urgent") == 0) dst = &wm->col_urgent;
if (dst) {
parse_hex_color(c1, dst->border);
parse_hex_color(c2, dst->bg);
parse_hex_color(c3, dst->text);
parse_hex_color(c4, dst->indicator);
}
}
return;
}

if (strncmp(line, "exec_always ", 12) == 0) {
char cmd[600];
snprintf(cmd, sizeof(cmd), "exec %s", trim_ws(line + 12));
exec_sway_cmd(wm, cmd);
return;
}

if (strncmp(line, "exec ", 5) == 0) {
exec_sway_cmd(wm, line);
return;
}

if (strncmp(line, "include ", 8) == 0) {
glob_t g;
if (glob(trim_ws(line + 8), GLOB_TILDE, NULL, &g) == 0) {
for (size_t i = 0; i < g.gl_pathc; i++) {
parse_config_file(wm, g.gl_pathv[i], mode_ctx);
}
globfree(&g);
}
}
}

static void parse_config_file(struct sw_wm *wm, const char *path, const char *initial_mode) {
FILE *f = fopen(path, "r");
if (!f) return;
char mode_ctx[64] = {0};
if (initial_mode) snprintf(mode_ctx, sizeof(mode_ctx), "%s", initial_mode);
bool in_bar = false, in_bar_colors = false;

char buf[1024];
char accum[2048] = {0};
while (fgets(buf, sizeof(buf), f)) {
size_t len = strlen(buf);
while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) buf[--len] = '\0';
if (len > 0 && buf[len - 1] == '\\') {
buf[len - 1] = ' ';
strncat(accum, buf, sizeof(accum) - strlen(accum) - 1);
continue;
}
strncat(accum, buf, sizeof(accum) - strlen(accum) - 1);
parse_config_line(wm, accum, mode_ctx, sizeof(mode_ctx), &in_bar, &in_bar_colors);
accum[0] = '\0';
}
fclose(f);
}

static struct sw_node *new_container(enum sw_layout layout) {
struct sw_node *c = calloc(1, sizeof(*c));
if (!c) return NULL;
c->is_container = true;
c->layout = layout;
c->percent = 1.0;
return c;
}

static void container_add_child(struct sw_node *parent, struct sw_node *child, int idx) {
if (!parent || !child) return;
if (parent->num_children + 1 > parent->cap_children) {
int ncap = parent->cap_children ? parent->cap_children * 2 : 8;
struct sw_node **nc = realloc(parent->children, (size_t)ncap * sizeof(*nc));
if (!nc) return;
parent->children = nc;
parent->cap_children = ncap;
}
if (idx < 0 || idx > parent->num_children) idx = parent->num_children;
for (int i = parent->num_children; i > idx; i--) {
parent->children[i] = parent->children[i - 1];
}
parent->children[idx] = child;
parent->num_children++;
child->parent = parent;
child->percent = 1.0;
parent->active_tab = idx;
}

static void container_remove_child(struct sw_node *parent, struct sw_node *child) {
if (!parent || !child) return;
int idx = -1;
for (int i = 0; i < parent->num_children; i++) {
if (parent->children[i] == child) { idx = i; break; }
}
if (idx < 0) return;
for (int i = idx; i + 1 < parent->num_children; i++) {
parent->children[i] = parent->children[i + 1];
}
parent->num_children--;
if (parent->active_tab >= parent->num_children && parent->num_children > 0) {
parent->active_tab = parent->num_children - 1;
}
child->parent = NULL;
}

static int child_index(struct sw_node *parent, struct sw_node *child) {
if (!parent || !child) return -1;
for (int i = 0; i < parent->num_children; i++) {
if (parent->children[i] == child) return i;
}
return -1;
}

static struct sw_node *first_leaf(struct sw_node *n) {
if (!n) return NULL;
if (!n->is_container) return n;
if (n->num_children == 0) return NULL;
int idx = (n->layout == L_TABBED || n->layout == L_STACKING) ? n->active_tab : 0;
if (idx < 0 || idx >= n->num_children) idx = 0;
return first_leaf(n->children[idx]);
}

static void prune_empty_containers(struct sw_workspace *ws, struct sw_node *n) {
while (n && n != ws->root && n->is_container && n->num_children == 0) {
struct sw_node *p = n->parent;
container_remove_child(p, n);
free(n->children);
free(n);
n = p;
}
if (ws->root && ws->root->num_children == 1 && ws->root->children[0]->is_container) {
struct sw_node *only = ws->root->children[0];
free(ws->root->children);
free(ws->root);
ws->root = only;
only->parent = NULL;
}
}

static void add_floating(struct sw_wm *wm, struct sw_node *n) {
for (int i = 0; i < wm->num_floating; i++) {
if (wm->floating[i] == n) return;
}
struct sw_node **nf = realloc(wm->floating, (size_t)(wm->num_floating + 1) * sizeof(*nf));
if (!nf) return;
wm->floating = nf;
wm->floating[wm->num_floating++] = n;
}

static void remove_floating(struct sw_wm *wm, struct sw_node *n) {
for (int i = 0; i < wm->num_floating; i++) {
if (wm->floating[i] == n) {
for (int j = i; j + 1 < wm->num_floating; j++) wm->floating[j] = wm->floating[j + 1];
wm->num_floating--;
return;
}
}
}

static void insert_into_workspace(struct sw_wm *wm, struct sw_workspace *ws, struct sw_node *leaf) {
if (!ws->root) ws->root = new_container(L_SPLITH);
struct sw_node *target = ws->focused;
if (target && !target->is_floating && !target->is_scratchpad && target->parent) {
int idx = child_index(target->parent, target);
container_add_child(target->parent, leaf, idx + 1);
} else {
container_add_child(ws->root, leaf, ws->root->num_children);
}
}

static void split_focused(struct sw_wm *wm, enum sw_layout dir) {
struct sw_workspace *ws = &wm->ws[wm->cur_ws];
struct sw_node *f = wm->focused;
if (!f || f->is_floating || f->is_scratchpad || !f->parent) {
if (ws->root) ws->root->layout = dir;
return;
}
if (f->parent->num_children == 1) {
f->parent->layout = dir;
return;
}
int idx = child_index(f->parent, f);
struct sw_node *p = f->parent;
struct sw_node *box = new_container(dir);
if (!box) return;
container_remove_child(p, f);
container_add_child(p, box, idx);
container_add_child(box, f, 0);
arrange_all(wm);
}

static void set_container_layout(struct sw_wm *wm, enum sw_layout layout, bool toggle_split) {
struct sw_workspace *ws = &wm->ws[wm->cur_ws];
struct sw_node *target = (wm->focused && wm->focused->parent) ? wm->focused->parent : ws->root;
if (!target) return;
if (toggle_split) {
target->layout = (target->layout == L_SPLITH) ? L_SPLITV : L_SPLITH;
} else {
target->layout = layout;
}
arrange_all(wm);
}

static void arrange_node(struct sw_wm *wm, struct sw_node *n, struct wls_box box) {
if (!n) return;
n->geom = box;
if (!n->is_container) {
int b = n->is_fullscreen ? 0 : wm->border_px;
int cw = box.width - b * 2;
int ch = box.height - b * 2;
if (cw < 1) cw = 1;
if (ch < 1) ch = 1;
if (n->view) {
n->view->x = box.x + b;
n->view->y = box.y + b;
wls_view_configure(n->view, cw, ch, n == wm->focused);
}
return;
}
if (n->num_children == 0) return;

if (n->layout == L_TABBED || n->layout == L_STACKING) {
int hdr = (n->layout == L_TABBED) ? TITLEBAR_H : (TITLEBAR_H * n->num_children);
if (hdr > box.height / 2) hdr = TITLEBAR_H;
struct wls_box body = { box.x, box.y + hdr, box.width, box.height - hdr };
if (body.height < 1) body.height = 1;
for (int i = 0; i < n->num_children; i++) {
if (i == n->active_tab) arrange_node(wm, n->children[i], body);
else n->children[i]->geom = body;
}
return;
}

double total_w = 0.0;
for (int i = 0; i < n->num_children; i++) {
if (n->children[i]->percent <= 0.05) n->children[i]->percent = 1.0;
total_w += n->children[i]->percent;
}

int gap = wm->gaps_inner;
if (n->layout == L_SPLITH) {
int avail = box.width - gap * (n->num_children - 1);
if (avail < n->num_children) avail = n->num_children;
int x = box.x;
for (int i = 0; i < n->num_children; i++) {
int w = (i == n->num_children - 1)
? (box.x + box.width - x)
: (int)llround((double)avail * (n->children[i]->percent / total_w));
if (w < 1) w = 1;
arrange_node(wm, n->children[i], (struct wls_box){ x, box.y, w, box.height });
x += w + gap;
}
} else {
int avail = box.height - gap * (n->num_children - 1);
if (avail < n->num_children) avail = n->num_children;
int y = box.y;
for (int i = 0; i < n->num_children; i++) {
int h = (i == n->num_children - 1)
? (box.y + box.height - y)
: (int)llround((double)avail * (n->children[i]->percent / total_w));
if (h < 1) h = 1;
arrange_node(wm, n->children[i], (struct wls_box){ box.x, y, box.width, h });
y += h + gap;
}
}
}

static void arrange_all(struct sw_wm *wm) {
struct wls_output *out = primary_output(wm);
if (!out) return;

struct wls_box area = { out->x, out->y, out->width, out->height };
if (wm->bar_enabled) {
if (wm->bar_bottom) area.height -= BAR_H;
else { area.y += BAR_H; area.height -= BAR_H; }
}

/* Apply layer-shell exclusive zones */
struct wls_view *v;
wl_list_for_each(v, &wm->srv.views, link) {
if (!v->mapped || v->type != WLS_VIEW_LAYER) continue;
uint32_t a = v->anchor;
int32_t lw = v->width > 0 ? v->width : area.width;
int32_t lh = v->height > 0 ? v->height : area.height;
if ((a & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT) && (a & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT)) lw = area.width;
if ((a & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) && (a & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM)) lh = area.height;
v->x = area.x + ((a & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT) && !(a & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT) ? area.width - lw : 0);
v->y = area.y + ((a & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM) && !(a & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) ? area.height - lh : 0);
wls_view_configure(v, lw, lh, true);
if (v->exclusive_zone > 0) {
if ((a & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) && !(a & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM)) {
area.y += v->exclusive_zone; area.height -= v->exclusive_zone;
} else if ((a & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM) && !(a & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP)) {
area.height -= v->exclusive_zone;
}
}
}

struct sw_workspace *ws = &wm->ws[wm->cur_ws];
int go = wm->gaps_outer;
struct wls_box tiled_box = { area.x + go, area.y + go, area.width - go * 2, area.height - go * 2 };
if (tiled_box.width < 1) tiled_box.width = 1;
if (tiled_box.height < 1) tiled_box.height = 1;

if (ws->root) {
arrange_node(wm, ws->root, tiled_box);
}

/* Floating windows */
for (int i = 0; i < wm->num_floating; i++) {
struct sw_node *fn = wm->floating[i];
if (fn->is_scratchpad) continue;
struct wls_box fb = fn->is_fullscreen ? (struct wls_box){ out->x, out->y, out->width, out->height } : fn->float_geom;
fn->geom = fb;
int b = fn->is_fullscreen ? 0 : wm->border_px;
fn->view->x = fb.x + b;
fn->view->y = fb.y + b;
wls_view_configure(fn->view, fb.width - b * 2, fb.height - b * 2, fn == wm->focused);
}

/* Fullscreen tiled window overrides */
if (wm->focused && !wm->focused->is_floating && wm->focused->is_fullscreen) {
arrange_node(wm, wm->focused, (struct wls_box){ out->x, out->y, out->width, out->height });
}

damage_all(wm);
}

static void focus_node(struct sw_wm *wm, struct sw_node *n) {
if (wm->focused && wm->focused != n && wm->focused->view) {
wls_view_configure(wm->focused->view, wm->focused->view->width, wm->focused->view->height, false);
}
wm->focused = n;
if (n) {
wm->ws[wm->cur_ws].focused = n;
for (struct sw_node *p = n->parent, *c = n; p; c = p, p = p->parent) {
int idx = child_index(p, c);
if (idx >= 0) p->active_tab = idx;
}
if (n->view && n->view->surface) {
wls_seat_set_keyboard_focus(&wm->seat, n->view->surface);
wls_view_configure(n->view, n->view->width, n->view->height, true);
}
} else {
wls_seat_set_keyboard_focus(&wm->seat, NULL);
}
arrange_all(wm);
}

static void focus_direction(struct sw_wm *wm, enum sw_dir dir) {
struct sw_node *cur = wm->focused;
if (!cur) return;

if (cur->is_floating) {
int step = (dir == DIR_LEFT || dir == DIR_UP) ? -20 : 20;
if (dir == DIR_LEFT || dir == DIR_RIGHT) cur->float_geom.x += step;
else cur->float_geom.y += step;
arrange_all(wm);
return;
}

enum sw_layout want = (dir == DIR_LEFT || dir == DIR_RIGHT) ? L_SPLITH : L_SPLITV;
int delta = (dir == DIR_LEFT || dir == DIR_UP) ? -1 : 1;

struct sw_node *c = cur;
struct sw_node *p = c->parent;
while (p) {
bool match = (p->layout == want) ||
             (want == L_SPLITH && (p->layout == L_TABBED || p->layout == L_STACKING));
if (match) {
int idx = child_index(p, c);
int next = idx + delta;
if (next >= 0 && next < p->num_children) {
struct sw_node *leaf = first_leaf(p->children[next]);
if (leaf) { focus_node(wm, leaf); return; }
}
}
c = p;
p = p->parent;
}
}

static void move_direction(struct sw_wm *wm, enum sw_dir dir) {
struct sw_node *cur = wm->focused;
if (!cur) return;
if (cur->is_floating) {
int step = (dir == DIR_LEFT || dir == DIR_UP) ? -30 : 30;
if (dir == DIR_LEFT || dir == DIR_RIGHT) cur->float_geom.x += step;
else cur->float_geom.y += step;
arrange_all(wm);
return;
}
enum sw_layout want = (dir == DIR_LEFT || dir == DIR_RIGHT) ? L_SPLITH : L_SPLITV;
int delta = (dir == DIR_LEFT || dir == DIR_UP) ? -1 : 1;
struct sw_node *p = cur->parent;
if (!p) return;
if (p->layout != want && p->num_children == 1) {
p->layout = want;
arrange_all(wm);
return;
}
if (p->layout == want) {
int idx = child_index(p, cur);
int next = idx + delta;
if (next >= 0 && next < p->num_children) {
struct sw_node *tmp = p->children[idx];
p->children[idx] = p->children[next];
p->children[next] = tmp;
p->active_tab = next;
arrange_all(wm);
}
}
}

static void switch_workspace(struct sw_wm *wm, int idx) {
if (idx < 0 || idx >= MAX_WS || idx == wm->cur_ws) return;
wm->prev_ws = wm->cur_ws;
wm->cur_ws = idx;
struct sw_workspace *ws = &wm->ws[wm->cur_ws];
struct sw_node *target = ws->focused ? ws->focused : first_leaf(ws->root);
focus_node(wm, target);
}

static void move_to_workspace(struct sw_wm *wm, int idx) {
if (idx < 0 || idx >= MAX_WS || idx == wm->cur_ws) return;
struct sw_node *cur = wm->focused;
if (!cur || cur->is_floating) return;
struct sw_workspace *old_ws = &wm->ws[wm->cur_ws];
struct sw_workspace *new_ws = &wm->ws[idx];
if (cur->parent) {
struct sw_node *p = cur->parent;
container_remove_child(p, cur);
prune_empty_containers(old_ws, p);
}
insert_into_workspace(wm, new_ws, cur);
new_ws->focused = cur;
old_ws->focused = first_leaf(old_ws->root);
focus_node(wm, old_ws->focused);
}

static void spawn_shell(const char *cmd) {
if (!cmd || !cmd[0]) return;
if (fork() == 0) {
setsid();
execl("/bin/sh", "/bin/sh", "-c", cmd, NULL);
_exit(127);
}
}

static void toggle_floating_node(struct sw_wm *wm, struct sw_node *n) {
if (!n || n->is_container) return;
struct wls_output *out = primary_output(wm);
struct sw_workspace *ws = &wm->ws[wm->cur_ws];
if (!n->is_floating) {
if (n->parent) {
struct sw_node *p = n->parent;
container_remove_child(p, n);
prune_empty_containers(ws, p);
}
n->is_floating = true;
if (n->float_geom.width <= 0 && out) {
n->float_geom.width = out->width / 2;
n->float_geom.height = out->height / 2;
n->float_geom.x = out->x + (out->width - n->float_geom.width) / 2;
n->float_geom.y = out->y + (out->height - n->float_geom.height) / 2;
}
add_floating(wm, n);
} else {
remove_floating(wm, n);
n->is_floating = false;
n->is_scratchpad = false;
insert_into_workspace(wm, ws, n);
}
focus_node(wm, n);
}

static void resize_focused(struct sw_wm *wm, bool shrink, bool width_axis, int px) {
struct sw_node *cur = wm->focused;
if (!cur) return;
int delta = shrink ? -px : px;
if (cur->is_floating) {
if (width_axis) cur->float_geom.width += delta;
else cur->float_geom.height += delta;
if (cur->float_geom.width < 80) cur->float_geom.width = 80;
if (cur->float_geom.height < 60) cur->float_geom.height = 60;
arrange_all(wm);
return;
}
enum sw_layout want = width_axis ? L_SPLITH : L_SPLITV;
struct sw_node *c = cur, *p = cur->parent;
while (p && (p->layout != want || p->num_children < 2)) {
c = p; p = p->parent;
}
if (!p) return;
double step = (double)delta / 400.0;
c->percent += step;
if (c->percent < 0.15) c->percent = 0.15;
arrange_all(wm);
}

static void exec_single_cmd(struct sw_wm *wm, char *cmd) {
cmd = trim_ws(cmd);
if (!cmd[0]) return;

if (strncmp(cmd, "exec ", 5) == 0) {
char *p = trim_ws(cmd + 5);
if (strncmp(p, "--no-startup-id ", 16) == 0) p = trim_ws(p + 16);
spawn_shell(p);
} else if (strcmp(cmd, "kill") == 0) {
if (wm->focused && wm->focused->view) wls_view_close(wm->focused->view);
} else if (strcmp(cmd, "exit") == 0) {
wls_server_terminate(&wm->srv);
} else if (strcmp(cmd, "reload") == 0) {
wm->num_vars = 0; wm->num_binds = 0;
const char *home = getenv("HOME");
char cfg[512];
if (home) {
snprintf(cfg, sizeof(cfg), "%s/.config/sway/config", home);
parse_config_file(wm, cfg, NULL);
}
if (wm->num_binds == 0) parse_config_file(wm, "/etc/sway/config", NULL);
arrange_all(wm);
} else if (strcmp(cmd, "splith") == 0 || strcmp(cmd, "split h") == 0) {
split_focused(wm, L_SPLITH);
} else if (strcmp(cmd, "splitv") == 0 || strcmp(cmd, "split v") == 0) {
split_focused(wm, L_SPLITV);
} else if (strcmp(cmd, "layout stacking") == 0) {
set_container_layout(wm, L_STACKING, false);
} else if (strcmp(cmd, "layout tabbed") == 0) {
set_container_layout(wm, L_TABBED, false);
} else if (strcmp(cmd, "layout toggle split") == 0) {
set_container_layout(wm, L_SPLITH, true);
} else if (strcmp(cmd, "fullscreen") == 0 || strcmp(cmd, "fullscreen toggle") == 0) {
if (wm->focused) { wm->focused->is_fullscreen = !wm->focused->is_fullscreen; arrange_all(wm); }
} else if (strcmp(cmd, "floating toggle") == 0) {
toggle_floating_node(wm, wm->focused);
} else if (strcmp(cmd, "focus mode_toggle") == 0) {
if (wm->focused && wm->focused->is_floating) {
struct sw_node *t = first_leaf(wm->ws[wm->cur_ws].root);
if (t) focus_node(wm, t);
} else if (wm->num_floating > 0) {
for (int i = 0; i < wm->num_floating; i++) {
if (!wm->floating[i]->is_scratchpad) { focus_node(wm, wm->floating[i]); break; }
}
}
} else if (strcmp(cmd, "focus parent") == 0) {
if (wm->focused && wm->focused->parent && wm->focused->parent->parent) {
wm->focused = wm->focused->parent;
damage_all(wm);
}
} else if (strcmp(cmd, "focus left") == 0) { focus_direction(wm, DIR_LEFT); }
else if (strcmp(cmd, "focus down") == 0) { focus_direction(wm, DIR_DOWN); }
else if (strcmp(cmd, "focus up") == 0) { focus_direction(wm, DIR_UP); }
else if (strcmp(cmd, "focus right") == 0) { focus_direction(wm, DIR_RIGHT); }
else if (strcmp(cmd, "move left") == 0) { move_direction(wm, DIR_LEFT); }
else if (strcmp(cmd, "move down") == 0) { move_direction(wm, DIR_DOWN); }
else if (strcmp(cmd, "move up") == 0) { move_direction(wm, DIR_UP); }
else if (strcmp(cmd, "move right") == 0) { move_direction(wm, DIR_RIGHT); }
else if (strcmp(cmd, "move scratchpad") == 0) {
if (wm->focused) {
if (!wm->focused->is_floating) toggle_floating_node(wm, wm->focused);
wm->focused->is_scratchpad = true;
focus_node(wm, first_leaf(wm->ws[wm->cur_ws].root));
}
} else if (strcmp(cmd, "scratchpad show") == 0) {
for (int i = 0; i < wm->num_floating; i++) {
if (wm->floating[i]->is_scratchpad) {
wm->floating[i]->is_scratchpad = false;
focus_node(wm, wm->floating[i]);
break;
}
}
} else if (strncmp(cmd, "workspace ", 10) == 0) {
char *p = trim_ws(cmd + 10);
if (strncmp(p, "number ", 7) == 0) p = trim_ws(p + 7);
if (strcmp(p, "prev") == 0) switch_workspace(wm, (wm->cur_ws + MAX_WS - 1) % MAX_WS);
else if (strcmp(p, "next") == 0) switch_workspace(wm, (wm->cur_ws + 1) % MAX_WS);
else { int n = atoi(p); if (n >= 1 && n <= MAX_WS) switch_workspace(wm, n - 1); }
} else if (strncmp(cmd, "move container to workspace ", 28) == 0) {
char *p = trim_ws(cmd + 28);
if (strncmp(p, "number ", 7) == 0) p = trim_ws(p + 7);
int n = atoi(p);
if (n >= 1 && n <= MAX_WS) move_to_workspace(wm, n - 1);
} else if (strncmp(cmd, "mode ", 5) == 0) {
char *p = trim_ws(cmd + 5);
if (*p == '"') {
p++;
char *q = strchr(p, '"');
if (q) *q = '\0';
}
snprintf(wm->current_mode, sizeof(wm->current_mode), "%s", p);
damage_all(wm);
} else if (strncmp(cmd, "resize ", 7) == 0) {
char dir[16], axis[16];
int px = 10;
if (sscanf(cmd + 7, "%15s %15s %d", dir, axis, &px) >= 2) {
exec_single_cmd(wm, "");
resize_focused(wm, strcmp(dir, "shrink") == 0, strcmp(axis, "width") == 0, px);
}
}
}

static void exec_sway_cmd(struct sw_wm *wm, const char *cmdline) {
char buf[1024];
snprintf(buf, sizeof(buf), "%s", cmdline);
char *save = NULL;
for (char *tok = strtok_r(buf, ";", &save); tok; tok = strtok_r(NULL, ";", &save)) {
exec_single_cmd(wm, tok);
}
}

/* Font & rendering */
static void init_font(struct sw_wm *wm) {
if (wm->font_ready) return;
FT_Library ft;
if (FT_Init_FreeType(&ft)) return;
const char *paths[] = {
"/usr/share/fonts/TTF/DejaVuSansMono.ttf",
"/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
"/usr/share/fonts/liberation/LiberationMono-Regular.ttf",
"/usr/share/fonts/noto/NotoSansMono-Regular.ttf",
NULL
};
FT_Face face = NULL;
for (int i = 0; paths[i]; i++) {
if (FT_New_Face(ft, paths[i], 0, &face) == 0) break;
}
if (!face) { FT_Done_FreeType(ft); return; }
FT_Set_Pixel_Sizes(face, 0, 14);
int gw = 9, gh = 16, atlas_w = gw * 96, atlas_h = gh;
uint8_t *rgba = calloc((size_t)(atlas_w * atlas_h * 4), 1);
if (!rgba) { FT_Done_Face(face); FT_Done_FreeType(ft); return; }
for (int ch = 32; ch < 128; ch++) {
if (FT_Load_Char(face, (FT_ULong)ch, FT_LOAD_RENDER)) continue;
FT_Bitmap *bm = &face->glyph->bitmap;
int ox = (ch - 32) * gw + face->glyph->bitmap_left;
int oy = 12 - face->glyph->bitmap_top;
for (unsigned int y = 0; y < bm->rows; y++) {
for (unsigned int x = 0; x < bm->width; x++) {
int dx = ox + (int)x, dy = oy + (int)y;
if (dx < (ch - 32) * gw || dx >= (ch - 31) * gw || dy < 0 || dy >= gh) continue;
uint8_t a = bm->buffer[y * bm->pitch + x];
size_t idx = (size_t)((dy * atlas_w + dx) * 4);
rgba[idx + 0] = a; rgba[idx + 1] = a; rgba[idx + 2] = a; rgba[idx + 3] = a;
}
}
}
glGenTextures(1, &wm->font_tex.id);
glBindTexture(GL_TEXTURE_2D, wm->font_tex.id);
glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, atlas_w, atlas_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
glBindTexture(GL_TEXTURE_2D, 0);
wm->font_tex.width = atlas_w; wm->font_tex.height = atlas_h; wm->font_tex.has_alpha = true;
wm->glyph_w = gw; wm->glyph_h = gh; wm->font_ready = true;
free(rgba); FT_Done_Face(face); FT_Done_FreeType(ft);
}

static void draw_text(struct sw_wm *wm, int32_t x, int32_t y, const char *s, const float col[4]) {
if (!wm->font_ready || !s) return;
struct wls_renderer *r = &wm->renderer;
glActiveTexture(GL_TEXTURE0);
glBindTexture(GL_TEXTURE_2D, wm->font_tex.id);
glUniform1i(r->unif_mode, 1);
glUniform4fv(r->unif_color, 1, col);
glEnableVertexAttribArray((GLuint)r->attr_pos);
glEnableVertexAttribArray((GLuint)r->attr_uv);
int32_t cx = x;
for (const char *p = s; *p; p++) {
unsigned char c = (unsigned char)*p;
if (c < 32 || c >= 128) c = '?';
float u0 = (float)((c - 32) * wm->glyph_w) / (float)wm->font_tex.width;
float u1 = (float)((c - 31) * wm->glyph_w) / (float)wm->font_tex.width;
float x0 = (float)cx, y0 = (float)y, x1 = (float)(cx + wm->glyph_w), y1 = (float)(y + wm->glyph_h);
const float verts[8] = { x0, y0, x1, y0, x0, y1, x1, y1 };
const float uvs[8]   = { u0, 0.0f, u1, 0.0f, u0, 1.0f, u1, 1.0f };
glVertexAttribPointer((GLuint)r->attr_pos, 2, GL_FLOAT, GL_FALSE, 0, verts);
glVertexAttribPointer((GLuint)r->attr_uv, 2, GL_FLOAT, GL_FALSE, 0, uvs);
glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
cx += wm->glyph_w;
}
glDisableVertexAttribArray((GLuint)r->attr_pos);
glDisableVertexAttribArray((GLuint)r->attr_uv);
glBindTexture(GL_TEXTURE_2D, 0);
}

static void render_surface(struct wls_renderer *r, struct wls_surface *surf, int32_t x, int32_t y) {
if (!surf) return;
if (surf->has_buffer) {
wls_render_texture(r, &surf->tex, (struct wls_box){ x, y, surf->width, surf->height }, 1.0f);
}
struct wls_surface *sub;
wl_list_for_each(sub, &surf->subsurfaces, sub_link) {
render_surface(r, sub, x + sub->sub_x, y + sub->sub_y);
}
}

static void render_node(struct sw_wm *wm, struct wls_output *out, struct sw_node *n, uint32_t msec) {
if (!n) return;
if (!n->is_container) {
if (!n->view || !n->view->mapped) return;
struct wls_box b = { n->geom.x - out->x, n->geom.y - out->y, n->geom.width, n->geom.height };
int bw = n->is_fullscreen ? 0 : wm->border_px;
if (bw > 0) {
const struct sw_colors *c = (n == wm->focused) ? &wm->col_focused : &wm->col_unfocused;
wls_render_rect(&wm->renderer, b, c->border);
}
struct wls_box clip = { b.x + bw, b.y + bw, b.width - bw * 2, b.height - bw * 2 };
if (clip.width < 1) clip.width = 1;
if (clip.height < 1) clip.height = 1;
if (n->view->surface) {
wls_render_scissor(out, &clip);
render_surface(&wm->renderer, n->view->surface, clip.x - n->view->geo_x, clip.y - n->view->geo_y);
wls_render_scissor(out, NULL);
wls_surface_send_frame_done(n->view->surface, msec);
}
return;
}
if (n->num_children == 0) return;

if (n->layout == L_TABBED || n->layout == L_STACKING) {
int bx = n->geom.x - out->x, by = n->geom.y - out->y;
for (int i = 0; i < n->num_children; i++) {
bool act = (i == n->active_tab);
const struct sw_colors *c = act ? &wm->col_focused : &wm->col_unfocused;
struct wls_box tb = (n->layout == L_TABBED)
? (struct wls_box){ bx + (n->geom.width * i) / n->num_children, by, n->geom.width / n->num_children, TITLEBAR_H }
: (struct wls_box){ bx, by + TITLEBAR_H * i, n->geom.width, TITLEBAR_H };
wls_render_rect(&wm->renderer, tb, c->bg);
struct sw_node *lf = first_leaf(n->children[i]);
const char *ttl = (lf && lf->view && lf->view->title) ? lf->view->title : "window";
draw_text(wm, tb.x + 6, tb.y + 3, ttl, c->text);
}
render_node(wm, out, n->children[n->active_tab], msec);
return;
}

for (int i = 0; i < n->num_children; i++) {
render_node(wm, out, n->children[i], msec);
}
}

static void draw_bar(struct sw_wm *wm, struct wls_output *out) {
if (!wm->bar_enabled) return;
int by = wm->bar_bottom ? (out->height - BAR_H) : 0;
const float bg[4] = { 0.196f, 0.196f, 0.196f, 1.0f };
const float white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
const float dim[4] = { 0.36f, 0.36f, 0.36f, 1.0f };
wls_render_rect(&wm->renderer, (struct wls_box){ 0, by, out->width, BAR_H }, bg);

int x = 0;
for (int i = 0; i < MAX_WS; i++) {
bool cur = (i == wm->cur_ws);
bool occ = (wm->ws[i].root && wm->ws[i].root->num_children > 0);
if (!cur && !occ) continue;
char lbl[16];
snprintf(lbl, sizeof(lbl), " %d ", (i + 1) % 10 == 0 ? 10 : i + 1);
int w = (int)strlen(lbl) * wm->glyph_w + 8;
wls_render_rect(&wm->renderer, (struct wls_box){ x, by, w, BAR_H }, cur ? wm->col_focused.bg : bg);
draw_text(wm, x + 4, by + 4, lbl, cur ? white : dim);
x += w + 2;
}

if (strcmp(wm->current_mode, "default") != 0) {
char mb[80];
snprintf(mb, sizeof(mb), " [%s] ", wm->current_mode);
wls_render_rect(&wm->renderer, (struct wls_box){ x + 4, by, (int)strlen(mb) * wm->glyph_w + 8, BAR_H }, wm->col_urgent.bg);
draw_text(wm, x + 8, by + 4, mb, white);
}

if (wm->bar_status[0]) {
int sw = (int)strlen(wm->bar_status) * wm->glyph_w + 12;
draw_text(wm, out->width - sw, by + 4, wm->bar_status, white);
}
}

static void on_frame(struct wls_server *srv, struct wls_output *out) {
if (!srv->session_active) return;
struct sw_wm *wm = srv->user_data;
uint32_t msec = now_msec();

wls_render_begin(&wm->renderer, out);
if (!wm->font_ready) init_font(wm);
wls_render_clear(0.11f, 0.14f, 0.19f, 1.0f);

if (wm->lock.locked) {
if (wm->lock.lock_surface) {
render_surface(&wm->renderer, wm->lock.lock_surface, 0, 0);
wls_surface_send_frame_done(wm->lock.lock_surface, msec);
}
} else {
struct wls_view *v;
wl_list_for_each(v, &srv->views, link) {
if (v->mapped && v->type == WLS_VIEW_LAYER && v->layer <= WLS_LAYER_BOTTOM) {
render_surface(&wm->renderer, v->surface, v->x - out->x, v->y - out->y);
wls_surface_send_frame_done(v->surface, msec);
}
}

render_node(wm, out, wm->ws[wm->cur_ws].root, msec);

for (int i = 0; i < wm->num_floating; i++) {
if (!wm->floating[i]->is_scratchpad) render_node(wm, out, wm->floating[i], msec);
}

if (wm->focused && !wm->focused->is_floating && wm->focused->is_fullscreen) {
render_node(wm, out, wm->focused, msec);
}

draw_bar(wm, out);

wl_list_for_each(v, &srv->views, link) {
if (v->mapped && v->type == WLS_VIEW_LAYER && v->layer >= WLS_LAYER_TOP) {
render_surface(&wm->renderer, v->surface, v->x - out->x, v->y - out->y);
wls_surface_send_frame_done(v->surface, msec);
}
}
}

int32_t cx = (int32_t)srv->cursor_x - out->x;
int32_t cy = (int32_t)srv->cursor_y - out->y;
if (wm->seat.cursor_surface) {
if (wm->seat.cursor_surface->has_buffer) {
render_surface(&wm->renderer, wm->seat.cursor_surface, cx - wm->seat.cursor_hot_x, cy - wm->seat.cursor_hot_y);
}
} else {
const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
const float white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
wls_render_rect(&wm->renderer, (struct wls_box){ cx, cy, 12, 12 }, black);
wls_render_rect(&wm->renderer, (struct wls_box){ cx + 1, cy + 1, 10, 10 }, white);
}

wls_screencopy_capture_output(out);
wls_output_commit(out);
}

static void on_view_map(struct wls_server *srv, struct wls_view *v) {
struct sw_wm *wm = srv->user_data;
if (v->type == WLS_VIEW_LAYER) { arrange_all(wm); return; }

struct sw_node *leaf = calloc(1, sizeof(*leaf));
if (!leaf) return;
leaf->view = v;
v->user_data = leaf;

struct sw_workspace *ws = &wm->ws[wm->cur_ws];
insert_into_workspace(wm, ws, leaf);
focus_node(wm, leaf);
}

static void on_view_unmap(struct wls_server *srv, struct wls_view *v) {
struct sw_wm *wm = srv->user_data;
if (v->type == WLS_VIEW_LAYER) { arrange_all(wm); return; }

struct sw_node *leaf = v->user_data;
if (!leaf) return;
if (wm->grab_node == leaf) { wm->grab_mode = 0; wm->grab_node = NULL; }

struct sw_workspace *ws = &wm->ws[wm->cur_ws];
if (leaf->is_floating) {
remove_floating(wm, leaf);
} else if (leaf->parent) {
struct sw_node *p = leaf->parent;
container_remove_child(p, leaf);
prune_empty_containers(ws, p);
}
if (ws->focused == leaf) ws->focused = first_leaf(ws->root);
if (wm->focused == leaf) wm->focused = NULL;
free(leaf);
v->user_data = NULL;
focus_node(wm, ws->focused);
}

static struct sw_node *node_at(struct sw_node *n, double x, double y) {
if (!n) return NULL;
if (!n->is_container) {
if (x >= n->geom.x && x < n->geom.x + n->geom.width &&
    y >= n->geom.y && y < n->geom.y + n->geom.height) return n;
return NULL;
}
if (n->layout == L_TABBED || n->layout == L_STACKING) {
if (n->num_children > 0) return node_at(n->children[n->active_tab], x, y);
return NULL;
}
for (int i = 0; i < n->num_children; i++) {
struct sw_node *hit = node_at(n->children[i], x, y);
if (hit) return hit;
}
return NULL;
}

static void on_key(struct wls_server *srv, uint32_t time_msec, uint32_t keycode,
                   xkb_keysym_t sym, uint32_t mods, bool pressed) {
struct sw_wm *wm = srv->user_data;
wm->mods = mods;
if (pressed) {
xkb_keysym_t low = xkb_keysym_to_lower(sym);
for (int i = 0; i < wm->num_binds; i++) {
struct sw_bind *b = &wm->binds[i];
if (wm->lock.locked && !b->locked) continue;
if (strcmp(b->mode, wm->current_mode) != 0) continue;
if (b->mods == mods && (b->sym == sym || b->sym == low)) {
exec_sway_cmd(wm, b->cmd);
return;
}
}
}
wls_seat_notify_key(&wm->seat, time_msec, keycode, pressed);
wls_seat_notify_modifiers(&wm->seat);
}

static void on_motion(struct wls_server *srv, uint32_t time_msec, double rdx, double rdy) {
(void)rdx; (void)rdy;
struct sw_wm *wm = srv->user_data;
if (wm->grab_mode == 1 && wm->grab_node) {
wm->grab_node->float_geom.x = wm->grab_ox + (int)(srv->cursor_x - wm->grab_cx);
wm->grab_node->float_geom.y = wm->grab_oy + (int)(srv->cursor_y - wm->grab_cy);
arrange_all(wm); return;
}
if (wm->grab_mode == 2 && wm->grab_node) {
int nw = wm->grab_ow + (int)(srv->cursor_x - wm->grab_cx);
int nh = wm->grab_oh + (int)(srv->cursor_y - wm->grab_cy);
if (nw < 80) nw = 80;
if (nh < 60) nh = 60;
wm->grab_node->float_geom.width = nw;
wm->grab_node->float_geom.height = nh;
arrange_all(wm); return;
}

struct sw_node *hit = NULL;
for (int i = wm->num_floating - 1; i >= 0; i--) {
if (!wm->floating[i]->is_scratchpad) {
hit = node_at(wm->floating[i], srv->cursor_x, srv->cursor_y);
if (hit) break;
}
}
if (!hit) hit = node_at(wm->ws[wm->cur_ws].root, srv->cursor_x, srv->cursor_y);

if (hit && hit->view && hit->view->surface) {
if (wm->focused != hit) focus_node(wm, hit);
int bw = hit->is_fullscreen ? 0 : wm->border_px;
double lx = srv->cursor_x - (hit->geom.x + bw) + hit->view->geo_x;
double ly = srv->cursor_y - (hit->geom.y + bw) + hit->view->geo_y;
wls_seat_set_pointer_focus(&wm->seat, hit->view->surface, lx, ly);
wls_seat_notify_motion(&wm->seat, time_msec, lx, ly);
} else {
wls_seat_set_pointer_focus(&wm->seat, NULL, 0, 0);
}
damage_all(wm);
}

static void on_button(struct wls_server *srv, uint32_t time_msec, uint32_t button, bool pressed) {
struct sw_wm *wm = srv->user_data;
if (!pressed) {
if (wm->grab_mode != 0) {
if (wm->grab_node && wm->grab_node->view) wm->grab_node->view->resizing = false;
wm->grab_mode = 0; wm->grab_node = NULL;
arrange_all(wm); return;
}
wls_seat_notify_button(&wm->seat, time_msec, button, false);
return;
}

struct sw_node *hit = NULL;
for (int i = wm->num_floating - 1; i >= 0; i--) {
if (!wm->floating[i]->is_scratchpad) {
hit = node_at(wm->floating[i], srv->cursor_x, srv->cursor_y);
if (hit) break;
}
}
if (!hit) hit = node_at(wm->ws[wm->cur_ws].root, srv->cursor_x, srv->cursor_y);
if (hit && wm->focused != hit) focus_node(wm, hit);

if (hit && wm->floating_mod && (wm->mods == wm->floating_mod) &&
    (button == BTN_LEFT || button == BTN_RIGHT)) {
if (!hit->is_floating) {
hit->float_geom = hit->geom;
toggle_floating_node(wm, hit);
}
bool do_resize = (button == BTN_RIGHT) ^ wm->floating_inverse;
wm->grab_mode = do_resize ? 2 : 1;
wm->grab_node = hit;
wm->grab_cx = srv->cursor_x; wm->grab_cy = srv->cursor_y;
wm->grab_ox = hit->float_geom.x; wm->grab_oy = hit->float_geom.y;
wm->grab_ow = hit->float_geom.width; wm->grab_oh = hit->float_geom.height;
if (do_resize && hit->view) hit->view->resizing = true;
return;
}

if (hit && hit->view && hit->view->surface) {
int bw = hit->is_fullscreen ? 0 : wm->border_px;
double lx = srv->cursor_x - (hit->geom.x + bw) + hit->view->geo_x;
double ly = srv->cursor_y - (hit->geom.y + bw) + hit->view->geo_y;
wls_seat_set_pointer_focus(&wm->seat, hit->view->surface, lx, ly);
wls_seat_notify_button(&wm->seat, time_msec, button, true);
}
}

static void on_axis(struct wls_server *srv, uint32_t time_msec, uint32_t axis, double value) {
struct sw_wm *wm = srv->user_data;
wls_seat_notify_axis(&wm->seat, time_msec, axis, value);
}

static void on_session_active(struct wls_server *srv, bool active) {
if (active) {
struct wls_output *out;
wl_list_for_each(out, &srv->outputs, link) on_frame(srv, out);
}
}

static int on_bar_data(int fd, uint32_t mask, void *data) {
(void)mask;
struct sw_wm *wm = data;
char buf[512];
ssize_t n = read(fd, buf, sizeof(buf) - 1);
if (n > 0) {
buf[n] = '\0';
char *nl = strrchr(buf, '\n');
if (nl) *nl = '\0';
char *last = strrchr(buf, '\n');
snprintf(wm->bar_status, sizeof(wm->bar_status), "%s", last ? last + 1 : buf);
damage_all(wm);
}
return 0;
}

static int on_ipc_accept(int fd, uint32_t mask, void *data) {
(void)mask;
struct sw_wm *wm = data;
int cfd = accept(fd, NULL, NULL);
if (cfd < 0) return 0;
uint8_t hdr[14];
if (read(cfd, hdr, 14) == 14 && memcmp(hdr, "i3-ipc", 6) == 0) {
uint32_t len = 0, type = 0;
memcpy(&len, hdr + 6, 4);
memcpy(&type, hdr + 10, 4);
if (len < 1024) {
char payload[1024];
ssize_t r = len > 0 ? read(cfd, payload, len) : 0;
payload[r > 0 ? r : 0] = '\0';
if (type == 0) exec_sway_cmd(wm, payload);
const char *ok = "[{\"success\":true}]";
uint32_t rlen = (uint32_t)strlen(ok);
uint8_t rhdr[14] = { 'i','3','-','i','p','c', 0,0,0,0, 0,0,0,0 };
memcpy(rhdr + 6, &rlen, 4);
memcpy(rhdr + 10, &type, 4);
write(cfd, rhdr, 14);
write(cfd, ok, rlen);
}
}
close(cfd);
return 0;
}

int main(int argc, char **argv) {
(void)argc; (void)argv;
signal(SIGCHLD, SIG_IGN);
signal(SIGPIPE, SIG_IGN);

memset(&g_sw, 0, sizeof(g_sw));
snprintf(g_sw.current_mode, sizeof(g_sw.current_mode), "default");
g_sw.floating_mod = WLS_MOD_LOGO;
g_sw.border_px = 2;
g_sw.gaps_inner = 4;
g_sw.gaps_outer = 0;
parse_hex_color("#4c7899", g_sw.col_focused.border);
parse_hex_color("#285577", g_sw.col_focused.bg);
parse_hex_color("#ffffff", g_sw.col_focused.text);
parse_hex_color("#2e9ef4", g_sw.col_focused.indicator);
parse_hex_color("#333333", g_sw.col_unfocused.border);
parse_hex_color("#222222", g_sw.col_unfocused.bg);
parse_hex_color("#888888", g_sw.col_unfocused.text);
parse_hex_color("#292d2e", g_sw.col_unfocused.indicator);
parse_hex_color("#2f343a", g_sw.col_urgent.border);
parse_hex_color("#900000", g_sw.col_urgent.bg);
parse_hex_color("#ffffff", g_sw.col_urgent.text);
parse_hex_color("#900000", g_sw.col_urgent.indicator);

for (int i = 0; i < MAX_WS; i++) {
g_sw.ws[i].num = i + 1;
snprintf(g_sw.ws[i].name, sizeof(g_sw.ws[0].name), "%d", i + 1);
}
g_sw.srv.user_data = &g_sw;

const struct wls_callbacks cb = {
.output_frame   = on_frame,
.view_map       = on_view_map,
.view_unmap     = on_view_unmap,
.key_event      = on_key,
.pointer_motion = on_motion,
.pointer_button = on_button,
.pointer_axis   = on_axis,
.session_active = on_session_active,
};

if (!wls_server_init(&g_sw.srv, &cb, &g_sw)) return 1;
if (!wls_drm_init(&g_sw.srv)) return 1;
if (!wls_input_init(&g_sw.srv)) return 1;
if (!wls_renderer_init(&g_sw.srv, &g_sw.renderer)) return 1;
if (!wls_compositor_init(&g_sw.srv)) return 1;
if (!wls_seat_init(&g_sw.srv, &g_sw.seat)) return 1;
if (!wls_dmabuf_init(&g_sw.srv)) return 1;
if (!wls_clipboard_init(&g_sw.srv, &g_sw.seat, &g_sw.clipboard)) return 1;
if (!wls_xdg_shell_init(&g_sw.srv)) return 1;
if (!wls_decoration_init(&g_sw.srv)) return 1;
if (!wls_layer_shell_init(&g_sw.srv)) return 1;
if (!wls_proto_init(&g_sw.srv, &g_sw.lock)) return 1;
wls_xwayland_init(&g_sw.srv, &g_sw.xwayland);

if (g_sw.srv.socket_name) setenv("WAYLAND_DISPLAY", g_sw.srv.socket_name, 1);
if (g_sw.xwayland.display_name[0]) setenv("DISPLAY", g_sw.xwayland.display_name, 1);
setenv("XDG_CURRENT_DESKTOP", "sway", 1);

/* Start i3/Sway IPC socket */
g_sw.ipc_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
if (g_sw.ipc_fd >= 0) {
const char *rt = getenv("XDG_RUNTIME_DIR");
snprintf(g_sw.ipc_path, sizeof(g_sw.ipc_path), "%s/sway-ipc.%d.%d.sock",
rt ? rt : "/tmp", (int)getuid(), (int)getpid());
unlink(g_sw.ipc_path);
struct sockaddr_un addr = { .sun_family = AF_UNIX };
snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", g_sw.ipc_path);
if (bind(g_sw.ipc_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(g_sw.ipc_fd, 8) == 0) {
setenv("SWAYSOCK", g_sw.ipc_path, 1);
setenv("I3SOCK", g_sw.ipc_path, 1);
g_sw.ipc_ev = wl_event_loop_add_fd(g_sw.srv.loop, g_sw.ipc_fd, WL_EVENT_READABLE, on_ipc_accept, &g_sw);
}
}

/* Load ~/.config/sway/config or /etc/sway/config */
const char *home = getenv("HOME");
char cfg[512];
if (home) {
snprintf(cfg, sizeof(cfg), "%s/.config/sway/config", home);
parse_config_file(&g_sw, cfg, NULL);
}
if (g_sw.num_binds == 0) parse_config_file(&g_sw, "/etc/sway/config", NULL);

/* Launch bar status_command if configured */
if (g_sw.bar_enabled && g_sw.bar_cmd[0]) {
int pfd[2];
if (pipe(pfd) == 0) {
g_sw.bar_pid = fork();
if (g_sw.bar_pid == 0) {
setsid();
dup2(pfd[1], STDOUT_FILENO);
close(pfd[0]); close(pfd[1]);
execl("/bin/sh", "/bin/sh", "-c", g_sw.bar_cmd, NULL);
_exit(127);
}
close(pfd[1]);
g_sw.bar_fd = pfd[0];
g_sw.bar_ev = wl_event_loop_add_fd(g_sw.srv.loop, g_sw.bar_fd, WL_EVENT_READABLE, on_bar_data, &g_sw);
}
}

struct wls_output *out;
wl_list_for_each(out, &g_sw.srv.outputs, link) {
g_sw.srv.cursor_x = out->width * 0.5;
g_sw.srv.cursor_y = out->height * 0.5;
on_frame(&g_sw.srv, out);
}

wls_server_run(&g_sw.srv);

if (g_sw.bar_pid > 0) kill(g_sw.bar_pid, SIGTERM);
if (g_sw.ipc_fd >= 0) { close(g_sw.ipc_fd); unlink(g_sw.ipc_path); }
wls_xwayland_finish(&g_sw.xwayland);
wls_seat_finish(&g_sw.seat);
wls_renderer_finish(&g_sw.srv, &g_sw.renderer);
wls_input_finish(&g_sw.srv);
wls_drm_finish(&g_sw.srv);
wls_server_finish(&g_sw.srv);
return 0;
}
