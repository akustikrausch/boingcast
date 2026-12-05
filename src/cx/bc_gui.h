/* bc_gui.h - BoingCast's Workbench frontend (GadTools only, OS 3.0+):
 * title-bar button, the main window (resizable, with menus), settings,
 * PIN / pairing / add-receiver requesters, error requesters, Tools menu
 * item, AppIcon and the About window. Strict division of labour: the GUI
 * only reports what the user did (bc_gui_action); bc_cx.c carries it out. */
#ifndef BC_GUI_H
#define BC_GUI_H

#include <exec/types.h>
#include "../engine/bc_engine.h"

/* everything the user can ask for, one verb each */
typedef enum bc_gui_act {
    BC_ACT_NONE, BC_ACT_CONNECT, BC_ACT_STOP, BC_ACT_SEARCH, BC_ACT_VOLUME,
    BC_ACT_PIN, BC_ACT_CANCEL_PAIRING, BC_ACT_ADD_RECEIVER, BC_ACT_MIRROR, BC_ACT_PLAY, BC_ACT_QUIT,
    BC_ACT_REMOVE,              /* index: a receiver added by hand */
    BC_ACT_FORGET,              /* index: forget its pairing */
    BC_ACT_FORGET_ALL,          /* forget every pairing */
    BC_ACT_SETTINGS,            /* settings: new values; value 1 = also save */
    BC_ACT_SAVE_WINDOW,         /* text: "left top width height" */
    BC_ACT_RETRY,               /* connect again to the last receiver */
    BC_ACT_TITLES,              /* value: what song titles go to Google Cast (bc_settings.titles) */
    BC_ACT_TONE,                /* value: bass, index: treble, in dB */
    BC_ACT_MIRROR_DELAY         /* value: fine tuning in ms, tried while the slider moves */
} bc_gui_act;

/* What the settings window edits (tooltypes give the defaults). */
typedef struct bc_settings {
    bc_bool autoconnect;        /* connect to the last receiver at start */
    bc_bool button;             /* the title-bar button */
    bc_bool appicon;            /* an icon on the Workbench */
    char hotkey[40];
    int local_unit;             /* "also play here": -1 off, 4 AmiGUS direct, 5 the AHI mode below,
                                 * 6 ZZ9000AX direct (0-3: an AHI unit, from settings before 1.0) */
    ULONG local_mode;           /* that AHI audio mode */
    char local_mode_name[40];   /* its name, to show it before AHI was asked */
    bc_bool local_sync;         /* in step with the receiver, else at once */
    int local_offset;           /* fine tuning of that delay, ms (-500..1000) */
    bc_bool local_always;       /* play there also without a receiver, else only while streaming */
    int titles;                 /* song titles to Google Cast: 0 off, 1 file and ARexx, 2 also HippoPlayer */
} bc_settings;

/* one user action and its payload (which fields count depends on act) */
typedef struct bc_gui_action {
    bc_gui_act act;
    int index;                  /* CONNECT, REMOVE, FORGET: entry of the list */
    int value;                  /* VOLUME; MIRROR; SETTINGS: 1 = save */
    char text[64];              /* PIN code; ADD_RECEIVER: name; SAVE_WINDOW */
    char addr[64];              /* ADD_RECEIVER */
    int port, kind;             /* ADD_RECEIVER: kind 0 ATV, 1 auto/HomePod/Mac, 2 AP1, 3 AP1 pw, 4 Google Cast */
    char path[256];             /* PLAY: a file dropped on the AppIcon or chosen */
    bc_settings settings;       /* SETTINGS */
} bc_gui_action;

typedef struct bc_gui bc_gui;

/* Strings from the catalog (English built in, so it speaks even without one). */
void bc_locale_open(const char *language);   /* NULL: the system's languages */
void bc_locale_close(void);
const char *bc_str(int id);

/* On the default public screen; button: the title-bar button at once. */
bc_gui *bc_gui_open(bc_bool button);
void bc_gui_close(bc_gui *g);
/* Signals to Wait() for: every open window, the ports, AmigaGuide. */
ULONG bc_gui_signals(bc_gui *g);
/* Handle what arrived; returns 1 and fills a with one action, 0 if none. */
int bc_gui_handle(bc_gui *g, bc_gui_action *a);

/* receivers the list shows, at most */
#define BC_GUI_MAX 16

/* State shown by the button, the main window and the About window. */
typedef struct bc_gui_info {
    bc_engine_state state;
    const char *receiver;       /* connected receiver, or NULL */
    const char *error;          /* last error text, or NULL */
    int volume;
    const bc_mdns_receiver *list;
    int count, active;          /* active: index of the connected one, -1 */
    bc_bool paired[BC_GUI_MAX]; /* a stored pairing for list[i] */
    bc_bool searching;          /* a search runs (shown while idle) */
    const char *how;            /* how the last search worked */
    const char *hotkey;
    unsigned long packets, retransmits, underruns;
    unsigned long not_sent;     /* refused by the network stack */
    const char *kernels;        /* "chacha=C poly=C mont=C" */
    int mirror;                 /* -1: no local unit set, 0 off, 1 on */
    const char *mirror_mode;    /* "in sync" / "direct" */
    const char *playing;        /* "playing file m:ss / m:ss to X", or NULL */
    const char *proto;          /* "AirPlay 2", "AirPlay 1" or "Google Cast" while streaming */
    const bc_settings *settings;
    int bass, treble;           /* dB */
    int titles;                 /* bc_settings.titles in force */
    const char *window;         /* saved "left top width height", or NULL */
} bc_gui_info;
void bc_gui_update(bc_gui *g, const bc_gui_info *info);

void bc_gui_about(bc_gui *g, int page);    /* page 0..3, -1: keep */
void bc_gui_popup(bc_gui *g);              /* the main window: open (or to front) */
bc_bool bc_gui_main_open(bc_gui *g);       /* the main window is open */
void bc_gui_hide(bc_gui *g);               /* Exchange's Hide: the windows close */
void bc_gui_set_button(bc_gui *g, bc_bool on);
/* An icon on the Workbench: a double-click opens the main window, a sound
 * file dropped on it plays (BC_ACT_PLAY). */
void bc_gui_appicon(bc_gui *g, bc_bool on);
void bc_gui_ask_pin(bc_gui *g, const char *receiver);
void bc_gui_close_pin(bc_gui *g);
void bc_gui_pairing(bc_gui *g, const char *receiver, int percent);   /* percent < 0 closes */
void bc_gui_error(bc_gui *g, int msg_id, const char *detail);
/* An error after which connecting again may help: Retry | OK. */
void bc_gui_error_retry(bc_gui *g, int msg_id, const char *detail);
void bc_gui_sound(bc_gui *g);              /* bass and treble */
void bc_gui_settings(bc_gui *g);           /* the settings window */
void bc_gui_close_windows(bc_gui *g);      /* all but the button (look tests) */
void bc_gui_help(bc_gui *g, const char *node);   /* the manual at a node (NULL: its start) */
void bc_gui_address(bc_gui *g);            /* the Add receiver window */

#endif
