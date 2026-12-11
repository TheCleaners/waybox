#ifndef WB_SCRIPT_CARD_HPP
#define WB_SCRIPT_CARD_HPP

/*
 * A script's card (wb.card, waybox-lua(5)): a title, a body, an icon, a
 * few buttons and maybe one text field, in the on-screen display's style.
 *
 * Not one of Waybox's own cards, and drawn so it can't pass for one: a
 * colored edge and buttons in a fixed accent no theme gives Waybox's
 * cards, and a first line naming the script it came from. It gets none of
 * the consent cards' protections (any input answers it), and stays under
 * them.
 *
 * Not modal: clicks elsewhere reach the windows. It has the keyboard only
 * when given it (the script asked, or a click on it): Return answers with
 * the focused button, Escape dismisses (answer 0), Tab and the arrows move
 * between buttons, and typing goes to its field.
 */
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "waybox/cairo_surface.hpp"
#include "waybox/geometry.hpp"
#include "waybox/scene_buffer.h"
#include "waybox/style.hpp"

struct wb_server;
struct wlr_scene_tree;

namespace wb {

class ScriptCard {
public:
	struct Spec {
		std::string from;   /* the script's file name */
		std::string title, body, icon;
		std::vector<std::string> buttons;  /* 1.. kMaxButtons */
		int default_button = 1;            /* 1-based; 0: none */
		bool field = false;
		std::string text, placeholder;     /* the field's */
	};
	static constexpr size_t kMaxButtons = 4;
	static constexpr size_t kMaxText = 512;  /* the field's, bytes */

	/* On the monitor under the pointer, `cascade` steps down and right of
	 * its middle (each open card one more). */
	ScriptCard(struct wb_server *server, const SwitcherStyle &style, Spec spec, int cascade);
	~ScriptCard();
	ScriptCard(const ScriptCard &) = delete;
	ScriptCard &operator=(const ScriptCard &) = delete;

	/* What a key or press did: nothing of the card's (not taken), taken,
	 * or an answer (0: dismissed; else the button's number). */
	struct Result {
		bool taken = false;
		int answer = -1;
	};
	Result on_key(uint32_t sym, bool plain);
	Result on_press(double x, double y);
	void on_motion(double x, double y);
	bool contains(double x, double y) const;
	void set_has_keys(bool keys);
	bool has_keys() const { return keys_; }
	const std::string &text() const { return spec_.text; }
	/* Above the others (a consent card is raised above it again). */
	void raise();

private:
	enum Hit { kNone = -1, kClose = -2, kField = -3 };
	int hit(double x, double y) const;
	void render();

	struct wb_server *server_;
	SwitcherStyle style_;
	Spec spec_;
	Rect rect_;
	Rect close_, field_;
	std::vector<Rect> buttons_;
	int chosen_ = 0;  /* the focused button, 0-based */
	int hover_ = kNone;
	bool keys_ = false;
	float scale_ = 1.0f;
	CairoSurface icon_;
	struct wlr_scene_tree *tree_ = nullptr;
	std::unique_ptr<SceneCanvas> canvas_;
};

}  // namespace wb

#endif /* WB_SCRIPT_CARD_HPP */
