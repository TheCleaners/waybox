#ifndef _WB_XWAYLAND_H
#define _WB_XWAYLAND_H

/* Xwayland support (see xwayland.cpp). No-ops when wlroots was built
 * without it. */

struct wb_server;

/* Create the lazily-started Xwayland server and export DISPLAY. Call after
 * the seat, cursor and config exist. */
void init_xwayland(struct wb_server *server);
/* Destroy it; call after clients are gone but before the seat/cursor. */
void finish_xwayland(struct wb_server *server);
/* The default cursor of X11 programs (the root window's), from the cursor
 * theme in use: when Xwayland is ready, and when the theme changes. */
void xwayland_update_cursor(struct wb_server *server);
/* An X11 window's ping (_NET_WM_PING), if it says it takes one (in its
 * WM_PROTOCOLS): sent, true; else nothing sent, false (one that doesn't
 * would never answer, and look hung). */
struct wb_toplevel;
bool x11_ping(struct wb_toplevel *toplevel);
/* Whether an X11 window's ping is still out. */
bool x11_pinging(struct wb_toplevel *toplevel);
/* An X11 window's program cut off (XKillClient, as xkill and Openbox's
 * Kill): the X server closes its connection, its windows gone at once,
 * whatever state the program is in (hung, stopped); an X program ends on
 * losing it. Always the window's own client: no process ID, which can be
 * a proxy's (ssh -X). False if Xwayland isn't up. */
bool x11_kill_client(struct wb_toplevel *toplevel);

#endif /* _WB_XWAYLAND_H */
