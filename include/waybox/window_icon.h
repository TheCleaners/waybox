#ifndef _WB_WINDOW_ICON_H
#define _WB_WINDOW_ICON_H

struct wb_server;
struct wb_toplevel;

/*
 * Window icons for the titlebar (<titleLayout> N): the icon the client sets
 * (xdg-toplevel-icon: pixels or an icon name), else its desktop file's
 * Icon=, else its app ID as an icon name.
 */
void init_window_icons(struct wb_server *server);
/* xdg-toplevel-tag (wlroots 0.20+): windows' tags, for rules and IPC. */
void init_toplevel_tags(struct wb_server *server);

/* Pick the window's icon again (app ID changed, frame created, ...) and
 * give it to its frame: at once if it's known, else once it's found (the
 * files are looked through in the background). */
void toplevel_update_icon(struct wb_toplevel *toplevel);
/* An answer came (server->window_icons): the windows waiting take theirs. */
void window_icon_found(struct wb_server *server);

/* Free the window's icons (before it is freed). */
void toplevel_free_icon(struct wb_toplevel *toplevel);

#endif /* _WB_WINDOW_ICON_H */
