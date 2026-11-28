#ifndef WB_ASK_HPP
#define WB_ASK_HPP

/*
 * Consent questions from the hub (the compositor interface's Ask), on the
 * main thread: a queue, shown one at a time as an AskCard (ask_card.hpp),
 * only while the user isn't busy.
 *
 * Busy (Waybox's policy for the interface's Busy property): a fullscreen
 * window has the focus (a game, a video, a presentation). While busy, no
 * card appears; questions wait, the newest behind, and show when it ends.
 * The hub learns of Busy, and closes questions it no longer wants.
 *
 * While a card is up, physical input answers it and nothing else gets it;
 * virtual keyboards and pointers are dropped (an agent with input tools
 * can't answer its own question). The screen locking closes every
 * question as denied.
 */
#include <cstdint>
#include <string>

#include "waybox/ask_model.hpp"

struct wb_server;
struct wlr_input_device;

/* A question to show (input counts `input_pause_ms` after it appears). */
void ask_enqueue(struct wb_server *server, wb::AskQuestion q, double input_pause_ms);
/* The hub withdrew it: gone, no answer sent. */
void ask_close(struct wb_server *server, uint32_t id);
/* Every question closed, each answered "deny" (details: "closed": why). */
void ask_close_all(struct wb_server *server, const char *why);
/* The hub's questions and confirmations closed with no answer sent (the
 * stop key: the hub cancels their calls itself); the compositor's own
 * (local) stay. */
void ask_drop_hubs(struct wb_server *server, const char *why);
/* What may have changed whether the user is busy (focus, fullscreen, a
 * window gone): the card shown or held back, Busy told to the hub. */
void ask_update(struct wb_server *server);
bool ask_user_busy(struct wb_server *server);
/* While a card is up: a key or a press is its, from a physical device;
 * true if it was taken (nothing else gets it). */
bool ask_key(struct wb_server *server, struct wlr_input_device *device, uint32_t keysym);
bool ask_pointer(struct wb_server *server, struct wlr_input_device *device, bool pressed,
		double x, double y);
void ask_motion(struct wb_server *server, double x, double y);
/* A question is up (input goes to it). */
bool ask_showing();
/* Shutting down: everything dropped, nothing sent. */
void ask_finish(struct wb_server *server);

#endif /* WB_ASK_HPP */
