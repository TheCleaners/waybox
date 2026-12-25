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
 * While a card is up, only physical input answers it (an agent with input
 * tools can't answer its own question): its buttons clicked, or its keys
 * while it has the keyboard. The rest of the desktop works meanwhile:
 * clicks elsewhere reach the windows and give the keyboard back to the
 * desktop, and shortcuts still run (and do the same). The screen locking closes every
 * question as denied.
 */
#include <cstdint>
#include <string>
#include <string_view>

#include "waybox/ask_model.hpp"

struct wb_server;
struct wlr_input_device;
struct wlr_output;

/* A question to show (input counts `input_pause_ms` after it's seen). */
void ask_enqueue(struct wb_server *server, wb::AskQuestion q, double input_pause_ms);
/* The hub withdrew it: gone, no answer sent. */
void ask_close(struct wb_server *server, uint32_t id);
/* Every question closed, each answered "deny" (details: "closed": why). */
void ask_close_all(struct wb_server *server, const char *why);
/* The hub's questions and confirmations closed with no answer sent (the
 * stop key: the hub cancels their calls itself); the compositor's own
 * (local) stay. */
void ask_drop_hubs(struct wb_server *server, const char *why);
/* The compositor's own of `kind`, closed the same way. */
void ask_drop_local(struct wb_server *server, std::string_view kind, const char *why);
/* What may have changed whether the user is busy (focus, fullscreen, a
 * window gone): the card shown or held back, Busy told to the hub. */
void ask_update(struct wb_server *server);
bool ask_user_busy(struct wb_server *server);
/* While a card is up and has the keyboard: true if the key is one the
 * card answers with (Return, Escape, Tab, the arrows, space), from a
 * physical keyboard, taken; a virtual keyboard's keys are all taken
 * (dropped). Other physical keys run the user's shortcuts. `time_msec`: the
 * event's: a key pressed before the pause was over never answers. */
bool ask_key(struct wb_server *server, struct wlr_input_device *device, uint32_t keysym,
		uint32_t time_msec);
/* The card has the keyboard (it does when it appears). */
bool ask_has_keys();
/* The desktop's again (a shortcut ran, a click elsewhere). */
void ask_release_keys();
/* A button pressed or released while a card is up: on the card, it's the
 * card's (a physical press answers, and gives it the keyboard; a virtual
 * one's nothing), true; elsewhere, false: the windows get it, and a
 * physical press gives the keyboard back to the desktop. */
bool ask_pointer(struct wb_server *server, bool physical, bool pressed, double x, double y,
		uint32_t time_msec);
void ask_motion(struct wb_server *server, double x, double y);
/* The wheel at (x, y): the card's, if it's over a card that scrolls. */
bool ask_axis(double x, double y, double delta);
/* A question is up (input goes to it). */
bool ask_showing();
/* An output committed a frame of the scene (a card on it may be in it). */
void ask_output_frame(struct wlr_output *output);
/* Monitors came, went or moved: a card whose monitor did is shown anew. */
void ask_outputs_changed(struct wb_server *server);
/* Its card raised above what was just put up (a script's card). */
void ask_raise();
/* Shutting down: everything dropped, nothing sent. */
void ask_finish(struct wb_server *server);

#endif /* WB_ASK_HPP */
