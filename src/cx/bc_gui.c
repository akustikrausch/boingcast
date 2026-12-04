/* bc_gui.c - BoingCast frontend (see bc_gui.h). GadTools, the screen's font
 * and DrawInfo pens only: no custom imagery, no fixed pen numbers, so
 * themes, VisualPrefs and 3.2 settings draw the frames and gadgets as they
 * draw everything else. A good Workbench citizen, from 4 colours up.
 *
 * The main window is a normal resizable window with menus: a two-column
 * receiver list (name, kind), Connect / Disconnect / Search / Add, the
 * volume, "also play here" and a status line. Its gadgets are laid out
 * again from the window's size on every IDCMP_NEWSIZE.
 *
 * Nothing here blocks: requesters are non-modal, the ASL file requester
 * runs in its own little process and AmigaGuide opens asynchronously, so
 * the stream keeps flowing while the user clicks around. */
#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <intuition/intuition.h>
#include <intuition/screens.h>
#include <intuition/gadgetclass.h>
#include <intuition/sghooks.h>
#include <devices/inputevent.h>
#include <utility/hooks.h>
#include <graphics/gfxmacros.h>
#include <graphics/text.h>
#include <libraries/gadtools.h>
#include <libraries/locale.h>
#include <libraries/asl.h>
#include <workbench/workbench.h>
#include <workbench/icon.h>
#include <workbench/startup.h>
#include <dos/dos.h>
#include <dos/dostags.h>
#include <devices/clipboard.h>
#include <devices/ahi.h>
#include <proto/exec.h>
#include <proto/intuition.h>
#include <proto/graphics.h>
#include <proto/gadtools.h>
#include <proto/locale.h>
#include <proto/wb.h>
#include <proto/icon.h>
#include <proto/dos.h>
#include <proto/asl.h>
#include <libraries/commodities.h>
#include <proto/commodities.h>
#include <libraries/amigaguide.h>
#include <proto/amigaguide.h>
#include <clib/alib_protos.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "bc_gui.h"
#include "bc_offload.h"
#include "../audio/bc_tone.h"
#include "bc_mirror.h"
#include "../host/amiga/bc_lvo.h"

/* amigus.library FindCard (LVO -30): is there a card to offer in the settings? */
BC_LVO1(30, APTR, ag_FindCard, struct Library *, APTR, a0);
#include "bc_glyph.h"
#include "../bc_version.h"
#define BC_STRINGS_DEFAULTS
#include "bc_strings.h"

extern struct IntuitionBase *IntuitionBase;
struct GfxBase *GfxBase;
struct Library *GadToolsBase;
struct LocaleBase *LocaleBase;
struct Library *WorkbenchBase;
struct Library *AmigaGuideBase;      /* opened with the first help page */
extern struct Library *CxBase;       /* opened by bc_cx.c */
struct Library *AslBase;             /* only the file requester process opens it */
extern struct Library *IconBase;     /* opened by bc_cx.c for the tooltypes */

/* ahi.device's AHI_GetAudioAttrsA (LVO -108), for the unit names */

/* ------------------------------------------------------------ locale */

static struct Catalog *g_catalog;

/* locale.library v38 and our catalog, if either is around; English is
 * built in, so a missing catalog is no tragedy */
void bc_locale_open(const char *language)
{
    LocaleBase = (struct LocaleBase *)OpenLibrary((STRPTR)"locale.library", 38);
    if (!LocaleBase) return;
    if (language && *language)          /* tooltype LANGUAGE: this one, not the system's */
        g_catalog = OpenCatalog(NULL, (STRPTR)"BoingCast.catalog", OC_BuiltInLanguage, (ULONG)"english",
                                OC_Language, (ULONG)language, TAG_DONE);
    else
        g_catalog = OpenCatalog(NULL, (STRPTR)"BoingCast.catalog",
                                OC_BuiltInLanguage, (ULONG)"english", TAG_DONE);
}

void bc_locale_close(void)
{
    if (LocaleBase) {
        if (g_catalog) CloseCatalog(g_catalog);
        CloseLibrary((struct Library *)LocaleBase);
    }
    g_catalog = NULL;
    LocaleBase = NULL;
}

/* a string by id: the catalog's if it has one, else the built-in English */
const char *bc_str(int id)
{
    const char *def = (id >= 0 && id < BC_MSG_COUNT) ? bc_default_strings[id] : "";
    if (g_catalog)
        return (const char *)GetCatalogStr(g_catalog, id, (STRPTR)def);
    return def;
}

/* ------------------------------------------------------------ state */

/* gadget ids, for every window */
enum { G_LIST = 1, G_VOLUME, G_MIRROR, G_CONNECT, G_DISCONNECT, G_SEARCH, G_ADD, G_STATUS,
       G_PIN, G_PAIR, G_CANCEL, G_A_NAME, G_A_ADDR, G_A_KIND, G_A_SAVE,
       G_A_CANCEL, G_P_CANCEL, G_B_PAGES, G_B_TEXT, G_B_COPY, G_B_CLOSE,
       G_S_AUTO, G_S_BUTTON, G_S_APPICON, G_S_HOTKEY, G_S_UNIT, G_S_TIMING, G_S_FINE, G_S_WHEN, G_T_TITLES, G_T_BASS, G_T_TREBLE, G_T_FLAT, G_T_WARM, G_T_CLOSE,
       G_S_SAVE, G_S_USE, G_S_CANCEL };

/* menu ids (nm_UserData) */
enum { M_ABOUT = 1, M_GUIDE, M_DONATE, M_CLOSE, M_QUIT, M_CONNECT, M_DISCONNECT, M_SEARCH, M_ADD, M_REMOVE,
       M_FORGET, M_FORGET_ALL, M_PLAYFILE, M_STOP, M_LOUDER, M_SOFTER, M_MUTE, M_ALSO, M_PREFS, M_SOUND, M_SNAPSHOT };

/* a window and its GadTools gadget list, opened and closed as a pair */
typedef struct win {
    struct Window *w;
    struct Gadget *glist;
} win;

#define MAX_ITEMS BC_GUI_MAX
#define MAX_OUT 40                  /* entries of the sound card list */
#define MAX_MODES 36
#define ABOUT_LINES 40
#define ASL_PATH 256

/* what the file requester process posts back: the path and whether one was chosen */
typedef struct asl_msg {
    struct Message m;
    char path[ASL_PATH];
    int ok;
} asl_msg;

/* the whole GUI's state: screen, pens, every window, and what they show */
struct bc_gui {
    struct Screen *scr;
    struct DrawInfo *dri;
    APTR vi;
    struct TextAttr *ta;
    UWORD fh;                       /* font height */
    int ax;                         /* pixel aspect in eighths (16 on 640x256) */
    LONG pen_orange, pen_blue, pen_dim, pen_red;
    bc_bool badge;                  /* the title-bar button shows the pixel-art badge */
    struct Window *button;
    WORD bx, bw, bh;
    struct BitMap *bar_bg;          /* the title bar under the button */
    win main, pin, pairing, addr, about, set, snd;
    struct Gadget *g_bass, *g_treble, *g_titles;
    WORD snd_l, snd_t, snd_w, snd_h;    /* the curve's box */
    struct Menu *menus;
    struct Gadget *g_list, *g_volume, *g_mirror, *g_status, *g_pin, *g_a_name, *g_a_addr,
                  *g_a_kind, *g_p_text, *g_b_text, *g_b_pages, *g_s[8];
    struct List items;
    struct Node nodes[MAX_ITEMS + 2];
    char labels[MAX_ITEMS + 2][96];
    char kinds[MAX_ITEMS][64];      /* built on the main task: the render hook only draws */
    int n_items, active_item;       /* what the hook shows */
    char sel_name[64];              /* the selection, found again when the list changes */
    struct Gadget *g_btn[4];        /* Connect, Disconnect, Search, Add (NULL when not shown) */
    bc_bool narrow;                 /* two buttons only */
    UWORD menu_sig;                 /* the menu states last set */
    struct Window *ask_w;           /* "forget all pairings?" (not modal) */
    struct Window *don_w;           /* Donate (not modal) */
    struct Hook lv_hook;
    int sel;                        /* selected entry, -1 */
    ULONG click_s, click_m;         /* the last click on the list, for double-clicks */
    WORD geo[4];                    /* main window: left, top, inner width, inner height */
    bc_bool have_geo;
    struct List lines;
    struct Node line_nodes[ABOUT_LINES];
    const char *page_labels[5];
    char line_text[ABOUT_LINES][80];
    int about_page;
    WORD about_tw;                  /* About text width; longer lines wrap at a space */
    WORD about_head;                /* height of the About header */
    struct MsgPort *appport, *asl_port;
    bc_bool asl_busy;
    asl_msg asl;
    struct Window *err_w;           /* open error requester (not modal) */
    bc_bool err_retry;
    struct AppMenuItem *menu;
    struct AppIcon *appicon;
    struct DiskObject *icon;
    bc_gui_info info;
    bc_settings set_edit;           /* what the settings window shows */
    char unit_names[MAX_OUT][48];
    int out_unit[MAX_OUT];          /* what each entry of the sound card list means */
    ULONG out_mode[MAX_OUT];
    int n_out;
    bc_bool has_amigus;         /* the settings offer "AmiGUS, direct" */
    bc_bool has_zz9000;         /* and "ZZ9000AX, direct" */
    const char *unit_labels[MAX_OUT + 1], *when_labels[3], *title_labels[4], *timing_labels[3], *kind_labels[6];
    char status[200], pin_for[64], pair_text[160], pin_hint[2][100];
    int n_lines;                    /* lines on the About page shown */
    WORD pin_hw, pin_hh;
    int pair_pct, mute_from;
    bc_gui_action pending;
    bc_bool have_pending;
    APTR help;                      /* the manual, open in AmigaGuide (NULL: closed) */
    struct NewAmigaGuide help_nag;
    char help_path[200], help_node[24];
    bc_bool help_ready;             /* AmigaGuide takes commands */
    ULONG list_hash;                /* of the names shown, to redraw the list only when it changed */
};

/* ------------------------------------------------------------ helpers */

/* a text's width in pixels in the screen font (8 px per char if the font
 * will not open); every layout below is measured with this */
static WORD tlen(bc_gui *g, const char *s)
{
    struct RastPort rp;
    struct TextFont *f;
    WORD w;
    InitRastPort(&rp);
    f = OpenFont(g->ta);
    if (!f) return (WORD)(strlen(s) * 8);
    SetFont(&rp, f);
    w = (WORD)TextLength(&rp, (STRPTR)s, (UWORD)strlen(s));
    CloseFont(f);
    return w;
}

/* the widest of n texts */
static WORD maxlen(bc_gui *g, const char **s, int n)
{
    WORD m = 0;
    int i;
    for (i = 0; i < n; i++) { WORD t = tlen(g, s[i]); if (t > m) m = t; }
    return m;
}

/* close a window cleanly: answer what is still queued, then free its gadgets */
static void close_win(win *x)
{
    if (x->w) {
        struct IntuiMessage *m;
        while ((m = GT_GetIMsg(x->w->UserPort)) != NULL) GT_ReplyIMsg(m);
        CloseWindow(x->w);
        x->w = NULL;
    }
    if (x->glist) {
        FreeGadgets(x->glist);
        x->glist = NULL;
    }
}

/* the common requester window: drag bar, depth and close gadget, plus the
 * IDCMP every one of them needs (close, refresh, Esc, Help) */
static struct Window *open_win(bc_gui *g, win *x, WORD left, WORD top, WORD iw, WORD ih,
                               const char *title, ULONG idcmp)
{
    x->w = OpenWindowTags(NULL,
        WA_PubScreen, (ULONG)g->scr,
        WA_Left, left, WA_Top, top,
        WA_InnerWidth, iw, WA_InnerHeight, ih,
        WA_Title, (ULONG)title,
        WA_Gadgets, (ULONG)x->glist,
        WA_DragBar, TRUE, WA_DepthGadget, TRUE, WA_CloseGadget, TRUE,
        WA_Activate, TRUE, WA_RMBTrap, TRUE,
        WA_IDCMP, idcmp | IDCMP_CLOSEWINDOW | IDCMP_REFRESHWINDOW | IDCMP_VANILLAKEY | IDCMP_RAWKEY,
        TAG_DONE);
    if (x->w)
        GT_RefreshWindow(x->w, NULL);
    else if (x->glist) {                /* no window: its gadgets go too */
        FreeGadgets(x->glist);
        x->glist = NULL;
    }
    return x->w;
}

/* a NewGadget at (l, t) inside the window: border and title bar added */
static void ng_init(bc_gui *g, struct NewGadget *ng, WORD l, WORD t, WORD w, WORD h,
                    const char *text, UWORD id, ULONG flags)
{
    memset(ng, 0, sizeof *ng);
    ng->ng_LeftEdge = (WORD)(g->scr->WBorLeft + l);
    ng->ng_TopEdge = (WORD)(g->scr->WBorTop + g->fh + 1 + t);
    ng->ng_Width = w;
    ng->ng_Height = h;
    ng->ng_GadgetText = (STRPTR)text;
    ng->ng_TextAttr = g->ta;
    ng->ng_GadgetID = id;
    ng->ng_Flags = flags;
    ng->ng_VisualInfo = g->vi;
}

static const char *gadget_text(struct Gadget *gad)
{
    return (const char *)((struct StringInfo *)gad->SpecialInfo)->Buffer;
}

/* ------------------------------------------------------------ the ball */

typedef struct glyph_ctx { struct RastPort *rp; LONG pen[BC_INK_COUNT]; } glyph_ctx;

/* bc_glyph's brush on the Amiga: one RectFill per run */
static void glyph_fill(void *c, int x0, int y0, int x1, int y1, int ink)
{
    glyph_ctx *k = (glyph_ctx *)c;
    SetAPen(k->rp, (ULONG)k->pen[ink]);
    RectFill(k->rp, (WORD)x0, (WORD)y0, (WORD)x1, (WORD)y1);
}

/* A pen that shows on a background: ObtainBestPen gives the nearest colour,
 * which on a 4- or 8-colour screen can be the background itself. */
static UWORD ink(LONG pen, UWORD bg, UWORD fallback)
{
    return (UWORD)(pen >= 0 && (UWORD)pen != bg ? pen : fallback);
}

/* the ball's inks on a background pen: outline in the text pen, blue and
 * white squares, rings lit in the state colour */
static void ball_inks(bc_gui *g, glyph_ctx *k, UWORD bg, UWORD text, UWORD lit)
{
    UWORD *pens = g->dri->dri_Pens;
    k->pen[BC_INK_BODY] = text;
    k->pen[BC_INK_BALL_A] = ink(g->pen_blue, bg, ink(pens[FILLPEN], bg, text));
    k->pen[BC_INK_BALL_B] = pens[SHINEPEN];
    k->pen[BC_INK_WAVE] = lit;
    k->pen[BC_INK_DIM] = ink(g->pen_dim, bg, bg);           /* may vanish: fine */
    k->pen[BC_INK_CROSS] = ink(g->pen_red, bg, text);
}

/* ------------------------------------------------------------ button */

/* The title-bar button, our little stage. The ball is drawn from its
 * geometry at the bar's height (bc_glyph.c), over a copy of the title bar
 * taken before the button opened, so themed and gradient bars show
 * through. The rings tell the state: three lit when streaming, two while
 * connecting or pairing, one when idle, a cross when it failed. */
static void draw_button(bc_gui *g, bc_bool pressed)
{
    struct RastPort *rp;
    UWORD *pens, lit, bg;
    glyph_ctx k;
    int waves, gh, gw;
    if (!g->button) return;
    rp = g->button->RPort;
    pens = g->dri->dri_Pens;
    bg = pens[BARBLOCKPEN];
    if (g->bar_bg)
        BltBitMapRastPort(g->bar_bg, 0, 0, rp, 0, 0, g->bw, g->bh, 0xC0);
    else {
        SetAPen(rp, bg);
        RectFill(rp, 0, 0, (WORD)(g->bw - 1), (WORD)(g->bh - 1));
    }
    (void)pressed;                      /* no frame: themed bars (VisualPrefs) look flat */
    switch (g->info.state) {
    case BC_ENG_STREAMING:
        lit = ink(g->pen_blue, bg, ink(pens[FILLPEN], bg, pens[BARDETAILPEN])); waves = 3; break;
    case BC_ENG_CONNECTING: case BC_ENG_PAIRING: case BC_ENG_WAIT_PIN:
        lit = ink(g->pen_orange, bg, pens[BARDETAILPEN]); waves = 2; break;
    case BC_ENG_FAILED:
        lit = ink(g->pen_red, bg, pens[BARDETAILPEN]); waves = -1; break;
    default:
        lit = pens[BARDETAILPEN]; waves = 1; break;
    }
    k.rp = rp;
    ball_inks(g, &k, bg, pens[BARDETAILPEN], lit);
    if (g->badge) {                     /* the pixel-art badge, centred */
        bc_glyph_badge((g->bw - BC_BADGE_W) / 2, (g->bh - BC_BADGE_H) / 2, waves, glyph_fill, &k);
        return;
    }
    gh = g->bh - 2;
    gw = bc_glyph_width(gh, g->ax);
    bc_glyph_ball((g->bw - gw) / 2, 1, gh, g->ax, waves, glyph_fill, &k);
}

/* a borderless window in the screen's title bar, just left of the depth
 * gadget, sized from the bar's height */
static void open_button(bc_gui *g)
{
    struct Gadget *sg;
    WORD depth_left = g->scr->Width;
    if (g->button) return;
    for (sg = g->scr->FirstGadget; sg; sg = sg->NextGadget)
        if ((sg->GadgetType & GTYP_SYSTYPEMASK) == GTYP_SDEPTH)
            depth_left = (WORD)((sg->Flags & GFLG_RELRIGHT) ? g->scr->Width + sg->LeftEdge : sg->LeftEdge);
    g->bh = (WORD)(g->scr->BarHeight + 1);
    /* square pixels and room for it: the hand-set badge, sized like the
     * system gadgets; else the ball computed at the bar's height */
    g->badge = g->ax == 8 && g->bh >= BC_BADGE_H + 4;
    g->bw = (WORD)(g->badge ? BC_BADGE_W + 8 : bc_glyph_width(g->bh - 2, g->ax) + 6);
    g->bx = (WORD)(depth_left - g->bw);
    /* keep what the bar looks like there (theme, gradient, pattern) */
    if (!g->bar_bg) {
        g->bar_bg = AllocBitMap((ULONG)g->bw, (ULONG)g->bh, (ULONG)GetBitMapAttr(g->scr->RastPort.BitMap, BMA_DEPTH),
                                0, g->scr->RastPort.BitMap);
        if (g->bar_bg)
            BltBitMap(g->scr->RastPort.BitMap, g->bx, 0, g->bar_bg, 0, 0, g->bw, g->bh, 0xC0, 0xFF, NULL);
    }
    g->button = OpenWindowTags(NULL,
        WA_PubScreen, (ULONG)g->scr,
        WA_Left, g->bx, WA_Top, 0, WA_Width, g->bw, WA_Height, g->bh,
        WA_Borderless, TRUE, WA_Activate, FALSE, WA_RMBTrap, TRUE,
        WA_SimpleRefresh, TRUE,
        WA_IDCMP, IDCMP_MOUSEBUTTONS | IDCMP_REFRESHWINDOW,   /* drawn anew when a menu or window uncovers it */
        TAG_DONE);
    draw_button(g, g->main.w != NULL);
}

/* button on or off; off answers its pending messages before closing */
void bc_gui_set_button(bc_gui *g, bc_bool on)
{
    if (on) { open_button(g); return; }
    if (g->button) {
        struct IntuiMessage *m;
        while ((m = (struct IntuiMessage *)GetMsg(g->button->UserPort)) != NULL) ReplyMsg((struct Message *)m);
        CloseWindow(g->button);
        g->button = NULL;
    }
}

/* a stream is up or on its way (a failed one counts as idle) */
static bc_bool busy(bc_engine_state st)
{
    return st != BC_ENG_IDLE && st != BC_ENG_FAILED;
}

/* ------------------------------------------------------------ list texts */

/* s starts with p, ignoring the case of s (p is given in lower case) */
static int lower_starts(const char *s, const char *p)
{
    while (*p) {
        char c = *s++;
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        if (c != *p++) return 0;
    }
    return 1;
}

/* p anywhere in s (case matters) */
static int contains(const char *s, const char *p)
{
    size_t n = strlen(p);
    for (; *s; s++) if (!strncmp(s, p, n)) return 1;
    return 0;
}

/* the device behind a receiver, from the model mDNS reports; NULL when it
 * says nothing worth showing */
static const char *device_text(const bc_mdns_receiver *r)
{
    if (!strcmp(r->model, "manual") || !strcmp(r->model, "address")) return NULL;
    if (contains(r->model, "AppleTV")) return bc_str(MSG_KIND_APPLETV);
    if (contains(r->model, "AudioAccessory") || contains(r->model, "HomePod")) return bc_str(MSG_KIND_HOMEPOD);
    if (lower_starts(r->model, "mac") || lower_starts(r->model, "imac")) return bc_str(MSG_KIND_MAC);
    return r->model[0] ? r->model : NULL;
}

/* the left column: the name and, in brackets, the device. A tag that only
 * keeps two receivers of one name apart gives way to the device. */
static void name_text(const bc_mdns_receiver *r, char *out, size_t cap)
{
    const char *dev = device_text(r);
    char tag[BC_MDNS_LABEL_MAX + 4];
    size_t l = strlen(r->name), tl;
    if (dev) {
        static const char cast[] = " (Cast)";
        sprintf(tag, " (%s)", r->model);
        tl = strlen(tag);
        /* two receivers of one name: the tag is what tells them apart */
        if (l > tl && !strcmp(r->name + l - tl, tag)) dev = NULL;
        else if (r->auth == BC_AUTH_CAST && l > sizeof cast - 1 && !strcmp(r->name + l - (sizeof cast - 1), cast))
            l -= sizeof cast - 1;
        else if (contains(r->name, dev)) dev = NULL;    /* the name says it already */
    }
    if (dev) sprintf(out, "%.*s (%.*s)", (int)(l < cap / 2 ? l : cap / 2), r->name, (int)(cap / 2 - 5), dev);
    else {
        strncpy(out, r->name, cap - 1);
        out[cap - 1] = 0;
    }
}

/* the right column: the standard, then what is special about the entry */
static void kind_text(bc_gui *g, int i, char *out)
{
    const bc_mdns_receiver *r = &g->info.list[i];
    const char *k = r->auth == BC_AUTH_CAST ? "Google Cast" : r->auth == BC_AUTH_LEGACY ? bc_str(MSG_KIND_UNSUPPORTED) :
                    r->airplay2 && r->auth != BC_AUTH_PASSWORD ? bc_str(MSG_KIND_AP2) : bc_str(MSG_KIND_AP1);
    const char *e = i < MAX_ITEMS && g->info.paired[i] ? bc_str(MSG_KIND_PAIRED) :
                    !strcmp(r->model, "manual") || !strcmp(r->model, "address") ? bc_str(MSG_KIND_FIXED) :
                    r->auth == BC_AUTH_PASSWORD ? bc_str(MSG_KIND_PASSWORD) : NULL;
    if (e) sprintf(out, "%.30s, %.20s", k, e);
    else sprintf(out, "%.40s", k);
}

/* the list's nodes from the info, the selection found again by name; with
 * nothing found, "no receivers" and a way to add one by hand */
static void build_items(bc_gui *g)
{
    int i, n = g->info.count < MAX_ITEMS ? g->info.count : MAX_ITEMS;
    NewList(&g->items);
    g->n_items = 0;                     /* the hook draws nothing while this is rebuilt */
    g->sel = -1;
    for (i = 0; i < n; i++) {
        name_text(&g->info.list[i], g->labels[i], sizeof g->labels[i]);
        kind_text(g, i, g->kinds[i]);
        g->nodes[i].ln_Name = g->labels[i];
        AddTail(&g->items, &g->nodes[i]);
        if (g->sel_name[0] && !strcmp(g->info.list[i].name, g->sel_name)) g->sel = i;
    }
    g->active_item = g->info.active;
    g->n_items = n;
    if (!n) {                           /* offer the way out (how it searched: About, page 3) */
        strcpy(g->labels[0], bc_str(MSG_NO_RECEIVERS));
        sprintf(g->labels[1], "  -> %.80s", bc_str(MSG_ADD));
        g->nodes[0].ln_Name = g->labels[0];
        g->nodes[1].ln_Name = g->labels[1];
        AddTail(&g->items, &g->nodes[0]);
        AddTail(&g->items, &g->nodes[1]);
    }
}

/* Two columns in the list: the name on the left (cut with "..." when it does
 * not fit), the kind on the right, the connected one in bold. GadTools
 * calls this for every row, so it only draws: all texts are prepared on
 * the main task beforehand. */
static ULONG lv_render(BC_ASM(a0, struct Hook *h), BC_ASM(a2, struct Node *node), BC_ASM(a1, struct LVDrawMsg *msg))
{
    bc_gui *g = (bc_gui *)h->h_Data;
    struct RastPort *rp;
    UWORD *pens;
    struct TextExtent te;
    WORD l, t, r, b, y, kx;
    int i, sel;
    char kind[64];
    const char *name;
    UWORD fg, dim, bg;
    if (msg->lvdm_MethodID != LV_DRAW) return LVCB_UNKNOWN;
    rp = msg->lvdm_RastPort;
    pens = msg->lvdm_DrawInfo->dri_Pens;
    l = msg->lvdm_Bounds.MinX; t = msg->lvdm_Bounds.MinY;
    r = msg->lvdm_Bounds.MaxX; b = msg->lvdm_Bounds.MaxY;
    sel = msg->lvdm_State == LVR_SELECTED || msg->lvdm_State == LVR_SELECTEDDISABLED;
    bg = sel ? pens[FILLPEN] : pens[BACKGROUNDPEN];
    fg = sel ? pens[FILLTEXTPEN] : pens[TEXTPEN];
    dim = sel ? pens[FILLTEXTPEN] : (pens[SHADOWPEN] != bg ? pens[SHADOWPEN] : pens[TEXTPEN]);
    SetAPen(rp, bg);
    RectFill(rp, l, t, r, b);
    SetDrMd(rp, JAM1);
    y = (WORD)(t + ((b - t + 1) - rp->TxHeight) / 2 + rp->TxBaseline);
    i = (int)(node - g->nodes);
    name = node->ln_Name;
    kx = r;
    if (i >= 0 && i < g->n_items) {
        WORD kw;
        strcpy(kind, g->kinds[i]);
        kw = (WORD)TextLength(rp, (STRPTR)kind, (UWORD)strlen(kind));
        kx = (WORD)(r - 4 - kw);
        if (kx < l + (r - l) / 2) kx = (WORD)(l + (r - l) / 2);
        SetAPen(rp, dim);
        Move(rp, kx, y);
        Text(rp, (STRPTR)kind, (UWORD)TextFit(rp, (STRPTR)kind, (UWORD)strlen(kind), &te, NULL, 1,
                                                  (UWORD)(r - kx), (UWORD)(b - t + 1)));
        kx = (WORD)(kx - 10);
    }
    {
        WORD x = (WORD)(l + 4), avail;
        UWORD n = (UWORD)strlen(name), fit;
        SetAPen(rp, fg);
        if (i >= 0 && i == g->active_item) {            /* the connected one */
            SetSoftStyle(rp, FSF_BOLD, AskSoftStyle(rp));
        }
        avail = (WORD)(kx - x);
        if (avail < 0) avail = 0;
        fit = (UWORD)TextFit(rp, (STRPTR)name, n, &te, NULL, 1, (UWORD)avail, (UWORD)(b - t + 1));
        Move(rp, x, y);
        if (fit < n) {
            WORD dots = (WORD)TextLength(rp, (STRPTR)"...", 3);
            fit = (UWORD)TextFit(rp, (STRPTR)name, n, &te, NULL, 1, (UWORD)(avail > dots ? avail - dots : 0),
                                 (UWORD)(b - t + 1));
            Text(rp, (STRPTR)name, fit);
            Text(rp, (STRPTR)"...", 3);
        } else {
            Text(rp, (STRPTR)name, n);
        }
        SetSoftStyle(rp, FS_NORMAL, AskSoftStyle(rp));
    }
    return LVCB_OK;
}

/* the status line for the engine's state (receiver and error cut to fit) */
static void status_text(bc_gui *g)
{
    const char *who = g->info.receiver ? g->info.receiver : "";
    char w[64], e[100];
    strncpy(w, who, sizeof w - 1); w[sizeof w - 1] = 0;
    if (g->info.proto && !strcmp(g->info.proto, "Google Cast")) {   /* the protocol is named behind it */
        size_t wl = strlen(w);
        if (wl > 7 && !strcmp(w + wl - 7, " (Cast)")) w[wl - 7] = 0;
    }
    strncpy(e, g->info.error ? g->info.error : "", sizeof e - 1); e[sizeof e - 1] = 0;
    who = w;
    switch (g->info.state) {
    case BC_ENG_CONNECTING: sprintf(g->status, bc_str(MSG_STATE_CONNECTING), who); break;
    case BC_ENG_PAIRING: case BC_ENG_WAIT_PIN: sprintf(g->status, bc_str(MSG_STATE_PAIRING), who); break;
    case BC_ENG_STREAMING:
        if (g->info.playing) { strncpy(g->status, g->info.playing, sizeof g->status - 1); g->status[sizeof g->status - 1] = 0; }
        else sprintf(g->status, bc_str(MSG_STATE_STREAMING2), who, g->info.proto ? g->info.proto : "AirPlay 2");
        break;
    case BC_ENG_FAILED: sprintf(g->status, bc_str(MSG_STATE_FAILED), e); break;
    default: strcpy(g->status, bc_str(g->info.searching ? MSG_STATE_SEARCHING : MSG_STATE_IDLE)); break;
    }
}

/* ------------------------------------------------------------ menus */

/* Project, Receivers, Playback, Settings; the labels come from the
 * catalog in make_menus, only the shortcuts live here */
static struct NewMenu main_menu[] = {
    { NM_TITLE, NULL, 0, 0, 0, 0 },
    {  NM_ITEM, NULL, (STRPTR)"?", 0, 0, (APTR)M_ABOUT },
    {  NM_ITEM, NULL, 0, 0, 0, (APTR)M_GUIDE },
    {  NM_ITEM, NULL, 0, 0, 0, (APTR)M_DONATE },
    {  NM_ITEM, NM_BARLABEL, 0, 0, 0, 0 },
    {  NM_ITEM, NULL, (STRPTR)"W", 0, 0, (APTR)M_CLOSE },
    {  NM_ITEM, NULL, (STRPTR)"Q", 0, 0, (APTR)M_QUIT },
    { NM_TITLE, NULL, 0, 0, 0, 0 },
    {  NM_ITEM, NULL, (STRPTR)"C", 0, 0, (APTR)M_CONNECT },
    {  NM_ITEM, NULL, (STRPTR)"D", 0, 0, (APTR)M_DISCONNECT },
    {  NM_ITEM, NM_BARLABEL, 0, 0, 0, 0 },
    {  NM_ITEM, NULL, (STRPTR)"R", 0, 0, (APTR)M_SEARCH },
    {  NM_ITEM, NULL, (STRPTR)"N", 0, 0, (APTR)M_ADD },
    {  NM_ITEM, NULL, 0, 0, 0, (APTR)M_REMOVE },
    {  NM_ITEM, NM_BARLABEL, 0, 0, 0, 0 },
    {  NM_ITEM, NULL, 0, 0, 0, (APTR)M_FORGET },
    {  NM_ITEM, NULL, 0, 0, 0, (APTR)M_FORGET_ALL },
    { NM_TITLE, NULL, 0, 0, 0, 0 },
    {  NM_ITEM, NULL, (STRPTR)"P", 0, 0, (APTR)M_PLAYFILE },
    {  NM_ITEM, NULL, (STRPTR)"S", 0, 0, (APTR)M_STOP },
    {  NM_ITEM, NM_BARLABEL, 0, 0, 0, 0 },
    {  NM_ITEM, NULL, 0, 0, 0, 0 },
    {   NM_SUB, NULL, (STRPTR)"+", 0, 0, (APTR)M_LOUDER },
    {   NM_SUB, NULL, (STRPTR)"-", 0, 0, (APTR)M_SOFTER },
    {   NM_SUB, NULL, (STRPTR)"M", 0, 0, (APTR)M_MUTE },
    {  NM_ITEM, NULL, (STRPTR)"L", CHECKIT | MENUTOGGLE, 0, (APTR)M_ALSO },
    { NM_TITLE, NULL, 0, 0, 0, 0 },
    {  NM_ITEM, NULL, (STRPTR)"E", 0, 0, (APTR)M_PREFS },
    {  NM_ITEM, NULL, (STRPTR)"T", 0, 0, (APTR)M_SOUND },
    {  NM_ITEM, NULL, 0, 0, 0, (APTR)M_SNAPSHOT },
    {   NM_END, NULL, 0, 0, 0, 0 }
};

/* label the strip (text[] runs in step with main_menu, -1 for bars) and
 * lay it out, NewLook style; once per session */
static void make_menus(bc_gui *g)
{
    static const int text[] = {
        MSG_MENU_PROJECT, MSG_MENU_ABOUT, MSG_MENU_GUIDE, MSG_MENU_DONATE, -1, MSG_MENU_CLOSE, MSG_MENU_QUIT,
        MSG_MENU_RECEIVERS, MSG_MENU_CONNECT, MSG_MENU_DISCONNECT, -1, MSG_MENU_SEARCH, MSG_MENU_ADD,
        MSG_MENU_REMOVE, -1, MSG_MENU_FORGET, MSG_SET_FORGET_ALL,
        MSG_MENU_PLAYBACK, MSG_MENU_PLAYFILE, MSG_MENU_STOP, -1, MSG_MENU_VOLUME, MSG_MENU_LOUDER,
        MSG_MENU_SOFTER, MSG_MENU_MUTE, MSG_MENU_ALSO_HERE,
        MSG_MENU_SETTINGS, MSG_MENU_PREFS, MSG_MENU_SOUND, MSG_MENU_SNAPSHOT };
    int i;
    if (g->menus) return;
    for (i = 0; main_menu[i].nm_Type != NM_END; i++)
        if (text[i] >= 0) main_menu[i].nm_Label = (STRPTR)bc_str(text[i]);
    g->menus = CreateMenus(main_menu, GTMN_FrontPen, 0, TAG_DONE);
    if (g->menus && !LayoutMenus(g->menus, g->vi, GTMN_NewLookMenus, TRUE, TAG_DONE)) {
        FreeMenus(g->menus);
        g->menus = NULL;
    }
}

/* a menu item (or sub-item) by its user data */
static struct MenuItem *find_item(bc_gui *g, ULONG id)
{
    struct Menu *m;
    struct MenuItem *it, *sub;
    for (m = g->menus; m; m = m->NextMenu)
        for (it = m->FirstItem; it; it = it->NextItem) {
            if ((ULONG)GTMENUITEM_USERDATA(it) == id) return it;
            for (sub = it->SubItem; sub; sub = sub->NextItem)
                if ((ULONG)GTMENUITEM_USERDATA(sub) == id) return sub;
        }
    return NULL;
}

/* enable or ghost an item; checked: 1 / 0, or -1 to leave the tick alone */
static void set_item(bc_gui *g, ULONG id, bc_bool enabled, int checked)
{
    struct MenuItem *it = find_item(g, id);
    if (!it) return;
    if (enabled) it->Flags |= ITEMENABLED; else it->Flags &= ~ITEMENABLED;
    if (checked >= 0) {
        if (checked) it->Flags |= CHECKED; else it->Flags &= ~CHECKED;
    }
}

/* menu items that depend on the state and the selection; the state packs
 * into a signature word so an unchanged strip costs next to nothing */
static void update_menus(bc_gui *g)
{
    bc_bool streaming = busy(g->info.state);
    bc_bool have = g->sel >= 0 && g->sel < g->info.count;
    bc_bool manual = have && (!strcmp(g->info.list[g->sel].model, "manual"));
    bc_bool forget = have && g->sel < MAX_ITEMS && g->info.paired[g->sel];
    UWORD sig = (UWORD)(0x100 | have | streaming << 1 | manual << 2 | forget << 3 |
                        (g->info.mirror >= 0) << 4 | (g->info.mirror == 1) << 5);
    if (!g->menus || sig == g->menu_sig) return;   /* touch the strip only on a change */
    g->menu_sig = sig;
    if (g->main.w) ClearMenuStrip(g->main.w);
    set_item(g, M_CONNECT, have, -1);
    set_item(g, M_DISCONNECT, streaming, -1);
    set_item(g, M_STOP, streaming, -1);
    set_item(g, M_REMOVE, manual, -1);
    set_item(g, M_FORGET, forget, -1);
    set_item(g, M_ALSO, g->info.mirror >= 0, g->info.mirror == 1);
    if (g->main.w) ResetMenuStrip(g->main.w, g->menus);
}

/* ------------------------------------------------------------ main window */

/* Connect, Disconnect, Search, Add by index */
static const char *button_text(int i)
{
    static const int ids[4] = { MSG_CONNECT, MSG_DISCONNECT, MSG_SEARCH, MSG_ADD };
    return bc_str(ids[i]);
}

/* one width for all four buttons: the widest label plus room */
static WORD button_w(bc_gui *g)
{
    const char *b[4];
    int i;
    for (i = 0; i < 4; i++) b[i] = button_text(i);
    return (WORD)(maxlen(g, b, 4) + 20);
}

/* inner sizes: the smallest that still shows three list rows */
static void main_min(bc_gui *g, WORD *iw, WORD *ih)
{
    WORD bw = button_w(g);
    *iw = (WORD)(2 * bw + 6 + 8);
    if (*iw < 26 * 8) *iw = 26 * 8;
    *ih = (WORD)(4 + 3 * (g->fh + 2) + 4 + 6 + (g->fh + 6) + 6 + (g->fh + 4) + 6 +
                 (g->info.mirror >= 0 ? (g->fh + 4) + 6 : 0) + (g->fh + 6) + 4);
}

/* the highest pen the list hook draws with (GadTools scrolls that many planes) */
static UWORD max_pen(bc_gui *g)
{
    static const int which[5] = { BACKGROUNDPEN, TEXTPEN, FILLPEN, FILLTEXTPEN, SHADOWPEN };
    UWORD m = 0;
    int i;
    for (i = 0; i < 5; i++) if (g->dri->dri_Pens[which[i]] > m) m = g->dri->dri_Pens[which[i]];
    return m;
}

/* The main window's gadgets for an inner size, top to bottom: the list
 * takes what the rows below leave, then the buttons, volume, the mirror
 * box (only with a local unit) and the status line. top: the list's first
 * visible row, kept over a relayout. */
static void layout_main(bc_gui *g, WORD iw, WORD ih, ULONG top)
{
    struct NewGadget ng;
    struct Gadget *gad;
    WORD bw = button_w(g), y, lh, x, vlw, nb, i, slot;
    WORD rows_below = (WORD)(6 + (g->fh + 6) + 6 + (g->fh + 4) + 6 + (g->info.mirror >= 0 ? (g->fh + 4) + 6 : 0) +
                             (g->fh + 6) + 4);
    static char level_fmt[12];
    gad = CreateContext(&g->main.glist);
    g->lv_hook.h_Entry = (HOOKFUNC)lv_render;
    g->lv_hook.h_Data = g;
    build_items(g);
    lh = (WORD)(ih - 4 - rows_below);
    if (lh < 3 * (g->fh + 2) + 4) lh = (WORD)(3 * (g->fh + 2) + 4);
    ng_init(g, &ng, 4, 4, (WORD)(iw - 8), lh, NULL, G_LIST, 0);
    g->g_list = gad = CreateGadget(LISTVIEW_KIND, gad, &ng, GTLV_Labels, (ULONG)&g->items,
                                   GTLV_ShowSelected, 0, GTLV_Selected, (ULONG)(LONG)g->sel,
                                   GTLV_Top, (ULONG)top,
                                   GTLV_CallBack, (ULONG)&g->lv_hook, GTLV_MaxPen, (ULONG)max_pen(g),
                                   GTLV_ItemHeight, g->fh + 2, TAG_DONE);
    y = (WORD)(4 + lh + 6);
    /* buttons: four when they fit, else Connect/Disconnect and Search */
    nb = (WORD)((iw - 8 + 6) / (bw + 6) >= 4 ? 4 : 2);
    g->narrow = nb == 2;
    slot = (WORD)((iw - 8 - (nb - 1) * 6) / nb);
    for (i = 0; i < 4; i++) g->g_btn[i] = NULL;
    for (i = 0; i < nb; i++) {
        int which = nb == 4 ? i : (i == 0 ? (busy(g->info.state) ? 1 : 0) : 2);
        bc_bool off = (which == 0 && g->sel < 0) || (which == 1 && !busy(g->info.state));
        ng_init(g, &ng, (WORD)(4 + i * (slot + 6)), y, slot, (WORD)(g->fh + 6), button_text(which),
                (UWORD)(G_CONNECT + which), PLACETEXT_IN);
        g->g_btn[which] = gad = CreateGadget(BUTTON_KIND, gad, &ng, GA_Disabled, off, TAG_DONE);
    }
    y = (WORD)(y + g->fh + 6 + 6);
    vlw = (WORD)(tlen(g, bc_str(MSG_VOLUME)) + 12);
    strcpy(level_fmt, "%3ld %%");
    x = (WORD)(tlen(g, "100 %") + 12);
    ng_init(g, &ng, (WORD)(4 + vlw), y, (WORD)(iw - 8 - vlw - x), (WORD)(g->fh + 4), bc_str(MSG_VOLUME), G_VOLUME,
            PLACETEXT_LEFT);
    g->g_volume = gad = CreateGadget(SLIDER_KIND, gad, &ng, GTSL_Min, 0, GTSL_Max, 100,
                                     GTSL_Level, g->info.volume, GTSL_LevelFormat, (ULONG)level_fmt,
                                     GTSL_MaxLevelLen, 5, GTSL_LevelPlace, PLACETEXT_RIGHT,
                                     GA_RelVerify, TRUE, TAG_DONE);
    y = (WORD)(y + g->fh + 4 + 6);
    if (g->info.mirror >= 0) {          /* only when a local AHI unit is set */
        static char label[64];
        sprintf(label, "%.40s (%.20s)", bc_str(MSG_ALSO_HERE), g->info.mirror_mode ? g->info.mirror_mode : "");
        ng_init(g, &ng, 4, y, 26, (WORD)(g->fh + 4), label, G_MIRROR, PLACETEXT_RIGHT);
        g->g_mirror = gad = CreateGadget(CHECKBOX_KIND, gad, &ng, GTCB_Checked, g->info.mirror == 1,
                                         GTCB_Scaled, TRUE, TAG_DONE);
        y = (WORD)(y + g->fh + 4 + 6);
    } else {
        g->g_mirror = NULL;
    }
    status_text(g);
    ng_init(g, &ng, 4, y, (WORD)(iw - 8), (WORD)(g->fh + 6), NULL, G_STATUS, 0);
    g->g_status = gad = CreateGadget(TEXT_KIND, gad, &ng, GTTX_Text, (ULONG)g->status, GTTX_Border, TRUE,
                                     GTTX_Clipped, TRUE, TAG_DONE);
    if (!gad) {                         /* out of memory on the way: no half a set of gadgets */
        FreeGadgets(g->main.glist);
        g->main.glist = NULL;
        g->g_list = g->g_volume = g->g_mirror = g->g_status = NULL;
        for (i = 0; i < 4; i++) g->g_btn[i] = NULL;
    }
}

/* a window's size without its borders */
static void inner_size(struct Window *w, WORD *iw, WORD *ih)
{
    *iw = (WORD)(w->Width - w->BorderLeft - w->BorderRight);
    *ih = (WORD)(w->Height - w->BorderTop - w->BorderBottom);
}

/* the window got a new size: tear the gadgets down and build them all
 * again from the new size, list scroll position and geometry kept */
static void relayout_main(bc_gui *g)
{
    struct Window *w = g->main.w;
    struct IntuiMessage *m;
    WORD iw, ih, mw, mh;
    ULONG top = 0;
    if (!w) return;
    inner_size(w, &iw, &ih);
    if (g->g_list) GT_GetGadgetAttrs(g->g_list, w, NULL, GTLV_Top, (ULONG)&top, TAG_DONE);
    /* messages still queued point at the gadgets about to be freed: drop them */
    while ((m = GT_GetIMsg(w->UserPort)) != NULL) GT_ReplyIMsg(m);
    RemoveGList(w, g->main.glist, -1);
    FreeGadgets(g->main.glist);
    g->main.glist = NULL;
    SetAPen(w->RPort, g->dri->dri_Pens[BACKGROUNDPEN]);
    RectFill(w->RPort, w->BorderLeft, w->BorderTop, (WORD)(w->Width - w->BorderRight - 1),
             (WORD)(w->Height - w->BorderBottom - 1));
    layout_main(g, iw, ih, top);
    main_min(g, &mw, &mh);              /* the mirror box may have changed the minimum */
    WindowLimits(w, (WORD)(mw + w->BorderLeft + w->BorderRight), (WORD)(mh + w->BorderTop + w->BorderBottom),
                 (UWORD)~0, (UWORD)~0);
    if (g->main.glist) {
        AddGList(w, g->main.glist, (UWORD)~0, -1, NULL);
        RefreshGList(g->main.glist, w, NULL, -1);
        GT_RefreshWindow(w, NULL);
    }
    RefreshWindowFrame(w);
    g->geo[0] = w->LeftEdge; g->geo[1] = w->TopEdge;
    g->geo[2] = iw; g->geo[3] = ih;
    g->have_geo = BC_TRUE;
}

/* Open the main window (or bring it to front): at its last or saved
 * place, else right under the button, wide enough for long names, and
 * always clamped onto the current screen. */
/* is the main window open? (the commodity searches again while it is) */
bc_bool bc_gui_main_open(bc_gui *g) { return g && g->main.w != NULL; }

void bc_gui_popup(bc_gui *g)
{
    WORD iw, ih, mw, mh, l, t;
    if (g->main.w) { WindowToFront(g->main.w); ActivateWindow(g->main.w); return; }
    if (g->info.state == BC_ENG_IDLE) { /* idle: search afresh, receivers come and go */
        memset(&g->pending, 0, sizeof g->pending);
        g->pending.act = BC_ACT_SEARCH;
        g->have_pending = BC_TRUE;
    }
    main_min(g, &mw, &mh);
    if (!g->have_geo && g->info.window) {
        int v[4];
        if (sscanf(g->info.window, "%d %d %d %d", &v[0], &v[1], &v[2], &v[3]) == 4) {
            g->geo[0] = (WORD)v[0]; g->geo[1] = (WORD)v[1]; g->geo[2] = (WORD)v[2]; g->geo[3] = (WORD)v[3];
            g->have_geo = BC_TRUE;
        }
    }
    if (g->have_geo) {
        l = g->geo[0]; t = g->geo[1]; iw = g->geo[2]; ih = g->geo[3];
    } else {                            /* under the button, wide enough for long Mac names */
        iw = (WORD)(4 * button_w(g) + 3 * 6 + 8);
        if (iw < tlen(g, "MacBook-Pro-of-Someone (Office)  Mac, paired") + 40)
            iw = (WORD)(tlen(g, "MacBook-Pro-of-Someone (Office)  Mac, paired") + 40);
        ih = (WORD)(mh + 3 * (g->fh + 2));
        l = (WORD)(g->bx + g->bw - iw - 16);
        t = (WORD)(g->scr->BarHeight + 1);
    }
    if (iw < mw) iw = mw;
    if (ih < mh) ih = mh;
    if (iw > g->scr->Width - 20) iw = (WORD)(g->scr->Width - 20);
    if (ih > g->scr->Height - g->scr->BarHeight - 30) ih = (WORD)(g->scr->Height - g->scr->BarHeight - 30);
    /* a saved place from a larger screen mode: keep the window on this screen */
    if (l + iw + 30 > g->scr->Width) l = (WORD)(g->scr->Width - iw - 30);
    if (t + ih + 40 > g->scr->Height) t = (WORD)(g->scr->Height - ih - 40);
    if (l < 0) l = 0;
    if (t < g->scr->BarHeight + 1) t = (WORD)(g->scr->BarHeight + 1);
    layout_main(g, iw, ih, 0);
    if (!g->main.glist) return;         /* no memory for the gadgets */
    make_menus(g);
    g->main.w = OpenWindowTags(NULL,
        WA_PubScreen, (ULONG)g->scr,
        WA_Left, l, WA_Top, t,
        WA_InnerWidth, iw, WA_InnerHeight, ih,
        WA_Title, (ULONG)bc_str(MSG_POPUP_TITLE),
        WA_Gadgets, (ULONG)g->main.glist,
        WA_DragBar, TRUE, WA_DepthGadget, TRUE, WA_CloseGadget, TRUE, WA_SizeGadget, TRUE,
        WA_SizeBBottom, TRUE, WA_Activate, TRUE, WA_NewLookMenus, TRUE, WA_SmartRefresh, TRUE,
        WA_MinWidth, mw + g->scr->WBorLeft + g->scr->WBorRight + 18,
        WA_MinHeight, mh + g->scr->WBorTop + g->fh + 1 + 12,
        WA_MaxWidth, ~0UL, WA_MaxHeight, ~0UL,
        WA_IDCMP, LISTVIEWIDCMP | SLIDERIDCMP | BUTTONIDCMP | CHECKBOXIDCMP | IDCMP_NEWSIZE |
                  IDCMP_MENUPICK | IDCMP_CHANGEWINDOW | IDCMP_CLOSEWINDOW | IDCMP_REFRESHWINDOW |
                  IDCMP_VANILLAKEY | IDCMP_RAWKEY,
        TAG_DONE);
    if (!g->main.w) { close_win(&g->main); return; }
    GT_RefreshWindow(g->main.w, NULL);
    if (g->menus) SetMenuStrip(g->main.w, g->menus);
    g->menu_sig = 0;
    update_menus(g);
    g->geo[0] = g->main.w->LeftEdge; g->geo[1] = g->main.w->TopEdge;
    inner_size(g->main.w, &g->geo[2], &g->geo[3]);
    g->have_geo = BC_TRUE;
    draw_button(g, BC_TRUE);
}

/* close the main window, remembering where it was, and pop the button out */
static void close_main(bc_gui *g)
{
    if (!g->main.w) return;
    g->geo[0] = g->main.w->LeftEdge; g->geo[1] = g->main.w->TopEdge;
    inner_size(g->main.w, &g->geo[2], &g->geo[3]);
    ClearMenuStrip(g->main.w);
    close_win(&g->main);
    draw_button(g, BC_FALSE);
}

/* Connect needs a selection, Disconnect a stream */
static void update_buttons(bc_gui *g)
{
    if (!g->main.w) return;
    if (g->g_btn[0])
        GT_SetGadgetAttrs(g->g_btn[0], g->main.w, NULL, GA_Disabled, g->sel < 0, TAG_DONE);
    if (g->g_btn[1])
        GT_SetGadgetAttrs(g->g_btn[1], g->main.w, NULL, GA_Disabled, !busy(g->info.state), TAG_DONE);
}

/* bring the main window up to date: a full relayout only when the set of
 * gadgets changes, else just poke the gadgets in place */
static void refresh_main(bc_gui *g, bc_bool layout, bc_bool list_changed)
{
    if (!g->main.w) return;
    if (layout) {                       /* the mirror box, or the narrow window's first button */
        relayout_main(g);
    } else {                            /* the list, the volume and the status in place */
        if (list_changed) {             /* redraw the list only when it changed (no flicker each second) */
            GT_SetGadgetAttrs(g->g_list, g->main.w, NULL, GTLV_Labels, ~0UL, TAG_DONE);
            build_items(g);
            GT_SetGadgetAttrs(g->g_list, g->main.w, NULL, GTLV_Labels, (ULONG)&g->items,
                              GTLV_Selected, (ULONG)(LONG)g->sel, TAG_DONE);
        }
        GT_SetGadgetAttrs(g->g_volume, g->main.w, NULL, GTSL_Level, g->info.volume, TAG_DONE);
        update_buttons(g);
        status_text(g);
        GT_SetGadgetAttrs(g->g_status, g->main.w, NULL, GTTX_Text, (ULONG)g->status, TAG_DONE);
    }
    update_menus(g);
}

/* ------------------------------------------------------------ requesters */

/* The code requester: a framed head with the ball, the receiver's name in
 * bold and the hint; a field four digits wide in the middle, which pairs by
 * itself once four digits are in; Pair and Cancel of equal width. Every size
 * comes from the screen font. */
static void draw_pin_head(bc_gui *g)
{
    struct RastPort *rp;
    struct TextFont *f;
    glyph_ctx k;
    WORD l, t, gx, tx;
    UWORD *pens = g->dri->dri_Pens;
    int gh = 3 * g->fh;
    if (!g->pin.w) return;
    rp = g->pin.w->RPort;
    l = (WORD)(g->pin.w->BorderLeft + 4);
    t = (WORD)(g->pin.w->BorderTop + 4);
    DrawBevelBox(rp, l, t, g->pin_hw, g->pin_hh, GT_VisualInfo, (ULONG)g->vi, GTBB_Recessed, TRUE, TAG_DONE);
    k.rp = rp;
    ball_inks(g, &k, pens[BACKGROUNDPEN], pens[TEXTPEN],
              ink(g->pen_orange, pens[BACKGROUNDPEN], ink(pens[FILLPEN], pens[BACKGROUNDPEN], pens[TEXTPEN])));
    gx = (WORD)(l + 8);
    bc_glyph_ball(gx, t + (g->pin_hh - gh) / 2, gh, g->ax, 2, glyph_fill, &k);
    tx = (WORD)(gx + bc_glyph_width(gh, g->ax) + 8);
    f = OpenFont(g->ta);
    if (f) SetFont(rp, f);
    SetAPen(rp, pens[TEXTPEN]);
    SetDrMd(rp, JAM1);
    SetSoftStyle(rp, FSF_BOLD, AskSoftStyle(rp));
    Move(rp, tx, (WORD)(t + 6 + rp->TxBaseline));
    Text(rp, (STRPTR)g->pin_for, (UWORD)strlen(g->pin_for));
    SetSoftStyle(rp, FS_NORMAL, AskSoftStyle(rp));
    Move(rp, tx, (WORD)(t + 6 + g->fh + 3 + rp->TxBaseline));
    Text(rp, (STRPTR)g->pin_hint[0], (UWORD)strlen(g->pin_hint[0]));
    Move(rp, tx, (WORD)(t + 6 + 2 * (g->fh + 3) + rp->TxBaseline));
    Text(rp, (STRPTR)g->pin_hint[1], (UWORD)strlen(g->pin_hint[1]));
    SetAPen(rp, pens[SHADOWPEN] != pens[BACKGROUNDPEN] ? pens[SHADOWPEN] : pens[TEXTPEN]);
    Move(rp, tx, (WORD)(t + 6 + 3 * (g->fh + 3) + rp->TxBaseline));
    Text(rp, (STRPTR)bc_str(MSG_PIN_SOON), (UWORD)strlen(bc_str(MSG_PIN_SOON)));
    if (f) CloseFont(f);
}

/* Esc in the code field ends the field with code 27, so it cancels at once
 * (by default Intuition only leaves the field and a second Esc is needed). */
static struct Hook pin_edit_hook;

static ULONG pin_edit(BC_ASM(a0, struct Hook *h), BC_ASM(a2, struct SGWork *sgw), BC_ASM(a1, ULONG *msg))
{
    (void)h;
    if (*msg != SGH_KEY) return 0;
    if (sgw->IEvent && sgw->IEvent->ie_Code == 0x45) {       /* raw key Esc */
        sgw->Actions = (sgw->Actions & ~SGA_USE) | SGA_END;
        sgw->Code = 27;
    }
    return ~0UL;
}

/* build and open the code requester: the hint split out of the catalog
 * text, every width measured in the screen font */
void bc_gui_ask_pin(bc_gui *g, const char *receiver)
{
    struct NewGadget ng;
    struct Gadget *gad;
    char text[200], *nl, *q;
    WORD w, top, tw, fw, bw, gw;
    int gh = 3 * g->fh;
    close_win(&g->pin);
    strncpy(g->pin_for, receiver ? receiver : "", sizeof g->pin_for - 1);
    /* the hint without the name: the catalog text is '"%s" shows ...\n...' */
    sprintf(text, bc_str(MSG_PIN_TEXT), g->pin_for);
    q = strstr(text, g->pin_for);
    if (q && g->pin_for[0]) {
        q += strlen(g->pin_for);
        if (*q == '"') q++;
        while (*q == ' ') q++;
    } else q = text;
    nl = strchr(q, '\n');
    if (nl) *nl = 0;
    strncpy(g->pin_hint[0], q, sizeof g->pin_hint[0] - 1);
    strncpy(g->pin_hint[1], nl ? nl + 1 : "", sizeof g->pin_hint[1] - 1);
    gw = (WORD)bc_glyph_width(gh, g->ax);
    tw = tlen(g, g->pin_for);
    if (tlen(g, g->pin_hint[0]) > tw) tw = tlen(g, g->pin_hint[0]);
    if (tlen(g, g->pin_hint[1]) > tw) tw = tlen(g, g->pin_hint[1]);
    if (tlen(g, bc_str(MSG_PIN_SOON)) > tw) tw = tlen(g, bc_str(MSG_PIN_SOON));
    w = (WORD)(8 + gw + 8 + tw + 12);
    bw = tlen(g, bc_str(MSG_PAIR));
    if (tlen(g, bc_str(MSG_CANCEL)) > bw) bw = tlen(g, bc_str(MSG_CANCEL));
    bw = (WORD)(bw + 32);
    if (w < 2 * bw + 40) w = (WORD)(2 * bw + 40);
    if (w < 240) w = 240;
    g->pin_hw = w;
    g->pin_hh = (WORD)(12 + 4 * g->fh + 9);
    if (g->pin_hh < gh + 8) g->pin_hh = (WORD)(gh + 8);
    gad = CreateContext(&g->pin.glist);
    top = (WORD)(g->pin_hh + 12);
    fw = (WORD)(tlen(g, "0000") + 24);
    ng_init(g, &ng, (WORD)((w - fw) / 2 + 4), top, fw, (WORD)(g->fh + 6), bc_str(MSG_PIN_LABEL), G_PIN, PLACETEXT_LEFT);
    pin_edit_hook.h_Entry = (HOOKFUNC)pin_edit;
    g->g_pin = gad = CreateGadget(STRING_KIND, gad, &ng, GTST_MaxChars, 4, GTST_EditHook, (ULONG)&pin_edit_hook,
                                  STRINGA_Justification, GACT_STRINGCENTER, TAG_DONE);
    top = (WORD)(top + g->fh + 16);
    ng_init(g, &ng, 4, top, bw, (WORD)(g->fh + 6), bc_str(MSG_PAIR), G_PAIR, PLACETEXT_IN);
    gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
    ng_init(g, &ng, (WORD)(w + 4 - bw), top, bw, (WORD)(g->fh + 6), bc_str(MSG_CANCEL), G_CANCEL, PLACETEXT_IN);
    gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
    if (!gad) { close_win(&g->pin); return; }
    if (open_win(g, &g->pin, (WORD)((g->scr->Width - w) / 2), (WORD)(g->scr->Height / 3), (WORD)(w + 8),
                 (WORD)(top + g->fh + 10), bc_str(MSG_POPUP_TITLE), STRINGIDCMP | BUTTONIDCMP | IDCMP_INTUITICKS)) {
        draw_pin_head(g);
        ActivateGadget(g->g_pin, g->pin.w, NULL);
    }
}

void bc_gui_close_pin(bc_gui *g) { close_win(&g->pin); }

/* Exchange's Hide: every window that is only to look at or to set up goes
 * (the code requester and the pairing bar stay while a connection waits). */
void bc_gui_hide(bc_gui *g)
{
    close_main(g);
    close_win(&g->about);
    close_win(&g->set);
    close_win(&g->snd);
    close_win(&g->addr);
}

/* Four digits typed: the code is complete. */
static bc_bool pin_complete(bc_gui *g)
{
    const char *b;
    int i;
    if (!g->g_pin) return BC_FALSE;
    b = gadget_text(g->g_pin);
    for (i = 0; i < 4; i++)
        if (b[i] < '0' || b[i] > '9') return BC_FALSE;
    return b[4] == 0;
}

/* the pairing progress bar: a recessed box, filled to pair_pct percent */
static void draw_bar(bc_gui *g)
{
    struct RastPort *rp;
    WORD l, t, w, h;
    if (!g->pairing.w) return;
    rp = g->pairing.w->RPort;
    l = (WORD)(g->pairing.w->BorderLeft + 4);
    t = (WORD)(g->pairing.w->BorderTop + 8 + g->fh);
    w = (WORD)(g->pairing.w->Width - g->pairing.w->BorderLeft - g->pairing.w->BorderRight - 8);
    h = (WORD)(g->fh + 2);
    DrawBevelBox(rp, l, t, w, h, GT_VisualInfo, (ULONG)g->vi, GTBB_Recessed, TRUE, TAG_DONE);
    SetAPen(rp, g->dri->dri_Pens[FILLPEN]);
    if (g->pair_pct > 0)
        RectFill(rp, (WORD)(l + 2), (WORD)(t + 1), (WORD)(l + 2 + (w - 4) * g->pair_pct / 100), (WORD)(t + h - 2));
}

/* the pairing window: opened on the first call, later calls only move the
 * bar, percent < 0 closes it */
void bc_gui_pairing(bc_gui *g, const char *receiver, int percent)
{
    struct NewGadget ng;
    struct Gadget *gad;
    WORD w = 40 * 8, top;
    if (percent < 0) { close_win(&g->pairing); return; }
    g->pair_pct = percent;
    if (g->pairing.w) { draw_bar(g); return; }
    sprintf(g->pair_text, bc_str(MSG_PAIRING_TEXT), receiver ? receiver : "");
    if (tlen(g, g->pair_text) + 16 > w) w = (WORD)(tlen(g, g->pair_text) + 16);
    gad = CreateContext(&g->pairing.glist);
    ng_init(g, &ng, 4, 4, w, (WORD)(g->fh + 2), NULL, 0, 0);
    g->g_p_text = gad = CreateGadget(TEXT_KIND, gad, &ng, GTTX_Text, (ULONG)g->pair_text, TAG_DONE);
    top = (WORD)(16 + 2 * g->fh);
    ng_init(g, &ng, (WORD)(w - tlen(g, bc_str(MSG_CANCEL)) - 24), top, (WORD)(tlen(g, bc_str(MSG_CANCEL)) + 24),
            (WORD)(g->fh + 6), bc_str(MSG_CANCEL), G_P_CANCEL, PLACETEXT_IN);
    gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
    if (!gad) { close_win(&g->pairing); return; }
    open_win(g, &g->pairing, (WORD)((g->scr->Width - w) / 2), (WORD)(g->scr->Height / 3), (WORD)(w + 8),
             (WORD)(top + g->fh + 10), bc_str(MSG_POPUP_TITLE), BUTTONIDCMP);
    draw_bar(g);
}

/* Add a receiver: name, address (":port" optional), kind; Automatic finds
 * out port and pairing by itself. */
static void open_address(bc_gui *g)
{
    struct NewGadget ng;
    struct Gadget *gad;
    WORD lw, w = 40 * 8, top = 4, bw;
    const char *lab[3];
    if (g->addr.w) { WindowToFront(g->addr.w); return; }
    lab[0] = bc_str(MSG_ADDR_NAME); lab[1] = bc_str(MSG_ADDR_ADDRESS); lab[2] = bc_str(MSG_ADDR_KIND);
    lw = (WORD)(maxlen(g, lab, 3) + 12);
    g->kind_labels[0] = bc_str(MSG_KIND_AUTO); g->kind_labels[1] = bc_str(MSG_KIND_CHOICE_ATV);
    g->kind_labels[2] = bc_str(MSG_KIND_CHOICE_AP1); g->kind_labels[3] = bc_str(MSG_KIND_CHOICE_AP1PW);
    g->kind_labels[4] = "Google Cast";  /* a name, the same in every language */
    g->kind_labels[5] = NULL;
    if (tlen(g, bc_str(MSG_ADDR_HINT)) + lw + 8 > w) w = (WORD)(tlen(g, bc_str(MSG_ADDR_HINT)) + lw + 8);
    gad = CreateContext(&g->addr.glist);
    ng_init(g, &ng, lw, top, (WORD)(w - lw), (WORD)(g->fh + 6), lab[0], G_A_NAME, PLACETEXT_LEFT);
    g->g_a_name = gad = CreateGadget(STRING_KIND, gad, &ng, GTST_MaxChars, 40, TAG_DONE);
    top = (WORD)(top + g->fh + 10);
    ng_init(g, &ng, lw, top, (WORD)(w - lw), (WORD)(g->fh + 6), lab[1], G_A_ADDR, PLACETEXT_LEFT);
    g->g_a_addr = gad = CreateGadget(STRING_KIND, gad, &ng, GTST_MaxChars, 60, TAG_DONE);
    top = (WORD)(top + g->fh + 10);
    ng_init(g, &ng, lw, top, (WORD)(w - lw), (WORD)(g->fh + 6), lab[2], G_A_KIND, PLACETEXT_LEFT);
    g->g_a_kind = gad = CreateGadget(CYCLE_KIND, gad, &ng, GTCY_Labels, (ULONG)g->kind_labels, TAG_DONE);
    top = (WORD)(top + g->fh + 10);
    ng_init(g, &ng, lw, top, (WORD)(w - lw), (WORD)(g->fh + 2), NULL, 0, 0);
    gad = CreateGadget(TEXT_KIND, gad, &ng, GTTX_Text, (ULONG)bc_str(MSG_ADDR_HINT), TAG_DONE);
    top = (WORD)(top + g->fh + 12);
    bw = (WORD)((tlen(g, bc_str(MSG_SAVE)) > tlen(g, bc_str(MSG_CANCEL)) ? tlen(g, bc_str(MSG_SAVE)) : tlen(g, bc_str(MSG_CANCEL))) + 28);
    ng_init(g, &ng, 4, top, bw, (WORD)(g->fh + 6), bc_str(MSG_SAVE), G_A_SAVE, PLACETEXT_IN);
    gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
    ng_init(g, &ng, (WORD)(w - bw), top, bw, (WORD)(g->fh + 6), bc_str(MSG_CANCEL), G_A_CANCEL, PLACETEXT_IN);
    gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
    if (!gad) { close_win(&g->addr); return; }
    if (open_win(g, &g->addr, (WORD)((g->scr->Width - w) / 2), (WORD)(g->scr->Height / 4), (WORD)(w + 8),
                 (WORD)(top + g->fh + 10), bc_str(MSG_ADDR_TITLE), STRINGIDCMP | CYCLEIDCMP | BUTTONIDCMP))
        ActivateGadget(g->g_a_name, g->addr.w, NULL);
}

/* The error requester is not modal: the commodity keeps running while it is
 * open; bc_gui_handle closes it when it is answered. */
static void close_error(bc_gui *g)
{
    if (g->err_w) { FreeSysRequest(g->err_w); g->err_w = NULL; }
}

/* one error requester at a time (a new one replaces the old); a timeout
 * gets an extra hint line */
static void error_req(bc_gui *g, int msg_id, const char *detail, bc_bool retry)
{
    struct EasyStruct es;
    close_error(g);
    es.es_StructSize = sizeof es;
    es.es_Flags = 0;
    es.es_Title = (STRPTR)bc_str(MSG_POPUP_TITLE);
    es.es_TextFormat = (STRPTR)(msg_id == MSG_ERR_TIMEOUT ? "%s\n%s\n\n%s" : "%s\n%s");
    es.es_GadgetFormat = (STRPTR)bc_str(retry ? MSG_RETRY_OK : MSG_OK);
    g->err_retry = retry;
    g->err_w = BuildEasyRequest(g->main.w, &es, 0, (ULONG)bc_str(msg_id), (ULONG)(detail ? detail : ""),
                                (ULONG)bc_str(MSG_ERR_TIMEOUT_HINT));
    if (g->err_w == (struct Window *)1) g->err_w = NULL;     /* no window could be opened */
}

void bc_gui_error(bc_gui *g, int msg_id, const char *detail) { error_req(g, msg_id, detail, BC_FALSE); }
void bc_gui_error_retry(bc_gui *g, int msg_id, const char *detail) { error_req(g, msg_id, detail, BC_TRUE); }

/* ------------------------------------------------------------ settings */

/* The AHI mode names of units 0..3 are asked in a helper process
 * (bc_offload): ahi.device asks the driver, and a driver may put up a
 * requester right there ("AmiGUS.audio: Error 257" while ProTracker holds
 * the card). On the main task that would stop the stream until someone
 * clicks. Until the answer is in, the cycle shows plain "Unit n". */
static int ahi_n;                       /* the modes found */
static ULONG ahi_mode[MAX_MODES];
static char ahi_name[MAX_MODES][40];

/* one mode file (FORM AHIM): each AUDM chunk is a tag list, the name an
 * offset into the chunk; stereo modes only, BoingCast's own left out */
static void modes_from_file(const UBYTE *b, LONG n)
{
    LONG p = 12;
    if (n < 12 || memcmp(b, "FORM", 4) || memcmp(b + 8, "AHIM", 4)) return;
    while (p + 8 <= n && ahi_n < MAX_MODES) {
        ULONG len = ((ULONG)b[p + 4] << 24) | ((ULONG)b[p + 5] << 16) | ((ULONG)b[p + 6] << 8) | b[p + 7];
        if (len > (ULONG)(n - p - 8)) break;
        if (!memcmp(b + p, "AUDM", 4)) {
            const UBYTE *c = b + p + 8;
            ULONG k, id = 0, name = 0;
            bc_bool stereo = BC_FALSE;
            for (k = 0; k + 8 <= len; k += 8) {
                ULONG tag = ((ULONG)c[k] << 24) | ((ULONG)c[k + 1] << 16) | ((ULONG)c[k + 2] << 8) | c[k + 3];
                ULONG val = ((ULONG)c[k + 4] << 24) | ((ULONG)c[k + 5] << 16) | ((ULONG)c[k + 6] << 8) | c[k + 7];
                if (tag == TAG_DONE) break;
                if (tag == AHIDB_AudioID) id = val;
                else if (tag == AHIDB_Name) name = val;
                else if ((tag == AHIDB_Stereo || tag == AHIDB_Panning) && val) stereo = BC_TRUE;
            }
            if (id && stereo && (id & 0xFFFF0000UL) != 0x0B0C0000UL) {   /* ours: round and round */
                char *d = ahi_name[ahi_n];
                ULONG q = 0;
                if (name && name < len)
                    while (q < sizeof ahi_name[0] - 1 && name + q < len && c[name + q]) { d[q] = (char)c[name + q]; q++; }
                d[q] = 0;
                if (!q) sprintf(d, "AHI 0x%08lx", (unsigned long)id);
                ahi_mode[ahi_n++] = id;
            }
        }
        p += 8 + (LONG)((len + 1) & ~1UL);
    }
}

/* Every stereo mode AHI knows, from its mode files in DEVS:AudioModes. Read
 * as files, not asked from AHI: asking loads each mode's driver, which can
 * take seconds or put up a requester (the AmiGUS driver while the card is
 * in use), and a list is all we need. */
static void modes_read(void)
{
    static UBYTE buf[8192];
    BPTR dir = Lock((STRPTR)"DEVS:AudioModes", ACCESS_READ);
    struct FileInfoBlock *fib = (struct FileInfoBlock *)AllocDosObject(DOS_FIB, NULL);
    ahi_n = 0;
    if (dir && fib && Examine(dir, fib)) {
        BPTR old = CurrentDir(dir);
        while (ExNext(dir, fib) && ahi_n < MAX_MODES) {
            BPTR f;
            LONG n;
            if (fib->fib_DirEntryType > 0) continue;
            f = Open((STRPTR)fib->fib_FileName, MODE_OLDFILE);
            if (!f) continue;
            n = Read(f, buf, sizeof buf);
            Close(f);
            if (n > 0) modes_from_file(buf, n);
        }
        CurrentDir(old);
    }
    if (fib) FreeDosObject(DOS_FIB, fib);
    if (dir) UnLock(dir);
}

/* the list: Off, every mode, the AmiGUS and the ZZ9000AX directly, and an old unit setting */
static void unit_labels_fill(bc_gui *g)
{
    const bc_settings *st = &g->set_edit;
    int n = 0, i;
    bc_bool have = BC_FALSE;
    strcpy(g->unit_names[n], bc_str(MSG_SET_OFF));
    g->out_unit[n] = -1; g->out_mode[n++] = 0;
    for (i = 0; i < ahi_n && n < MAX_OUT - 4; i++) {
        strncpy(g->unit_names[n], ahi_name[i], 47);
        g->unit_names[n][47] = 0;
        g->out_unit[n] = BC_MIRROR_MODE; g->out_mode[n++] = ahi_mode[i];
        if (st->local_unit == BC_MIRROR_MODE && st->local_mode == ahi_mode[i]) have = BC_TRUE;
    }
    if (st->local_unit == BC_MIRROR_MODE && !have) {    /* chosen before, not (yet) asked */
        if (st->local_mode_name[0]) strcpy(g->unit_names[n], st->local_mode_name);
        else sprintf(g->unit_names[n], "AHI 0x%08lx", (unsigned long)st->local_mode);
        g->out_unit[n] = BC_MIRROR_MODE; g->out_mode[n++] = st->local_mode;
    }
    if (g->has_amigus) {
        strcpy(g->unit_names[n], bc_str(MSG_SET_AMIGUS));
        g->out_unit[n] = BC_MIRROR_AMIGUS; g->out_mode[n++] = 0;
    }
    if (g->has_zz9000) {
        strcpy(g->unit_names[n], bc_str(MSG_SET_ZZ9000));
        g->out_unit[n] = BC_MIRROR_ZZ9000; g->out_mode[n++] = 0;
    }
    if (st->local_unit >= 0 && st->local_unit <= 3) {   /* from settings before 1.0 */
        sprintf(g->unit_names[n], "%.38s %d", bc_str(MSG_AHI_UNIT), st->local_unit);
        g->out_unit[n] = st->local_unit; g->out_mode[n++] = 0;
    }
    for (i = 0; i < n; i++) g->unit_labels[i] = g->unit_names[i];
    g->unit_labels[n] = NULL;
    g->n_out = n;
}

/* the entry that matches a setting (Off when none does) */
static int out_index(bc_gui *g, int unit, ULONG mode)
{
    int i;
    for (i = 0; i < g->n_out; i++)
        if (g->out_unit[i] == unit && (unit != BC_MIRROR_MODE || g->out_mode[i] == mode)) return i;
    return 0;
}


/* The sound card list, once per session from AHI (in the background; until
 * the answer is in, the list holds what is chosen), and "AmiGUS, direct"
 * and "ZZ9000AX, direct" when that card is there (or already chosen). */
static void unit_names(bc_gui *g)
{
    modes_read();
    {   /* an AmiGUS card, played directly (or already chosen) */
        struct Library *ag = OpenLibrary((STRPTR)"amigus.library", 1);
        bc_bool card = ag && ag_FindCard(ag, NULL) != NULL;
        if (ag) CloseLibrary(ag);
        g->has_amigus = card || g->set_edit.local_unit == BC_MIRROR_AMIGUS;
    }
    g->has_zz9000 = bc_mirror_zz9000_present() || g->set_edit.local_unit == BC_MIRROR_ZZ9000;
    unit_labels_fill(g);
    g->timing_labels[0] = bc_str(MSG_SET_SYNC);
    g->timing_labels[1] = bc_str(MSG_SET_DIRECT);
    g->timing_labels[2] = NULL;
}

/* the fine-tuning slider counts in 10 ms steps; this shows them as ms */
static LONG fine_disp(struct Gadget *gad, LONG level)    /* WORD, passed as a long */
{
    (void)gad;
    return (LONG)(WORD)level * 10;
}

/* a group frame with its caption, drawn after the window opened */
typedef struct frame { WORD t, h; int cap; } frame;
static frame set_frames[2];

/* the settings window's three ridge frames, each caption on a background
 * patch cut into the top edge */
static void draw_set_frames(bc_gui *g)
{
    struct RastPort *rp;
    struct TextFont *f;
    int i;
    WORD l, w;
    if (!g->set.w) return;
    rp = g->set.w->RPort;
    l = (WORD)(g->set.w->BorderLeft + 4);
    w = (WORD)(g->set.w->Width - g->set.w->BorderLeft - g->set.w->BorderRight - 8);
    f = OpenFont(g->ta);
    if (f) SetFont(rp, f);
    for (i = 0; i < 2; i++) {
        WORD t = (WORD)(g->set.w->BorderTop + set_frames[i].t);
        const char *s = bc_str(set_frames[i].cap);
        DrawBevelBox(rp, l, t, w, set_frames[i].h, GT_VisualInfo, (ULONG)g->vi, GTBB_Recessed, TRUE,
                     GTBB_FrameType, BBFT_RIDGE, TAG_DONE);
        SetAPen(rp, g->dri->dri_Pens[BACKGROUNDPEN]);
        RectFill(rp, (WORD)(l + 8), (WORD)(t - g->fh / 2), (WORD)(l + 8 + tlen(g, s) + 8), (WORD)(t + g->fh / 2));
        SetAPen(rp, g->dri->dri_Pens[TEXTPEN]);     /* readable on four colours too */
        SetDrMd(rp, JAM1);
        Move(rp, (WORD)(l + 12), (WORD)(t - g->fh / 2 + rp->TxBaseline));
        Text(rp, (STRPTR)s, (UWORD)strlen(s));
    }
    if (f) CloseFont(f);
}

/* The settings window, three groups: start (auto-connect, button,
 * AppIcon, hotkey), "also play here" (card, timing, fine tuning) and
 * receivers (forget all pairings); then Save / Use / Cancel. It edits a
 * copy, set_edit, so Cancel can put everything back. */
void bc_gui_settings(bc_gui *g)
{
    struct NewGadget ng;
    struct Gadget *gad;
    const char *lab[5];
    WORD w = 46 * 8, lw, y, bw, i, row = (WORD)(g->fh + 8), levw;
    WORD pad = (WORD)(g->fh / 2 + 5);   /* from a frame to its first gadget: clear of the caption */
    if (g->set.w) { WindowToFront(g->set.w); return; }
    if (g->info.settings) g->set_edit = *g->info.settings;
    unit_names(g);
    lab[0] = bc_str(MSG_SET_HOTKEY); lab[1] = bc_str(MSG_SET_CARD); lab[2] = bc_str(MSG_SET_TIMING);
    lab[3] = bc_str(MSG_SET_FINE); lab[4] = bc_str(MSG_SET_WHEN);
    lw = (WORD)(maxlen(g, lab, 5) + 24);
    levw = (WORD)(tlen(g, "+1000 ms") + 8);
    {
        WORD need = (WORD)(lw + maxlen(g, g->unit_labels, g->n_out) + 60);
        if (lw + maxlen(g, g->timing_labels, 2) + 60 > need) need = (WORD)(lw + maxlen(g, g->timing_labels, 2) + 60);
        if (need > w) w = need;
        need = (WORD)(tlen(g, bc_str(MSG_SET_APPICON)) + 60);
        if (need > w) w = need;
    }
    gad = CreateContext(&g->set.glist);
    y = (WORD)(g->fh + 7);
    set_frames[0].t = (WORD)(y - pad); set_frames[0].cap = MSG_SET_START;
    {
        static const int caps[3] = { MSG_SET_AUTOCONNECT, MSG_SET_BUTTON, MSG_SET_APPICON };
        bc_bool on[3];
        on[0] = g->set_edit.autoconnect; on[1] = g->set_edit.button; on[2] = g->set_edit.appicon;
        for (i = 0; i < 3; i++) {
            ng_init(g, &ng, 16, y, 26, (WORD)(g->fh + 4), bc_str(caps[i]), (UWORD)(G_S_AUTO + i), PLACETEXT_RIGHT);
            g->g_s[i] = gad = CreateGadget(CHECKBOX_KIND, gad, &ng, GTCB_Checked, on[i], GTCB_Scaled, TRUE, TAG_DONE);
            y = (WORD)(y + row);
        }
    }
    ng_init(g, &ng, lw, y, (WORD)(w - lw - 12), (WORD)(g->fh + 6), lab[0], G_S_HOTKEY, PLACETEXT_LEFT);
    g->g_s[3] = gad = CreateGadget(STRING_KIND, gad, &ng, GTST_String, (ULONG)g->set_edit.hotkey, GTST_MaxChars, 39, TAG_DONE);
    y = (WORD)(y + row + 4);
    set_frames[0].h = (WORD)(y - set_frames[0].t);
    y = (WORD)(y + g->fh + 8);
    set_frames[1].t = (WORD)(y - pad); set_frames[1].cap = MSG_SET_LOCAL;
    ng_init(g, &ng, lw, y, (WORD)(w - lw - 12), (WORD)(g->fh + 6), lab[1], G_S_UNIT, PLACETEXT_LEFT);
    g->g_s[4] = gad = CreateGadget(CYCLE_KIND, gad, &ng, GTCY_Labels, (ULONG)g->unit_labels,
                                   GTCY_Active, out_index(g, g->set_edit.local_unit, g->set_edit.local_mode), TAG_DONE);
    y = (WORD)(y + row);
    g->when_labels[0] = bc_str(MSG_WHEN_ALWAYS); g->when_labels[1] = bc_str(MSG_WHEN_STREAM); g->when_labels[2] = NULL;
    ng_init(g, &ng, lw, y, (WORD)(w - lw - 12), (WORD)(g->fh + 6), lab[4], G_S_WHEN, PLACETEXT_LEFT);
    g->g_s[7] = gad = CreateGadget(CYCLE_KIND, gad, &ng, GTCY_Labels, (ULONG)g->when_labels,
                                   GTCY_Active, g->set_edit.local_always ? 0 : 1, TAG_DONE);
    y = (WORD)(y + row);
    ng_init(g, &ng, lw, y, (WORD)(w - lw - 12), (WORD)(g->fh + 6), lab[2], G_S_TIMING, PLACETEXT_LEFT);
    g->g_s[5] = gad = CreateGadget(CYCLE_KIND, gad, &ng, GTCY_Labels, (ULONG)g->timing_labels,
                                   GTCY_Active, g->set_edit.local_sync ? 0 : 1, TAG_DONE);
    y = (WORD)(y + row);
    ng_init(g, &ng, lw, y, (WORD)(w - lw - 12 - levw), (WORD)(g->fh + 4), lab[3], G_S_FINE, PLACETEXT_LEFT);
    g->g_s[6] = gad = CreateGadget(SLIDER_KIND, gad, &ng, GTSL_Min, BC_MIRROR_OFFSET_MIN / 10,
                                   GTSL_Max, BC_MIRROR_OFFSET_MAX / 10, GTSL_Level, g->set_edit.local_offset / 10,
                                   GTSL_MaxLevelLen, 8, GTSL_LevelFormat, (ULONG)"%ld ms",
                                   GTSL_LevelPlace, PLACETEXT_RIGHT, GTSL_DispFunc, (ULONG)fine_disp,
                                   GA_RelVerify, TRUE, GA_Immediate, TRUE, TAG_DONE);
    y = (WORD)(y + row + 4);
    set_frames[1].h = (WORD)(y - set_frames[1].t);
    y = (WORD)(y + 10);
    bw = (WORD)((w - 2 * 10) / 3);
    ng_init(g, &ng, 4, y, bw, (WORD)(g->fh + 6), bc_str(MSG_SAVE), G_S_SAVE, PLACETEXT_IN);
    gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
    ng_init(g, &ng, (WORD)(4 + bw + 10), y, bw, (WORD)(g->fh + 6), bc_str(MSG_USE), G_S_USE, PLACETEXT_IN);
    gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
    ng_init(g, &ng, (WORD)(4 + 2 * (bw + 10)), y, bw, (WORD)(g->fh + 6), bc_str(MSG_CANCEL), G_S_CANCEL, PLACETEXT_IN);
    gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
    if (!gad) { close_win(&g->set); return; }
    open_win(g, &g->set, (WORD)((g->scr->Width - w) / 2), (WORD)(g->scr->Height / 6), (WORD)(w + 8),
             (WORD)(y + g->fh + 10), bc_str(MSG_SET_TITLE),
             CHECKBOXIDCMP | STRINGIDCMP | CYCLEIDCMP | BUTTONIDCMP | SLIDERIDCMP);
    draw_set_frames(g);
}

/* what the settings gadgets show now, read back into s */
static void read_settings(bc_gui *g, bc_settings *s)
{
    ULONG v = 0;
    *s = g->set_edit;
    s->autoconnect = (g->g_s[0]->Flags & GFLG_SELECTED) != 0;
    s->button = (g->g_s[1]->Flags & GFLG_SELECTED) != 0;
    s->appicon = (g->g_s[2]->Flags & GFLG_SELECTED) != 0;
    strncpy(s->hotkey, gadget_text(g->g_s[3]), sizeof s->hotkey - 1);
    s->hotkey[sizeof s->hotkey - 1] = 0;
    GT_GetGadgetAttrs(g->g_s[4], g->set.w, NULL, GTCY_Active, (ULONG)&v, TAG_DONE);
    if (v < (ULONG)g->n_out) {
        s->local_unit = g->out_unit[v];
        if (s->local_unit == BC_MIRROR_MODE) {
            s->local_mode = g->out_mode[v];
            strncpy(s->local_mode_name, g->unit_names[v], sizeof s->local_mode_name - 1);
            s->local_mode_name[sizeof s->local_mode_name - 1] = 0;
        }
    }
    v = 0;
    GT_GetGadgetAttrs(g->g_s[5], g->set.w, NULL, GTCY_Active, (ULONG)&v, TAG_DONE);
    s->local_sync = v == 0;
    v = 0;
    GT_GetGadgetAttrs(g->g_s[7], g->set.w, NULL, GTCY_Active, (ULONG)&v, TAG_DONE);
    s->local_always = v == 0;
    {
        LONG lv = 0;
        GT_GetGadgetAttrs(g->g_s[6], g->set.w, NULL, GTSL_Level, (ULONG)&lv, TAG_DONE);
        s->local_offset = (int)lv * 10;
    }
}

/* ------------------------------------------------------------ about */

/* one About line (at most 79 chars); wider than the text column, it wraps
 * at the last space that fits and goes on recursively, same indent */
static void add_line(bc_gui *g, int *n, const char *text)
{
    char buf[80];
    int ind = 0;
    if (*n >= ABOUT_LINES) return;
    strncpy(buf, text, 79);
    buf[79] = 0;
    while (buf[ind] == ' ') ind++;      /* a wrapped line goes on at the same indent */
    if (ind > 8) ind = 8;               /* rest[] below has room for 8 + 78 */
    if (g->about_tw > 0 && tlen(g, buf) > g->about_tw) {   /* too long: wrap at the last space that fits */
        int cut = (int)strlen(buf);
        while (cut > 0) {
            while (cut > 0 && buf[cut] != ' ') cut--;
            if (cut <= ind) break;      /* only the indent left: no word fits, print as is */
            buf[cut] = 0;
            if (tlen(g, buf) <= g->about_tw) {
                char rest[8 + 78 + 1];
                strcpy(g->line_text[*n], buf);
                g->line_nodes[*n].ln_Name = g->line_text[*n];
                AddTail(&g->lines, &g->line_nodes[*n]);
                (*n)++;
                sprintf(rest, "%*s%.78s", ind, "", text + cut + 1);
                add_line(g, n, rest);
                return;
            }
            buf[cut] = ' ';
            cut--;
        }
    }
    strcpy(g->line_text[*n], buf);
    g->line_nodes[*n].ln_Name = g->line_text[*n];
    AddTail(&g->lines, &g->line_nodes[*n]);
    (*n)++;
}

/* a text of any length, broken at spaces into lines that fit */
static void add_para(bc_gui *g, int *n, const char *text)
{
    char buf[80];
    while (*text) {
        int len = (int)strlen(text), cut, best = 0;
        if (len > 79) len = 79;
        for (cut = 1; cut <= len; cut++) {      /* the longest run up to a space that fits */
            if (text[cut] != ' ' && text[cut] != 0) continue;
            memcpy(buf, text, (size_t)cut);
            buf[cut] = 0;
            if (g->about_tw > 0 && tlen(g, buf) > g->about_tw) break;
            best = cut;
        }
        if (!best) best = cut <= len ? cut : len;   /* one long word: as it is */
        memcpy(buf, text, (size_t)best);
        buf[best] = 0;
        add_line(g, n, buf);
        text += best;
        while (*text == ' ') text++;
    }
}

/* The About window's four pages: 0 credits and licences, 1 the Amiga
 * (Kickstart, CPU, memory, AHI, crypto kernels, mDNS), 2 the connection
 * and its counters, 3 keys and ARexx. */
static void about_lines(bc_gui *g)
{
    char t[120];
    int n = 0;
    struct Node *dev;
    NewList(&g->lines);
    switch (g->about_page) {
    case 0:
        add_line(g, &n, "(c) 2026 Andreas Wendorf (Akustikrausch), Apache License 2.0");
        add_line(g, &n, "github.com/akustikrausch/boingcast");
        sprintf(t, "%.30s paypal.me/akustikrausch", bc_str(MSG_ABOUT_DONATIONS));
        add_line(g, &n, t);
        add_line(g, &n, "");
        {                               /* "AirPlay engine:" and, on its own line, the project */
            const char *e = bc_str(MSG_AE_ENGINE), *p = strstr(e, "airplay2-sender-cpp");
            if (p && p > e && p - e < 60) {
                sprintf(t, "%.*s", (int)(p - e), e);
                while (t[0] && t[strlen(t) - 1] == ' ') t[strlen(t) - 1] = 0;
                add_line(g, &n, t);
                sprintf(t, "  %.70s", p);
                add_line(g, &n, t);
            } else add_line(g, &n, e);
        }
        add_line(g, &n, "  github.com/akustikrausch/airplay2-sender-cpp");
        {                               /* "Google Cast:" / "AmiGUS output:", then the source */
            static const int ids[2] = { MSG_AE_CAST, MSG_AE_AMIGUS };
            int k;
            for (k = 0; k < 2; k++) {
                const char *e = bc_str(ids[k]), *c = strchr(e, ':');
                if (c && c - e < 40) {
                    sprintf(t, "%.*s", (int)(c - e + 1), e);
                    add_line(g, &n, t);
                    while (*++c == ' ') ;
                    sprintf(t, "  %.70s", c);
                    add_line(g, &n, t);
                } else add_line(g, &n, e);
            }
        }
        add_line(g, &n, "");
        add_line(g, &n, bc_str(MSG_AE_THIRD));
        add_line(g, &n, "  pyatv (MIT), pair_ap (MIT),");
        add_line(g, &n, "  ed25519 (zlib), poly1305-donna");
        add_line(g, &n, "");
        {                               /* one paragraph, wrapped to the window */
            char para[250];
            sprintf(para, "%.80s %.80s %.80s", bc_str(MSG_AE_APPLE), bc_str(MSG_AE_APPLE2), bc_str(MSG_AE_GOOGLE));
            add_para(g, &n, para);
        }
        break;
    case 1:
        sprintf(t, "Kickstart %u.%u", (unsigned)SysBase->LibNode.lib_Version, (unsigned)SysBase->SoftVer);
        add_line(g, &n, t);
        {   /* AttnFlags, highest bit wins: 10 = 68080, 7/3/2/1/0 = 060/040/030/020/010,
             * bit 4 or 6 an FPU */
            UWORD f = SysBase->AttnFlags;
            const char *cpu = (f & (1U << 10)) ? "68080" : (f & (1U << 7)) ? "68060" : (f & (1U << 3)) ? "68040" :
                              (f & (1U << 2)) ? "68030" : (f & (1U << 1)) ? "68020" : (f & 1) ? "68010" : "68000";
            sprintf(t, "CPU %s%s", cpu, (f & (1U << 4)) || (f & (1U << 6)) ? " + FPU" : "");
            add_line(g, &n, t);
        }
        sprintf(t, "Chip %lu KB, Fast %lu KB", (unsigned long)(AvailMem(MEMF_CHIP) / 1024),
                (unsigned long)(AvailMem(MEMF_FAST) / 1024));
        add_line(g, &n, t);
        Forbid();                       /* the device list holds still while we look */
        dev = FindName(&SysBase->DeviceList, (STRPTR)"ahi.device");
        if (dev) sprintf(t, "AHI %u.%u", (unsigned)((struct Library *)dev)->lib_Version,
                         (unsigned)((struct Library *)dev)->lib_Revision);
        else strcpy(t, "AHI -");
        Permit();
        add_line(g, &n, t);
        add_line(g, &n, "Crypto:");
        {   /* "chacha=W poly=X curves=Y mont=Z" -> one line each */
            const char *k = g->info.kernels ? g->info.kernels : "";
            const char *names[4] = { "  ChaCha20: ", "  Poly1305: ", "  X25519/Ed25519: ", "  Montgomery: " };
            int i;
            for (i = 0; i < 4; i++) {
                const char *eq = strchr(k, '='), *sp;
                size_t l;
                if (!eq) break;
                sp = i < 3 ? strchr(eq, ' ') : NULL;   /* the last may hold spaces */
                l = sp ? (size_t)(sp - eq - 1) : strlen(eq + 1);
                strcpy(t, names[i]);
                strncat(t, eq + 1, l < 34 ? l : 34);
                add_line(g, &n, t);
                k = sp ? sp + 1 : "";
            }
        }
        sprintf(t, "mDNS: %s", g->info.how && g->info.how[0] ? g->info.how : "-");
        add_line(g, &n, t);
        break;
    case 2:
        status_text(g);
        add_line(g, &n, g->status);
        if (g->info.active >= 0 && g->info.active < g->info.count) {
            const bc_mdns_receiver *r = &g->info.list[g->info.active];
            char k[64];
            kind_text(g, g->info.active, k);
            sprintf(t, "%.30s, %.40s", r->model, k);
            add_line(g, &n, t);
            sprintf(t, "%lu.%lu.%lu.%lu:%u", (unsigned long)(r->ip >> 24), (unsigned long)((r->ip >> 16) & 255),
                    (unsigned long)((r->ip >> 8) & 255), (unsigned long)(r->ip & 255),
                    (unsigned)bc_mdns_receiver_port(r));
            add_line(g, &n, t);
        }
        sprintf(t, "Packets %lu, resent %lu, underruns %lu, not sent %lu", g->info.packets,
                g->info.retransmits, g->info.underruns, g->info.not_sent);
        add_line(g, &n, t);
        sprintf(t, "%s %d %%", bc_str(MSG_VOLUME), g->info.volume);
        add_line(g, &n, t);
        break;
    default:
        sprintf(t, "%s: %s", bc_str(MSG_SET_HOTKEY), g->info.hotkey ? g->info.hotkey : "ctrl alt b");
        add_line(g, &n, t);
        add_line(g, &n, bc_str(MSG_KEYS_WINDOW));
        add_line(g, &n, "");
        add_line(g, &n, "ARexx port BOINGCAST:");
        add_line(g, &n, "  LIST, CONNECT name|address, PLAY file.wav,");
        add_line(g, &n, "  PIN code, VOLUME [0..100], STOP, STATUS,");
        add_line(g, &n, "  TITLE [text], MIRROR [ON|OFF|DELAY ms],");
        add_line(g, &n, "  BASS [dB], TREBLE [dB], SOUND,");
        add_line(g, &n, "  INFO, VERSION, SHOW, SETTINGS,");
        add_line(g, &n, "  ABOUT [1-4], HELP [page], QUIT");
        break;
    }
    g->n_lines = n;
}

/* Text to the clipboard (unit 0) as IFF FTXT: FORM header and a CHRS chunk,
 * padded to an even length (the text buffer holds one byte more). */
static void copy_text(const char *text, size_t n)
{
    struct MsgPort *mp = CreateMsgPort();
    struct IOClipReq *io = mp ? (struct IOClipReq *)CreateIORequest(mp, sizeof *io) : NULL;
    if (!io || OpenDevice((STRPTR)"clipboard.device", 0, (struct IORequest *)io, 0)) goto out;
    {
        ULONG hdr[5];
        ULONG len = (ULONG)n, pad = len & 1;
        hdr[0] = 0x464F524DUL; hdr[1] = 12 + len + pad; hdr[2] = 0x46545854UL;   /* FORM, FTXT */
        hdr[3] = 0x43485253UL; hdr[4] = len;                                     /* CHRS */
        io->io_Offset = 0;
        io->io_ClipID = 0;
        io->io_Error = 0;
        io->io_Command = CMD_WRITE;
        io->io_Data = (STRPTR)hdr;
        io->io_Length = sizeof hdr;
        DoIO((struct IORequest *)io);
        io->io_Command = CMD_WRITE;
        io->io_Data = (STRPTR)text;
        io->io_Length = len + pad;
        DoIO((struct IORequest *)io);
        io->io_Command = CMD_UPDATE;
        DoIO((struct IORequest *)io);
    }
    CloseDevice((struct IORequest *)io);
out:
    if (io) DeleteIORequest((struct IORequest *)io);
    if (mp) DeleteMsgPort(mp);
}

/* The About window's four pages to the clipboard. */
static void copy_about(bc_gui *g)
{
    static char text[3200];
    size_t n = 0;
    int page, i, old = g->about_page;
    n = (size_t)sprintf(text, "BoingCast %s (%s, %s)\n%s\n\n", BC_VERSION, BC_DATE, BC_COMMIT, bc_str(MSG_AE_TAGLINE));
    for (page = 0; page < 4; page++) {
        g->about_page = page;
        about_lines(g);
        for (i = 0; i < g->n_lines; i++) {
            size_t l = strlen(g->line_text[i]);
            if (n + l + 2 >= sizeof text) break;
            memcpy(text + n, g->line_text[i], l);
            n += l;
            text[n++] = '\n';
        }
        if (n + 1 < sizeof text)        /* the blank line between pages, if it still fits */
            text[n++] = '\n';
    }
    g->about_page = old;
    about_lines(g);
    copy_text(text, n);
}

/* ------------------------------------------------------------ sound */

/* what the two sliders do, 31 Hz to 16 kHz from left to right, +-12 dB */
static void draw_curve(bc_gui *g)
{
    struct RastPort *rp;
    UWORD *pens = g->dri->dri_Pens;
    WORD l, t, w = g->snd_w, h = g->snd_h, i, mid, x, y;
    if (!g->snd.w) return;
    rp = g->snd.w->RPort;
    l = (WORD)(g->snd.w->BorderLeft + g->snd_l);
    t = (WORD)(g->snd.w->BorderTop + g->snd_t);
    mid = (WORD)(t + h / 2);
    DrawBevelBox(rp, l, t, w, h, GT_VisualInfo, (ULONG)g->vi, GTBB_Recessed, TRUE, TAG_DONE);
    SetDrMd(rp, JAM1);
    SetAPen(rp, pens[BACKGROUNDPEN]);
    RectFill(rp, (WORD)(l + 2), (WORD)(t + 1), (WORD)(l + w - 3), (WORD)(t + h - 2));
    SetAPen(rp, pens[SHADOWPEN]);
    SetDrPt(rp, 0x1111);                            /* 6 dB steps and 0 dB, dotted */
    for (i = -1; i <= 1; i++) {
        y = (WORD)(mid + i * (h - 4) / 4);
        Move(rp, (WORD)(l + 3), y);
        Draw(rp, (WORD)(l + w - 4), y);
    }
    SetDrPt(rp, 0xFFFF);
    SetAPen(rp, ink(g->pen_orange, pens[BACKGROUNDPEN], ink(pens[FILLPEN], pens[BACKGROUNDPEN], pens[TEXTPEN])));
    for (i = 0; i <= 32; i++) {
        x = (WORD)(l + 4 + (long)(w - 9) * i / 32);
        y = (WORD)(mid - (long)bc_tone_curve(g->info.bass, g->info.treble, i) * (h - 4) / 240);
        if (i == 0) Move(rp, x, y); else Draw(rp, x, y);
    }
    for (i = 0; i <= 32; i++) {                     /* two rows thick */
        x = (WORD)(l + 4 + (long)(w - 9) * i / 32);
        y = (WORD)(mid - (long)bc_tone_curve(g->info.bass, g->info.treble, i) * (h - 4) / 240 + 1);
        if (i == 0) Move(rp, x, y); else Draw(rp, x, y);
    }
}

/* the sliders to what is in force */
static void sound_levels(bc_gui *g)
{
    if (!g->snd.w) return;
    GT_SetGadgetAttrs(g->g_bass, g->snd.w, NULL, GTSL_Level, g->info.bass, TAG_DONE);
    GT_SetGadgetAttrs(g->g_treble, g->snd.w, NULL, GTSL_Level, g->info.treble, TAG_DONE);
}

/* Bass and treble, with their curve above; it stays open beside the player. */
void bc_gui_sound(bc_gui *g)
{
    struct NewGadget ng;
    struct Gadget *gad;
    const char *lab[3], *but[3];
    WORD w = 40 * 8, lw, levw, y, bw, row = (WORD)(g->fh + 8);
    if (g->snd.w) { WindowToFront(g->snd.w); return; }
    lab[0] = bc_str(MSG_BASS); lab[1] = bc_str(MSG_TREBLE); lab[2] = bc_str(MSG_SONG_TITLE);
    g->title_labels[0] = bc_str(MSG_TITLE_FILE); g->title_labels[1] = bc_str(MSG_TITLE_HIPPO);
    g->title_labels[2] = bc_str(MSG_SET_OFF); g->title_labels[3] = NULL;
    but[0] = bc_str(MSG_FLAT); but[1] = bc_str(MSG_WARM); but[2] = bc_str(MSG_CLOSE);
    lw = (WORD)(maxlen(g, lab, 3) + 16);
    levw = (WORD)(tlen(g, "+12 dB") + 8);
    if (lw + maxlen(g, g->title_labels, 3) + 50 > w) w = (WORD)(lw + maxlen(g, g->title_labels, 3) + 50);
    bw = (WORD)(maxlen(g, but, 3) + 20);
    if (3 * bw + 20 > w) w = (WORD)(3 * bw + 20);
    if (lw + levw + 160 > w) w = (WORD)(lw + levw + 160);
    g->snd_l = 4;
    g->snd_t = 4;
    g->snd_w = w;
    g->snd_h = (WORD)(g->ax >= 16 ? 5 * g->fh : 7 * g->fh);       /* tall pixels: fewer of them */
    gad = CreateContext(&g->snd.glist);
    y = (WORD)(g->snd_t + g->snd_h + 8);
    ng_init(g, &ng, lw, y, (WORD)(w - lw - levw), (WORD)(g->fh + 4), lab[0], G_T_BASS, PLACETEXT_LEFT);
    g->g_bass = gad = CreateGadget(SLIDER_KIND, gad, &ng, GTSL_Min, BC_TONE_BASS_MIN, GTSL_Max, BC_TONE_BASS_MAX,
                                   GTSL_Level, g->info.bass, GTSL_MaxLevelLen, 8, GTSL_LevelFormat, (ULONG)"%ld dB",
                                   GTSL_LevelPlace, PLACETEXT_RIGHT, GA_RelVerify, TRUE, GA_Immediate, TRUE, TAG_DONE);
    y = (WORD)(y + row);
    ng_init(g, &ng, lw, y, (WORD)(w - lw - levw), (WORD)(g->fh + 4), lab[1], G_T_TREBLE, PLACETEXT_LEFT);
    g->g_treble = gad = CreateGadget(SLIDER_KIND, gad, &ng, GTSL_Min, BC_TONE_TREBLE_MIN, GTSL_Max, BC_TONE_TREBLE_MAX,
                                     GTSL_Level, g->info.treble, GTSL_MaxLevelLen, 8, GTSL_LevelFormat, (ULONG)"%ld dB",
                                     GTSL_LevelPlace, PLACETEXT_RIGHT, GA_RelVerify, TRUE, GA_Immediate, TRUE, TAG_DONE);
    y = (WORD)(y + row);
    ng_init(g, &ng, lw, y, (WORD)(w - lw), (WORD)(g->fh + 6), lab[2], G_T_TITLES, PLACETEXT_LEFT);
    g->g_titles = gad = CreateGadget(CYCLE_KIND, gad, &ng, GTCY_Labels, (ULONG)g->title_labels,
                                     GTCY_Active, g->info.titles == 2 ? 1 : g->info.titles == 0 ? 2 : 0, TAG_DONE);
    y = (WORD)(y + row + 4);
    bw = (WORD)((w - 2 * 10) / 3);
    ng_init(g, &ng, 4, y, bw, (WORD)(g->fh + 6), but[0], G_T_FLAT, PLACETEXT_IN);
    gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
    ng_init(g, &ng, (WORD)(4 + bw + 10), y, bw, (WORD)(g->fh + 6), but[1], G_T_WARM, PLACETEXT_IN);
    gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
    ng_init(g, &ng, (WORD)(4 + 2 * (bw + 10)), y, bw, (WORD)(g->fh + 6), but[2], G_T_CLOSE, PLACETEXT_IN);
    gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
    if (!gad) { close_win(&g->snd); return; }
    if (open_win(g, &g->snd, (WORD)((g->scr->Width - w) / 2), (WORD)(g->scr->Height / 6), (WORD)(w + 8),
                 (WORD)(y + g->fh + 10), bc_str(MSG_SOUND_TITLE), BUTTONIDCMP | SLIDERIDCMP | CYCLEIDCMP))
        draw_curve(g);
}

/* ------------------------------------------------------------ donate */

#define DONATE_URL "https://paypal.me/akustikrausch"

/* openurl.library, if there is one: URL_OpenA(url, tags) */
BC_LVO2(30, ULONG, url_open, struct Library *, const char *, a0, APTR, a1);

/* in a helper process: a browser that starts may take its time */
static bc_gui *don_gui;                 /* who asked; NULL once that is gone */
static volatile bc_bool don_ok, don_busy;
static void donate_work(void *unused)
{
    struct Library *b = OpenLibrary((STRPTR)"openurl.library", 0);
    (void)unused;
    don_ok = BC_FALSE;
    if (b) {
        don_ok = url_open(b, DONATE_URL, NULL) != 0;
        CloseLibrary(b);
    }
}
static void donate_done(void *unused)
{
    (void)unused;
    don_busy = BC_FALSE;
    if (don_ok || !don_gui) return;
    copy_text(DONATE_URL, sizeof DONATE_URL - 1);
    bc_gui_error(don_gui, MSG_DONATE_COPIED, DONATE_URL);
}
static void donate_browse(bc_gui *g)
{
    if (don_busy) return;
    don_gui = g;
    don_busy = BC_TRUE;
    don_ok = BC_FALSE;
    if (!bc_offload_run(donate_work, donate_done, NULL)) donate_done(NULL);
}

/* the link, and what to do with it; not modal */
static void open_donate(bc_gui *g)
{
    struct EasyStruct es;
    if (g->don_w) { WindowToFront(g->don_w); return; }
    es.es_StructSize = sizeof es;
    es.es_Flags = 0;
    es.es_Title = (STRPTR)bc_str(MSG_POPUP_TITLE);
    es.es_TextFormat = (STRPTR)"%s\n\n%s";
    es.es_GadgetFormat = (STRPTR)bc_str(MSG_DONATE_BUTTONS);
    g->don_w = BuildEasyRequest(g->main.w, &es, 0, (ULONG)bc_str(MSG_DONATE_TEXT), (ULONG)DONATE_URL);
    if (g->don_w == (struct Window *)1) g->don_w = NULL;
}

/* the About header: the ball, the name and version in bold, the tagline */
static void draw_about_head(bc_gui *g)
{
    struct RastPort *rp;
    struct TextFont *f;
    glyph_ctx k;
    UWORD *pens = g->dri->dri_Pens;
    WORD l, t, gh = (WORD)(g->about_head - 12), tx;
    char title[80];
    if (!g->about.w) return;
    rp = g->about.w->RPort;
    l = (WORD)(g->about.w->BorderLeft + 8);
    t = (WORD)(g->about.w->BorderTop + 4);
    k.rp = rp;
    ball_inks(g, &k, pens[BACKGROUNDPEN], pens[TEXTPEN],
              ink(g->pen_orange, pens[BACKGROUNDPEN], ink(pens[FILLPEN], pens[BACKGROUNDPEN], pens[TEXTPEN])));
    bc_glyph_ball(l, t, gh, g->ax, 3, glyph_fill, &k);
    tx = (WORD)(l + bc_glyph_width(gh, g->ax) + 10);
    f = OpenFont(g->ta);
    if (f) SetFont(rp, f);
    SetDrMd(rp, JAM1);
    SetAPen(rp, pens[TEXTPEN]);
    sprintf(title, "BoingCast %s", BC_VERSION);
    SetSoftStyle(rp, FSF_BOLD, AskSoftStyle(rp));
    Move(rp, tx, (WORD)(t + 1 + rp->TxBaseline));
    Text(rp, (STRPTR)title, (UWORD)strlen(title));
    SetSoftStyle(rp, FS_NORMAL, AskSoftStyle(rp));
    Move(rp, tx, (WORD)(t + 1 + g->fh + 3 + rp->TxBaseline));
    Text(rp, (STRPTR)bc_str(MSG_AE_TAGLINE), (UWORD)strlen(bc_str(MSG_AE_TAGLINE)));
    sprintf(title, "%s, %s", BC_DATE, BC_COMMIT);
    SetAPen(rp, pens[SHADOWPEN] != pens[BACKGROUNDPEN] ? pens[SHADOWPEN] : pens[TEXTPEN]);
    Move(rp, tx, (WORD)(t + 1 + 2 * (g->fh + 3) + rp->TxBaseline));
    Text(rp, (STRPTR)title, (UWORD)strlen(title));
    if (f) CloseFont(f);
}

/* The About window: header, page radio buttons on the left, a read-only
 * list for the text. Every page is laid out once up front to find the
 * widest line and the longest page, so switching pages never resizes. */
static void open_about(bc_gui *g)
{
    struct NewGadget ng;
    struct Gadget *gad;
    WORD w = 40 * 8, lh, top, pw, i, bw;
    int page, keep = g->about_page, most = 6;
    static const int pmsg[4] = { MSG_PAGE_ABOUT, MSG_PAGE_AMIGA, MSG_PAGE_CONNECTION, MSG_PAGE_KEYS };
    if (g->about.w) { WindowToFront(g->about.w); return; }
    for (i = 0; i < 4; i++) g->page_labels[i] = bc_str(pmsg[i]);
    g->page_labels[4] = NULL;
    pw = (WORD)(maxlen(g, g->page_labels, 4) + 17 + 16);     /* radio button, gap, text */
    /* the text column: as wide as the screen allows, lines wrap beyond that */
    g->about_tw = (WORD)(g->scr->Width - 60 - pw - 8 - 40);
    if (g->about_tw > 64 * tlen(g, "n")) g->about_tw = (WORD)(64 * tlen(g, "n"));
    /* as wide as the longest line and as high as the longest page */
    for (page = 0; page < 4; page++) {
        int j;
        g->about_page = page;
        about_lines(g);
        for (j = 0; j < g->n_lines; j++) {
            WORD lw = (WORD)(tlen(g, g->line_text[j]) + 40);
            if (lw > w) w = lw;
        }
        if (j > most) most = j;
    }
    g->about_page = keep;
    if (most > 16) most = 16;
    lh = (WORD)(most * g->fh + 4);
    if (lh > g->scr->Height - 12 * g->fh) lh = (WORD)(g->scr->Height - 12 * g->fh);
    about_lines(g);
    g->about_head = (WORD)(3 * g->fh + 18);
    gad = CreateContext(&g->about.glist);
    top = (WORD)(g->about_head + 4);
    /* the pages as radio buttons: all four in view, no scroller */
    ng_init(g, &ng, 8, (WORD)(top + 2), 17, (WORD)(g->fh + 1), NULL, G_B_PAGES, PLACETEXT_RIGHT);
    g->g_b_pages = gad = CreateGadget(MX_KIND, gad, &ng, GTMX_Labels, (ULONG)g->page_labels,
                                      GTMX_Active, g->about_page, GTMX_Spacing, 4, GTMX_Scaled, TRUE, TAG_DONE);
    ng_init(g, &ng, (WORD)(4 + pw + 8), top, w, lh, NULL, G_B_TEXT, 0);
    g->g_b_text = gad = CreateGadget(LISTVIEW_KIND, gad, &ng, GTLV_Labels, (ULONG)&g->lines,
                                     GTLV_ReadOnly, TRUE, TAG_DONE);
    top = (WORD)(top + lh + 6);
    bw = (WORD)((tlen(g, bc_str(MSG_COPY)) > tlen(g, bc_str(MSG_CLOSE)) ? tlen(g, bc_str(MSG_COPY)) : tlen(g, bc_str(MSG_CLOSE))) + 28);
    ng_init(g, &ng, 4, top, bw, (WORD)(g->fh + 6), bc_str(MSG_COPY), G_B_COPY, PLACETEXT_IN);
    gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
    ng_init(g, &ng, (WORD)(4 + pw + 8 + w - bw), top, bw, (WORD)(g->fh + 6), bc_str(MSG_CLOSE), G_B_CLOSE, PLACETEXT_IN);
    gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
    if (!gad) { close_win(&g->about); return; }
    open_win(g, &g->about, (WORD)((g->scr->Width - pw - w) / 2), (WORD)(g->scr->Height / 8), (WORD)(pw + 8 + w + 8),
             (WORD)(top + g->fh + 10), bc_str(MSG_ABOUT_TITLE), LISTVIEWIDCMP | BUTTONIDCMP | MXIDCMP);
    draw_about_head(g);
}

/* the page's text again (detach the list, rebuild, attach) */
static void refresh_about(bc_gui *g)
{
    if (!g->about.w) return;
    GT_SetGadgetAttrs(g->g_b_text, g->about.w, NULL, GTLV_Labels, ~0UL, TAG_DONE);
    about_lines(g);
    GT_SetGadgetAttrs(g->g_b_text, g->about.w, NULL, GTLV_Labels, (ULONG)&g->lines, TAG_DONE);
}

/* switch page: radio buttons and text in step */
static void about_page(bc_gui *g, int page)
{
    g->about_page = page;
    if (g->about.w)
        GT_SetGadgetAttrs(g->g_b_pages, g->about.w, NULL, GTMX_Active, (ULONG)page, TAG_DONE);
    refresh_about(g);
}

void bc_gui_about(bc_gui *g, int page)
{
    if (page >= 0 && page < 4) g->about_page = page;
    open_about(g);
    about_page(g, g->about_page);
}

/* ------------------------------------------------------------ file requester */

/* ASL requesters are modal; the stream must keep running, so a small
 * process shows it and posts the path back. The main loop never misses a
 * beat while the user browses for a .wav. */
static bc_gui *g_asl;

/* the requester process: open asl.library, ask, build drawer + file, post
 * the answer back and end */
static void asl_proc(void)
{
    bc_gui *g = g_asl;
    struct FileRequester *fr;
    g->asl.ok = 0;
    AslBase = OpenLibrary((STRPTR)"asl.library", 37);
    if (AslBase) {
        fr = (struct FileRequester *)AllocAslRequestTags(ASL_FileRequest,
                 ASLFR_TitleText, (ULONG)bc_str(MSG_PLAY_TITLE), ASLFR_Screen, (ULONG)g->scr,
                 ASLFR_InitialWidth, g->scr->Width / 3 < 320 ? 320 : g->scr->Width / 3,
                 ASLFR_InitialHeight, g->scr->Height / 2,
                 ASLFR_InitialLeftEdge, (g->scr->Width - (g->scr->Width / 3 < 320 ? 320 : g->scr->Width / 3)) / 2,
                 ASLFR_InitialTopEdge, g->scr->Height / 4,
                 ASLFR_InitialPattern, (ULONG)"#?.wav", ASLFR_DoPatterns, TRUE, ASLFR_RejectIcons, TRUE, TAG_DONE);
        if (fr) {
            if (AslRequestTags(fr, TAG_DONE) && fr->fr_File[0]) {
                strncpy(g->asl.path, (const char *)fr->fr_Drawer, ASL_PATH - 1);
                g->asl.path[ASL_PATH - 1] = 0;
                if (AddPart((STRPTR)g->asl.path, fr->fr_File, ASL_PATH)) g->asl.ok = 1;
            }
            FreeAslRequest(fr);
        }
        CloseLibrary(AslBase);
    }
    Forbid();                                   /* no switch until we are gone: the
                                                 * main task sees the message only
                                                 * once this process has ended */
    PutMsg(g->asl_port, &g->asl.m);
}

/* start the requester process (one at a time) */
static void choose_file(bc_gui *g)
{
    struct Process *p;
    if (g->asl_busy || !g->asl_port) return;
    g_asl = g;
    memset(&g->asl, 0, sizeof g->asl);
    g->asl.m.mn_Length = sizeof g->asl;
    p = CreateNewProcTags(NP_Entry, (ULONG)asl_proc, NP_Name, (ULONG)"BoingCast file requester",
                          NP_StackSize, 8192, TAG_DONE);
    if (p) g->asl_busy = BC_TRUE;
}

/* the manual's full path: PROGDIR: would be the viewer's own drawer */
static void guide_path(char *path, int size)
{
    BPTR l = Lock((STRPTR)"PROGDIR:BoingCast.guide", ACCESS_READ);
    strcpy(path, "HELP:BoingCast.guide");
    if (l) {
        if (!NameFromLock(l, (STRPTR)path, size)) strcpy(path, "HELP:BoingCast.guide");
        UnLock(l);
    }
}

/* close the manual and drop amigaguide.library again */
static void help_close(bc_gui *g)
{
    if (g->help) {
        CloseAmigaGuide(g->help);
        g->help = NULL;
    }
    g->help_ready = BC_FALSE;
    if (AmigaGuideBase) {
        CloseLibrary(AmigaGuideBase);
        AmigaGuideBase = NULL;
    }
}

/* jump the open manual to help_node */
static void help_link(bc_gui *g)
{
    char cmd[40];
    sprintf(cmd, "LINK %s", g->help_node);
    SendAmigaGuideCmdA(g->help, (STRPTR)cmd, NULL);
}

/* The manual at a node, in AmigaGuide's own window (opened in the
 * background: bc_gui_handle follows its messages). Without
 * amigaguide.library, MultiView shows the manual from its start. */
void bc_gui_help(bc_gui *g, const char *node)
{
    strncpy(g->help_node, node && node[0] ? node : "Main", sizeof g->help_node - 1);
    g->help_node[sizeof g->help_node - 1] = 0;
    if (g->help) {
        if (g->help_ready) help_link(g);
        return;
    }
    guide_path(g->help_path, sizeof g->help_path);
    if (!AmigaGuideBase) AmigaGuideBase = OpenLibrary((STRPTR)"amigaguide.library", 34);
    if (AmigaGuideBase) {
        memset(&g->help_nag, 0, sizeof g->help_nag);
        g->help_nag.nag_Name = (STRPTR)g->help_path;
        g->help_nag.nag_Screen = g->scr;
        g->help_nag.nag_BaseName = (STRPTR)"BoingCast";
        g->help_nag.nag_ClientPort = (STRPTR)"BOINGCAST_HELP";
        g->help_nag.nag_Node = (STRPTR)g->help_node;
        g->help = OpenAmigaGuideAsyncA(&g->help_nag, NULL);
        if (g->help) return;
        help_close(g);
    }
    {
        BPTR nil = Open((STRPTR)"NIL:", MODE_NEWFILE);
        char cmd[260];
        sprintf(cmd, "Run >NIL: SYS:Utilities/MultiView \"%s\"", g->help_path);
        if (!nil) return;
        if (SystemTags((STRPTR)cmd,
                       SYS_Input, nil, SYS_Output, NULL, SYS_Asynch, TRUE, TAG_DONE) == -1)
            Close(nil);
    }
}

/* AmigaGuide's messages: ready for commands (then jump to the node asked
 * for), failed, or closed by the user */
static void help_poll(bc_gui *g)
{
    struct AmigaGuideMsg *m;
    bc_bool link = BC_FALSE, shut = BC_FALSE;
    if (!g->help) return;
    while ((m = GetAmigaGuideMsg(g->help)) != NULL) {
        if (m->agm_Type == ActiveToolID) {
            if (!g->help_ready) link = BC_TRUE;
            g->help_ready = BC_TRUE;
        } else if (m->agm_Type == ShutdownMsgID || (m->agm_Type == ToolStatusID && m->agm_Pri_Ret)) {
            shut = BC_TRUE;
        }
        ReplyAmigaGuideMsg(m);
    }
    if (shut) help_close(g);
    else if (link) help_link(g);
}

/* ------------------------------------------------------------ open/close */

/* Libraries, the public screen and its DrawInfo, the pixel aspect, the
 * four extra pens for the ball, then button, ports and the Tools menu
 * item. Pens that cannot be had come back -1 and fall back to DrawInfo. */
bc_gui *bc_gui_open(bc_bool button)
{
    bc_gui *g;
    GfxBase = (struct GfxBase *)OpenLibrary((STRPTR)"graphics.library", 39);
    GadToolsBase = OpenLibrary((STRPTR)"gadtools.library", 39);
    WorkbenchBase = OpenLibrary((STRPTR)"workbench.library", 37);
    if (!GfxBase || !GadToolsBase) return NULL;
    g = (bc_gui *)AllocVec(sizeof *g, MEMF_ANY | MEMF_CLEAR);
    if (!g) return NULL;
    g->sel = -1;
    g->info.active = -1;
    g->info.volume = 100;
    g->info.mirror = -1;
    g->scr = LockPubScreen(NULL);
    if (!g->scr) { FreeVec(g); return NULL; }
    g->dri = GetScreenDrawInfo(g->scr);
    g->vi = GetVisualInfo(g->scr, TAG_DONE);
    g->ta = g->scr->Font;
    g->fh = g->scr->Font ? g->scr->Font->ta_YSize : 8;
    /* The pixel aspect, so the ball stays round. dri_Resolution is not to
     * be trusted on RTG (a 1920x1080 screen there reported pixels a third
     * wider than tall), so it comes from the screen's shape instead: a
     * 16:9 or 16:10 screen has square pixels; otherwise assume a 4:3
     * display, which gives 640x256 its tall pixels (2:1) and 320x256 or
     * 640x512 square ones. In eighths: 8 square, 16 twice as tall. */
    {
        long w = g->scr->Width, h = g->scr->Height > 0 ? g->scr->Height : 1;
        long q = w * 100 / h;                       /* width/height x 100 */
        if (q >= 155 && q <= 195) g->ax = 8;        /* widescreen: RTG, square */
        else {
            g->ax = (int)((8L * w * 3 + 2 * h) / (4 * h));   /* rounded */
            g->ax = g->ax < 6 ? 4 : g->ax < 12 ? 8 : 16;     /* the usual three */
        }
    }
    g->pen_orange = ObtainBestPen(g->scr->ViewPort.ColorMap, 0xEEEEEEEEUL, 0x88888888UL, 0x24242424UL,
                                  OBP_Precision, PRECISION_GUI, OBP_FailIfBad, TRUE, TAG_DONE);
    g->pen_blue = ObtainBestPen(g->scr->ViewPort.ColorMap, 0x3C3C3C3CUL, 0x76767676UL, 0xD6D6D6D6UL,
                                OBP_Precision, PRECISION_GUI, OBP_FailIfBad, TRUE, TAG_DONE);
    g->pen_dim = ObtainBestPen(g->scr->ViewPort.ColorMap, 0x88888888UL, 0x88888888UL, 0x8C8C8C8CUL,
                               OBP_Precision, PRECISION_GUI, OBP_FailIfBad, TRUE, TAG_DONE);
    g->pen_red = ObtainBestPen(g->scr->ViewPort.ColorMap, 0xC8C8C8C8UL, 0x28282828UL, 0x28282828UL,
                               OBP_Precision, PRECISION_GUI, OBP_FailIfBad, TRUE, TAG_DONE);
    if (button) open_button(g);
    g->appport = CreateMsgPort();
    g->asl_port = CreateMsgPort();
    if (WorkbenchBase && g->appport)
        g->menu = AddAppMenuItem(0, 0, (STRPTR)bc_str(MSG_MENU_ITEM), g->appport, TAG_DONE);
    return g;
}

/* the AppIcon wears the program's own icon (or the default tool icon),
 * placed wherever Workbench finds room */
void bc_gui_appicon(bc_gui *g, bc_bool on)
{
    if (!on) {
        if (g->appicon) RemoveAppIcon(g->appicon);
        if (g->icon) FreeDiskObject(g->icon);
        g->appicon = NULL;
        g->icon = NULL;
        return;
    }
    if (g->appicon || !WorkbenchBase || !g->appport || !IconBase) return;
    g->icon = GetDiskObject((STRPTR)"PROGDIR:BoingCast");
    if (!g->icon) g->icon = GetDefDiskObject(WBTOOL);
    if (!g->icon) return;
    g->icon->do_CurrentX = (LONG)NO_ICON_POSITION;
    g->icon->do_CurrentY = (LONG)NO_ICON_POSITION;
    g->appicon = AddAppIcon(1, 0, (STRPTR)"BoingCast", g->appport, 0, g->icon, TAG_DONE);
}

void bc_gui_address(bc_gui *g)
{
    open_address(g);
}

/* every window and requester shut, the button stays (and pops out) */
void bc_gui_close_windows(bc_gui *g)
{
    close_main(g);
    close_win(&g->pin);
    close_win(&g->pairing);
    close_win(&g->addr);
    close_win(&g->about);
    close_win(&g->set);
    close_win(&g->snd);
    close_error(g);
    if (g->ask_w) { FreeSysRequest(g->ask_w); g->ask_w = NULL; }
    if (g->don_w) { FreeSysRequest(g->don_w); g->don_w = NULL; }
    draw_button(g, BC_FALSE);
}

/* lights out, all of it: windows, help, menus, the file requester
 * (waited for), button, Workbench hooks, pens, screen, libraries */
void bc_gui_close(bc_gui *g)
{
    if (!g) return;
    bc_gui_close_windows(g);
    don_gui = NULL;                 /* a browser helper may still be out */
    help_close(g);
    if (g->menus) FreeMenus(g->menus);
    if (g->asl_busy) {                  /* the file requester must be answered first */
        WaitPort(g->asl_port);
        GetMsg(g->asl_port);
    }
    if (g->asl_port) DeleteMsgPort(g->asl_port);
    bc_gui_set_button(g, BC_FALSE);
    if (g->bar_bg) FreeBitMap(g->bar_bg);
    if (g->menu) RemoveAppMenuItem(g->menu);
    bc_gui_appicon(g, BC_FALSE);
    if (g->appport) {
        struct Message *m;
        while ((m = GetMsg(g->appport)) != NULL) ReplyMsg(m);
        DeleteMsgPort(g->appport);
    }
    if (g->pen_orange >= 0) ReleasePen(g->scr->ViewPort.ColorMap, (ULONG)g->pen_orange);
    if (g->pen_blue >= 0) ReleasePen(g->scr->ViewPort.ColorMap, (ULONG)g->pen_blue);
    if (g->pen_dim >= 0) ReleasePen(g->scr->ViewPort.ColorMap, (ULONG)g->pen_dim);
    if (g->pen_red >= 0) ReleasePen(g->scr->ViewPort.ColorMap, (ULONG)g->pen_red);
    if (g->vi) FreeVisualInfo(g->vi);
    if (g->dri) FreeScreenDrawInfo(g->scr, g->dri);
    UnlockPubScreen(NULL, g->scr);
    FreeVec(g);
    if (WorkbenchBase) CloseLibrary(WorkbenchBase);
    if (GadToolsBase) CloseLibrary(GadToolsBase);
    if (GfxBase) CloseLibrary((struct Library *)GfxBase);
}

/* one bit per open window and port: the main loop's Wait() mask */
ULONG bc_gui_signals(bc_gui *g)
{
    ULONG m = 0;
    if (g->button) m |= 1UL << g->button->UserPort->mp_SigBit;
    if (g->main.w) m |= 1UL << g->main.w->UserPort->mp_SigBit;
    if (g->pin.w) m |= 1UL << g->pin.w->UserPort->mp_SigBit;
    if (g->pairing.w) m |= 1UL << g->pairing.w->UserPort->mp_SigBit;
    if (g->addr.w) m |= 1UL << g->addr.w->UserPort->mp_SigBit;
    if (g->about.w) m |= 1UL << g->about.w->UserPort->mp_SigBit;
    if (g->set.w) m |= 1UL << g->set.w->UserPort->mp_SigBit;
    if (g->snd.w) m |= 1UL << g->snd.w->UserPort->mp_SigBit;
    if (g->appport) m |= 1UL << g->appport->mp_SigBit;
    if (g->asl_port) m |= 1UL << g->asl_port->mp_SigBit;
    if (g->err_w) m |= 1UL << g->err_w->UserPort->mp_SigBit;
    if (g->ask_w) m |= 1UL << g->ask_w->UserPort->mp_SigBit;
    if (g->don_w) m |= 1UL << g->don_w->UserPort->mp_SigBit;
    if (g->help) m |= AmigaGuideSignal(g->help);
    return m;
}

/* New state from bc_cx.c, called often: a cheap hash of the names and
 * addresses (plus count, active one, pairings and state) decides whether
 * the list must be redrawn, so a steady state costs next to nothing and
 * nothing flickers. */
void bc_gui_update(bc_gui *g, const bc_gui_info *info)
{
    bc_gui_info old = g->info;
    /* the buttons depend on idle or not, the box on the local unit */
    bc_bool layout = (g->narrow && busy(old.state) != busy(info->state)) ||
                     (old.mirror < 0) != (info->mirror < 0) || old.mirror != info->mirror;
    ULONG hash = 0;
    bc_bool list_changed;
    int i;
    for (i = 0; i < info->count && i < MAX_ITEMS; i++) {    /* names and addresses, cheaply */
        const char *c = info->list[i].name;
        hash = hash * 31 + info->list[i].ip;
        hash = hash * 31 + (ULONG)info->list[i].auth * 2 + (info->list[i].airplay2 ? 1 : 0);
        while (*c) hash = hash * 31 + (UBYTE)*c++;
        for (c = info->list[i].model; *c; c++) hash = hash * 31 + (UBYTE)*c;
    }
    list_changed = old.count != info->count || old.active != info->active || hash != g->list_hash ||
                   memcmp(old.paired, info->paired, sizeof old.paired) != 0 || old.state != info->state;
    g->list_hash = hash;
    g->info = *info;
    if (old.state != info->state || !g->button) draw_button(g, g->main.w != NULL);
    refresh_main(g, layout, list_changed);
    refresh_about(g);
    if (g->snd.w && (old.bass != info->bass || old.treble != info->treble)) {   /* from ARexx */
        sound_levels(g);
        draw_curve(g);
    }
}

/* ------------------------------------------------------------ input */

/* a volume action, clamped to 0..100 */
static void volume_action(bc_gui *g, bc_gui_action *a, int v)
{
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    a->act = BC_ACT_VOLUME;
    a->value = v;
}

/* one menu choice; returns 1 with an action */
static int menu_pick(bc_gui *g, ULONG id, bc_gui_action *a)
{
    switch (id) {
    case M_ABOUT: open_about(g); return 0;
    case M_GUIDE: bc_gui_help(g, "Main"); return 0;
    case M_DONATE: open_donate(g); return 0;
    case M_CLOSE: close_main(g); return 0;
    case M_QUIT: a->act = BC_ACT_QUIT; return 1;
    case M_CONNECT:
        if (g->sel >= 0 && g->sel < g->info.count) { a->act = BC_ACT_CONNECT; a->index = g->sel; return 1; }
        return 0;
    case M_DISCONNECT: case M_STOP: a->act = BC_ACT_STOP; return 1;
    case M_SEARCH: a->act = BC_ACT_SEARCH; return 1;
    case M_ADD: open_address(g); return 0;
    case M_REMOVE:
        if (g->sel >= 0) { a->act = BC_ACT_REMOVE; a->index = g->sel; g->sel = -1; return 1; }
        return 0;
    case M_FORGET_ALL: {                /* asked without stopping the stream (not modal) */
        struct EasyStruct es;
        if (g->ask_w) { WindowToFront(g->ask_w); return 0; }
        es.es_StructSize = sizeof es;
        es.es_Flags = 0;
        es.es_Title = (STRPTR)bc_str(MSG_POPUP_TITLE);
        es.es_TextFormat = (STRPTR)bc_str(MSG_FORGET_ASK);
        es.es_GadgetFormat = (STRPTR)bc_str(MSG_FORGET_GADGETS);
        g->ask_w = BuildEasyRequest(g->main.w, &es, 0, NULL);
        if (g->ask_w == (struct Window *)1) g->ask_w = NULL;
        return 0;
    }
    case M_FORGET:
        if (g->sel >= 0) { a->act = BC_ACT_FORGET; a->index = g->sel; return 1; }
        return 0;
    case M_PLAYFILE: choose_file(g); return 0;
    case M_LOUDER: volume_action(g, a, g->info.volume + 10); return 1;
    case M_SOFTER: volume_action(g, a, g->info.volume - 10); return 1;
    case M_MUTE:
        if (g->info.volume > 0) { g->mute_from = g->info.volume; volume_action(g, a, 0); }
        else volume_action(g, a, g->mute_from > 0 ? g->mute_from : 70);
        return 1;
    case M_ALSO:
        if (g->info.mirror < 0) return 0;
        a->act = BC_ACT_MIRROR;
        a->value = g->info.mirror == 1 ? 0 : 1;
        return 1;
    case M_PREFS: bc_gui_settings(g); return 0;
    case M_SOUND: bc_gui_sound(g); return 0;
    case M_SNAPSHOT:
        if (g->main.w) {
            WORD iw, ih;
            inner_size(g->main.w, &iw, &ih);
            sprintf(a->text, "%d %d %d %d", (int)g->main.w->LeftEdge, (int)g->main.w->TopEdge, (int)iw, (int)ih);
            a->act = BC_ACT_SAVE_WINDOW;
            return 1;
        }
        return 0;
    default: return 0;
    }
}

/* One window's messages; returns 1 with an action. which: 0 main, 1 code,
 * 2 pairing, 3 add receiver, 4 About, 5 settings. Stops at the first
 * action, so the rest waits for the next round of the main loop. */
static int handle_win(bc_gui *g, win *x, int which, bc_gui_action *a)
{
    struct IntuiMessage *m;
    int got = 0;
    bc_bool close = BC_FALSE;
    if (!x->w) return 0;
    while (!got && x->w && (m = GT_GetIMsg(x->w->UserPort)) != NULL) {
        ULONG cls = m->Class, secs = m->Seconds, mics = m->Micros;
        UWORD code = m->Code;
        struct Gadget *gad = (struct Gadget *)m->IAddress;
        GT_ReplyIMsg(m);
        if (cls == IDCMP_REFRESHWINDOW) {
            GT_BeginRefresh(x->w);
            GT_EndRefresh(x->w, TRUE);
            if (which == 2) draw_bar(g);
            if (which == 1) draw_pin_head(g);
            if (which == 4) draw_about_head(g);
            if (which == 5) draw_set_frames(g);
            if (which == 6) draw_curve(g);
            continue;
        }
        if (cls == IDCMP_NEWSIZE && which == 0) { relayout_main(g); continue; }
        if (cls == IDCMP_CHANGEWINDOW && which == 0) {
            g->geo[0] = x->w->LeftEdge; g->geo[1] = x->w->TopEdge;
            continue;
        }
        if (cls == IDCMP_MENUPICK && which == 0) {
            while (code != MENUNULL && !got) {
                struct MenuItem *it = ItemAddress(g->menus, code);
                if (!it) break;
                got = menu_pick(g, (ULONG)GTMENUITEM_USERDATA(it), a);
                if (!g->main.w) return got;          /* Close window */
                code = it->NextSelect;
            }
            continue;
        }
        if (cls == IDCMP_INTUITICKS) {
            if (which == 1 && pin_complete(g)) {      /* four digits: pair */
                a->act = BC_ACT_PIN;
                strncpy(a->text, gadget_text(g->g_pin), sizeof a->text - 1);
                close = BC_TRUE;
                got = 1;
                break;
            }
            continue;
        }
        if (cls == IDCMP_RAWKEY) {      /* Help: the manual's page for this window */
            static const char *const node[] = { "Window", "Pairing", "Pairing", "Add", "About", "Settings", "Sound" };
            if (code == 0x5F) bc_gui_help(g, node[which]);
            continue;
        }
        if (cls == IDCMP_CLOSEWINDOW || (cls == IDCMP_VANILLAKEY && code == 27)) {
            close = BC_TRUE;
            if (which == 1 || which == 2) { a->act = BC_ACT_CANCEL_PAIRING; got = 1; }
            if (which == 5) {               /* cancelled: back to the delay in force */
                a->act = BC_ACT_MIRROR_DELAY;
                a->value = g->set_edit.local_offset;
                got = 1;
            }
            break;
        }
        /* About: Tab or Space for the next page, 1-4 for a page directly. */
        if (cls == IDCMP_VANILLAKEY && which == 4 &&
            (code == 9 || code == ' ' || (code >= '1' && code <= '4'))) {
            about_page(g, code >= '1' ? code - '1' : (g->about_page + 1) % 4);
            continue;
        }
        if (cls == IDCMP_VANILLAKEY && code == 13 && which == 1) {
            a->act = BC_ACT_PIN;
            strncpy(a->text, gadget_text(g->g_pin), sizeof a->text - 1);
            close = BC_TRUE;
            got = 1;
            break;
        }
        if (cls == IDCMP_VANILLAKEY && code == 13 && which == 0 && g->sel >= 0 && g->sel < g->info.count) {
            a->act = BC_ACT_CONNECT;
            a->index = g->sel;
            got = 1;
            break;
        }
        if (cls == IDCMP_GADGETDOWN && gad && gad->GadgetID == G_B_PAGES) {     /* a radio button */
            g->about_page = code;
            refresh_about(g);
            continue;
        }
        if (cls != IDCMP_GADGETUP && !((cls == IDCMP_MOUSEMOVE || cls == IDCMP_GADGETDOWN) && gad &&
                                       (gad->GadgetID == G_VOLUME || gad->GadgetID == G_S_FINE ||
                                        gad->GadgetID == G_T_BASS || gad->GadgetID == G_T_TREBLE)))
            continue;
        if (!gad) continue;
        switch (gad->GadgetID) {
        case G_LIST:
            if (code < g->info.count) {
                /* a click selects; a second click on the same one in time connects */
                if ((int)code == g->sel && DoubleClick(g->click_s, g->click_m, secs, mics)) {
                    a->act = BC_ACT_CONNECT;
                    a->index = code;
                    got = 1;
                } else if ((int)code != g->sel) {
                    g->sel = code;
                    strncpy(g->sel_name, g->info.list[code].name, sizeof g->sel_name - 1);
                    update_buttons(g);
                    update_menus(g);
                }
                g->click_s = secs;
                g->click_m = mics;
            } else if (g->info.count == 0 && code == 1) {
                open_address(g);                /* "-> Add..." */
            }
            break;
        case G_VOLUME: a->act = BC_ACT_VOLUME; a->value = code; got = 1; break;
        case G_MIRROR:
            a->act = BC_ACT_MIRROR;
            a->value = (gad->Flags & GFLG_SELECTED) ? 1 : 0;
            got = 1;
            break;
        case G_CONNECT:
            if (g->sel >= 0 && g->sel < g->info.count) { a->act = BC_ACT_CONNECT; a->index = g->sel; got = 1; }
            break;
        case G_DISCONNECT: a->act = BC_ACT_STOP; got = 1; break;
        case G_SEARCH: a->act = BC_ACT_SEARCH; got = 1; break;
        case G_ADD: open_address(g); break;
        case G_PIN:
            if (code == 27) {                  /* Esc in the field */
                a->act = BC_ACT_CANCEL_PAIRING;
                close = BC_TRUE;
                got = 1;
                break;
            }
            if (code == 9) break;              /* Tab: just left the field */
            /* fall through: Return */
        case G_PAIR:
            a->act = BC_ACT_PIN;
            strncpy(a->text, gadget_text(g->g_pin), sizeof a->text - 1);
            close = BC_TRUE;
            got = 1;
            break;
        case G_CANCEL: case G_P_CANCEL:
            a->act = BC_ACT_CANCEL_PAIRING;
            close = BC_TRUE;
            got = 1;
            break;
        case G_A_SAVE: {
            static const int kinds[5] = { 1, 0, 2, 3, 4 };    /* Automatic, Apple TV, AP1, AP1 password, Cast */
            ULONG k = 0;
            char *colon;
            a->act = BC_ACT_ADD_RECEIVER;
            strncpy(a->text, gadget_text(g->g_a_name), sizeof a->text - 1);
            strncpy(a->addr, gadget_text(g->g_a_addr), sizeof a->addr - 1);
            a->port = 7000;
            colon = strchr(a->addr, ':');
            if (colon) { *colon = 0; a->port = atoi(colon + 1); }
            if (!a->text[0]) strncpy(a->text, a->addr, sizeof a->text - 1);
            GT_GetGadgetAttrs(g->g_a_kind, g->addr.w, NULL, GTCY_Active, (ULONG)&k, TAG_DONE);
            a->kind = kinds[k < 5 ? k : 0];
            if (a->kind == 4 && !colon) a->port = 8009;
            close = BC_TRUE;
            got = 1;
            break;
        }
        case G_A_CANCEL: close = BC_TRUE; break;
        case G_B_PAGES: about_page(g, code); break;
        case G_B_COPY: copy_about(g); break;
        case G_B_CLOSE: close = BC_TRUE; break;
        case G_T_TITLES:
            a->act = BC_ACT_TITLES;
            a->value = code == 0 ? 1 : code == 1 ? 2 : 0;   /* the list: file and ARexx, also HippoPlayer, off */
            g->info.titles = a->value;
            got = 1;
            break;
        case G_S_SAVE: case G_S_USE:
            read_settings(g, &a->settings);
            {                           /* a hotkey commodities cannot read: back to the field */
                static IX ix;
                ix.ix_Version = IX_VERSION;
                if (a->settings.hotkey[0] && ParseIX((STRPTR)a->settings.hotkey, &ix) != 0) {
                    DisplayBeep(x->w->WScreen);
                    ActivateGadget(g->g_s[3], x->w, NULL);
                    break;
                }
            }
            a->act = BC_ACT_SETTINGS;
            a->value = gad->GadgetID == G_S_SAVE;
            close = BC_TRUE;
            got = 1;
            break;
        case G_T_BASS: case G_T_TREBLE: case G_T_FLAT: case G_T_WARM:
            switch (gad->GadgetID) {
            case G_T_BASS: g->info.bass = (int)(WORD)code; break;
            case G_T_TREBLE: g->info.treble = (int)(WORD)code; break;
            case G_T_FLAT: g->info.bass = g->info.treble = 0; break;
            default: g->info.bass = 6; g->info.treble = -3; break;
            }
            if (gad->GadgetID == G_T_FLAT || gad->GadgetID == G_T_WARM) sound_levels(g);
            draw_curve(g);
            a->act = BC_ACT_TONE;
            a->value = g->info.bass;
            a->index = g->info.treble;
            got = 1;
            break;
        case G_T_CLOSE: close = BC_TRUE; break;
        case G_S_FINE:                  /* heard at once while it moves */
            a->act = BC_ACT_MIRROR_DELAY;
            a->value = (int)(WORD)code * 10;
            got = 1;
            break;
        case G_S_CANCEL:
            close = BC_TRUE;
            a->act = BC_ACT_MIRROR_DELAY;   /* back to the delay in force */
            a->value = g->set_edit.local_offset;
            got = 1;
            break;
        default: break;
        }
    }
    if (close) {
        if (which == 0) close_main(g);
        else close_win(x);
    }
    return got;
}

/* The input dispatcher: a pending action first, then AmigaGuide, the
 * button, the file requester, the AppIcon / Tools menu, the two system
 * requesters and finally every window. One action per call. */
int bc_gui_handle(bc_gui *g, bc_gui_action *a)
{
    memset(a, 0, sizeof *a);
    if (g->have_pending) {
        *a = g->pending;
        g->have_pending = BC_FALSE;
        return 1;
    }
    help_poll(g);
    if (g->button) {
        struct IntuiMessage *m;
        while ((m = (struct IntuiMessage *)GetMsg(g->button->UserPort)) != NULL) {
            bc_bool down = m->Class == IDCMP_MOUSEBUTTONS && m->Code == SELECTDOWN;
            bc_bool refresh = m->Class == IDCMP_REFRESHWINDOW;
            ReplyMsg((struct Message *)m);
            if (refresh) {
                BeginRefresh(g->button);
                draw_button(g, g->main.w != NULL);
                EndRefresh(g->button, TRUE);
            }
            if (down) {
                if (g->main.w) close_main(g);
                else bc_gui_popup(g);
            }
        }
    }
    if (g->asl_busy && GetMsg(g->asl_port)) {
        g->asl_busy = BC_FALSE;
        if (g->asl.ok) {
            strncpy(a->path, g->asl.path, sizeof a->path - 1);
            a->act = BC_ACT_PLAY;
            return 1;
        }
    }
    if (g->appport) {
        struct AppMessage *m;
        while ((m = (struct AppMessage *)GetMsg(g->appport)) != NULL) {
            bc_bool play = BC_FALSE;
            /* a file dropped on the icon. Workbench sends the folder's lock
             * and the name; other desktops (Directory Opus) may send no lock
             * and the whole path as the name. */
            if (m->am_NumArgs > 0 && m->am_ArgList) {
                struct WBArg *wa = &m->am_ArgList[0];
                a->path[0] = 0;
                if (wa->wa_Lock) {
                    if (NameFromLock(wa->wa_Lock, (STRPTR)a->path, sizeof a->path) &&
                        (!wa->wa_Name || !wa->wa_Name[0] ||
                         AddPart((STRPTR)a->path, wa->wa_Name, sizeof a->path)))
                        play = BC_TRUE;
                } else if (wa->wa_Name && wa->wa_Name[0]) {
                    strncpy(a->path, (const char *)wa->wa_Name, sizeof a->path - 1);
                    a->path[sizeof a->path - 1] = 0;
                    play = BC_TRUE;
                }
            }
            ReplyMsg((struct Message *)m);
            if (play) { a->act = BC_ACT_PLAY; return 1; }
            bc_gui_popup(g);
        }
    }
    if (g->ask_w) {
        LONG r = SysReqHandler(g->ask_w, NULL, FALSE);
        if (r != -2) {
            FreeSysRequest(g->ask_w);
            g->ask_w = NULL;
            if (r == 1) { a->act = BC_ACT_FORGET_ALL; return 1; }
        }
    }
    if (g->don_w) {
        LONG r = SysReqHandler(g->don_w, NULL, FALSE);
        if (r != -2) {
            FreeSysRequest(g->don_w);
            g->don_w = NULL;
            if (r == 1) donate_browse(g);
            else if (r == 2) copy_text(DONATE_URL, sizeof DONATE_URL - 1);
        }
    }
    if (g->err_w) {
        LONG r = SysReqHandler(g->err_w, NULL, FALSE);
        if (r != -2) {
            close_error(g);
            if (r == 1 && g->err_retry) { a->act = BC_ACT_RETRY; return 1; }
        }
    }
    if (handle_win(g, &g->main, 0, a)) return 1;
    if (handle_win(g, &g->pin, 1, a)) return 1;
    if (handle_win(g, &g->pairing, 2, a)) return 1;
    if (handle_win(g, &g->addr, 3, a)) return 1;
    if (handle_win(g, &g->about, 4, a)) return 1;
    if (handle_win(g, &g->set, 5, a)) return 1;
    if (handle_win(g, &g->snd, 6, a)) return 1;
    return 0;
}
