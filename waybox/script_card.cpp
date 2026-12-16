#include "waybox/script_card.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include <xkbcommon/xkbcommon.h>

#include "waybox/icon_loader.hpp"
#include "waybox/render.hpp"
#include "waybox/script_ui.hpp"
#include "waybox/server.h"
#include "waybox/session_lock.h"

namespace wb {

namespace {

constexpr int kPad = 20;       /* around everything */
constexpr int kEdge = 4;       /* the colored edge, at the left */
constexpr int kIcon = 32;
constexpr int kGap = 10;
constexpr int kButtonGap = 8;
constexpr int kMinWidth = 340, kMaxWidth = 520;  /* the text's column, at most */
constexpr int kMaxBodyLines = 10;
constexpr int kCascade = 28;

/* A script's accent: a teal no theme gives Waybox's own cards (theirs are
 * the theme's highlight), with white on it. */
constexpr Color kAccent{0x1F, 0x8A, 0x7E, 0xFF};
constexpr Color kOnAccent{0xFF, 0xFF, 0xFF, 0xFF};

Color with_alpha(Color c, double by) {
	c.a = static_cast<uint8_t>(c.a * by);
	return c;
}

void stroke(cairo_t *cr, const Rect &r, const Color &c, double width) {
	cairo_rectangle(cr, r.x + width / 2, r.y + width / 2, r.width - width, r.height - width);
	cairo_set_source_rgba(cr, c.r / 255.0, c.g / 255.0, c.b / 255.0, c.a / 255.0);
	cairo_set_line_width(cr, width);
	cairo_stroke(cr);
}

bool inside(const Rect &r, double x, double y) {
	return x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height;
}

/* The body's lines: its own line breaks kept, each wrapped; past the most
 * shown, the last ends with an ellipsis. */
std::vector<std::string> body_lines(const std::string &body, const FontSpec &font, int width) {
	std::vector<std::string> out;
	size_t start = 0;
	while (start <= body.size() && !body.empty()) {
		size_t nl = body.find('\n', start);
		std::string para = body.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
		if (para.empty())
			out.emplace_back();
		else
			for (std::string &l : wrap_text(para, font, width))
				out.push_back(std::move(l));
		if (nl == std::string::npos)
			break;
		start = nl + 1;
	}
	if (out.size() > static_cast<size_t>(kMaxBodyLines)) {
		out.resize(kMaxBodyLines);
		out.back() += " …";
	}
	return out;
}

}  // namespace

ScriptCard::ScriptCard(struct wb_server *server, const SwitcherStyle &style, Spec spec, int cascade)
	: server_(server), style_(style), spec_(std::move(spec)) {
	if (spec_.buttons.empty())
		spec_.buttons.emplace_back("OK");
	if (spec_.buttons.size() > kMaxButtons)
		spec_.buttons.resize(kMaxButtons);
	if (spec_.default_button < 0 || spec_.default_button > static_cast<int>(spec_.buttons.size()))
		spec_.default_button = 0;
	chosen_ = std::max(spec_.default_button - 1, 0);

	int cx = static_cast<int>(server_->cursor->cursor->x);
	int cy = static_cast<int>(server_->cursor->cursor->y);
	struct wlr_output *output = wlr_output_layout_output_at(server_->output_layout, cx, cy);
	struct wlr_box b = {0, 0, 1920, 1080};
	if (output != nullptr)
		wlr_output_layout_get_box(server_->output_layout, output, &b);
	scale_ = output != nullptr && output->scale > 0 ? output->scale : 1.0f;

	const FontSpec &font = style_.item_text.font;
	FontSpec bold = font;
	bold.size_pt = font.size_pt * 12 / 10;
	bold.weight = 700;
	FontSpec small = font;
	small.size_pt = font.size_pt * 9 / 10;
	const int line_h = measure_text("Ag", font).height;
	const int bh = line_h + 14;

	if (!spec_.icon.empty()) {
		icon_ = load_themed_icon(spec_.icon, icon_theme(), static_cast<int>(std::ceil(kIcon * scale_)));
		if (!icon_)
			wlr_log(WLR_INFO, "wb-script-card no icon %s", spec_.icon.c_str());
	}
	const int text_x = icon_ ? kIcon + 12 : 0;

	/* As wide as its buttons, its title (up to the widest), its body. */
	int buttons_w = 0;
	std::vector<int> widths;
	for (const std::string &l : spec_.buttons) {
		widths.push_back(std::clamp(measure_text(l, font).width + 32, 84, 220));
		buttons_w += widths.back();
	}
	buttons_w += kButtonGap * static_cast<int>(widths.size() - 1);
	int body_w = 0;
	for (size_t s = 0, e; s <= spec_.body.size() && !spec_.body.empty(); s = e + 1) {
		e = spec_.body.find('\n', s);
		if (e == std::string::npos)
			e = spec_.body.size();
		body_w = std::max(body_w, measure_text(spec_.body.substr(s, e - s), font).width);
	}
	int inner = std::clamp(std::max({buttons_w, text_x + measure_text(spec_.title, bold).width,
			text_x + body_w}), kMinWidth, kMaxWidth);
	inner = std::max(inner, buttons_w);  /* (the buttons always fit) */

	/* Heights: the "from" line, then title and body beside the icon, the
	 * field, the buttons. */
	const int from_h = measure_text("Ag", small).height;
	const int col_w = inner - text_x;
	int title_h = 0, body_h = 0;
	for (const std::string &l : wrap_text(spec_.title, bold, col_w)) {
		(void)l;
		title_h += measure_text("Ag", bold).height + 2;
	}
	if (spec_.title.empty())
		title_h = 0;
	body_h = static_cast<int>(body_lines(spec_.body, font, col_w).size()) * (line_h + 2);
	int block_h = std::max(title_h + (body_h > 0 ? 4 + body_h : 0), icon_ ? kIcon : 0);
	int field_h = spec_.field ? line_h + 14 : 0;
	int height = kPad + from_h + kGap + block_h + (spec_.field ? kGap + 4 + field_h : 0) + kGap + 8 +
			bh + kPad;
	rect_.width = kEdge + inner + 2 * kPad;
	rect_.height = height;
	int off = kCascade * (cascade % 6);
	rect_.x = b.x + (b.width - rect_.width) / 2 + off;
	rect_.y = b.y + (b.height - rect_.height) / 2 + off;
	rect_.x = std::clamp(rect_.x, b.x, std::max(b.x, b.x + b.width - rect_.width));
	rect_.y = std::clamp(rect_.y, b.y, std::max(b.y, b.y + b.height - rect_.height));

	const int left = kEdge + kPad;
	close_ = {rect_.width - kPad - from_h - 4, kPad - 4, from_h + 8, from_h + 8};
	if (spec_.field)
		field_ = {left, kPad + from_h + kGap + block_h + kGap + 4, inner, field_h};
	int by = rect_.height - kPad - bh;
	int bx = rect_.width - kPad;
	buttons_.resize(widths.size());
	for (size_t i = widths.size(); i-- > 0;) {
		bx -= widths[i];
		buttons_[i] = {bx, by, widths[i], bh};
		bx -= kButtonGap;
	}

	tree_ = wlr_scene_tree_create(&server_->scene->tree);
	wlr_scene_node_raise_to_top(&tree_->node);
	session_lock_keep_on_top(server_);
	canvas_ = std::make_unique<SceneCanvas>(tree_, rect_.width, rect_.height, scale_);
	canvas_->set_position(rect_.x, rect_.y);
	render();
	wlr_log(WLR_INFO, "wb-script-card open %s: %s at %d,%d %dx%d", spec_.from.c_str(),
			spec_.title.c_str(), rect_.x, rect_.y, rect_.width, rect_.height);
}

ScriptCard::~ScriptCard() {
	wlr_log(WLR_INFO, "wb-script-card close %s", spec_.title.c_str());
	canvas_.reset();
	if (tree_ != nullptr)
		wlr_scene_node_destroy(&tree_->node);
}

void ScriptCard::raise() {
	wlr_scene_node_raise_to_top(&tree_->node);
	session_lock_keep_on_top(server_);
}

bool ScriptCard::contains(double x, double y) const {
	return inside(rect_, x, y);
}

int ScriptCard::hit(double x, double y) const {
	double lx = x - rect_.x, ly = y - rect_.y;
	if (inside(close_, lx, ly))
		return kClose;
	if (spec_.field && inside(field_, lx, ly))
		return kField;
	for (size_t i = 0; i < buttons_.size(); ++i)
		if (inside(buttons_[i], lx, ly))
			return static_cast<int>(i);
	return kNone;
}

void ScriptCard::set_has_keys(bool keys) {
	if (keys != keys_) {
		keys_ = keys;
		render();
	}
}

ScriptCard::Result ScriptCard::on_key(uint32_t sym, bool plain) {
	const int n = static_cast<int>(buttons_.size());
	switch (sym) {
	case XKB_KEY_Escape:
		return {true, 0};
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		return {true, chosen_ + 1};
	case XKB_KEY_Tab:
	case XKB_KEY_Right:
		chosen_ = (chosen_ + 1) % n;
		render();
		return {true, -1};
	case XKB_KEY_ISO_Left_Tab:
	case XKB_KEY_Left:
		chosen_ = (chosen_ + n - 1) % n;
		render();
		return {true, -1};
	default:
		break;
	}
	if (!spec_.field) {
		if (sym == XKB_KEY_space)
			return {true, chosen_ + 1};
		return {};
	}
	if (!field_key(spec_.text, sym, plain, kMaxText))
		return {};
	render();
	return {true, -1};
}

ScriptCard::Result ScriptCard::on_press(double x, double y) {
	if (!contains(x, y))
		return {};
	int h = hit(x, y);
	if (h == kClose)
		return {true, 0};
	if (h >= 0)
		return {true, h + 1};
	return {true, -1};  /* (the card's, answering nothing: it has the keys) */
}

void ScriptCard::on_motion(double x, double y) {
	int h = contains(x, y) ? hit(x, y) : kNone;
	if (h != hover_) {
		hover_ = h;
		render();
	}
}

void ScriptCard::render() {
	if (canvas_ == nullptr)
		return;
	cairo_t *cr = canvas_->cr();
	paint_panel(cr, rect_.width, rect_.height, style_.panel);
	const FontSpec &font = style_.item_text.font;
	FontSpec bold = font;
	bold.size_pt = font.size_pt * 12 / 10;
	bold.weight = 700;
	FontSpec small = font;
	small.size_pt = font.size_pt * 9 / 10;
	const StateStyle &normal = style_.item.for_state(WidgetState::Normal);
	const int line_h = measure_text("Ag", font).height;
	const int from_h = measure_text("Ag", small).height;
	const int border = std::max(style_.panel.border.width, 0);

	/* The script's edge, inside the panel's border. */
	paint_rect(cr, border, border, kEdge, rect_.height - 2 * border, kAccent);

	const int left = kEdge + kPad;
	const int right = rect_.width - kPad;
	int y = kPad;
	/* Where it came from, first: a script, not Waybox. */
	std::string from = "From the script " + spec_.from;
	paint_text(cr, left, y, from, with_alpha(normal.fg, 0.65), small, close_.x - left - 8);
	/* Its close button: a small x, answering 0. */
	{
		const Rect &c = close_;
		if (hover_ == kClose)
			paint_rect(cr, c.x, c.y, c.width, c.height, with_alpha(normal.fg, 0.12));
		Color x = with_alpha(normal.fg, hover_ == kClose ? 0.9 : 0.6);
		double m = c.width * 0.32;
		cairo_set_source_rgba(cr, x.r / 255.0, x.g / 255.0, x.b / 255.0, x.a / 255.0);
		cairo_set_line_width(cr, 1.5);
		cairo_move_to(cr, c.x + m, c.y + m);
		cairo_line_to(cr, c.x + c.width - m, c.y + c.height - m);
		cairo_move_to(cr, c.x + c.width - m, c.y + m);
		cairo_line_to(cr, c.x + m, c.y + c.height - m);
		cairo_stroke(cr);
	}
	y += from_h + kGap;

	int top = y;
	if (icon_) {
		int iw = cairo_image_surface_get_width(icon_.get());
		int ih = cairo_image_surface_get_height(icon_.get());
		if (iw > 0 && ih > 0) {
			double s = static_cast<double>(kIcon) / std::max(iw, ih);
			cairo_save(cr);
			cairo_translate(cr, left, y);
			cairo_scale(cr, s, s);
			if (spec_.icon.find("-symbolic") != std::string::npos) {
				cairo_set_source_rgba(cr, normal.fg.r / 255.0, normal.fg.g / 255.0,
						normal.fg.b / 255.0, normal.fg.a / 255.0);
				cairo_mask_surface(cr, icon_.get(), 0, 0);
			} else {
				cairo_set_source_surface(cr, icon_.get(), 0, 0);
				cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
				cairo_paint(cr);
			}
			cairo_restore(cr);
		}
	}
	const int tx = left + (icon_ ? kIcon + 12 : 0);
	const int tw = right - tx;
	if (!spec_.title.empty())
		for (const std::string &l : wrap_text(spec_.title, bold, tw)) {
			paint_text(cr, tx, y, l, normal.fg, bold, tw);
			y += measure_text("Ag", bold).height + 2;
		}
	std::vector<std::string> body = body_lines(spec_.body, font, tw);
	if (!body.empty()) {
		y += 4;
		for (const std::string &l : body) {
			paint_text(cr, tx, y, l, with_alpha(normal.fg, 0.82), font, tw);
			y += line_h + 2;
		}
	}
	y = std::max(y, top + (icon_ ? kIcon : 0));

	if (spec_.field) {
		const Rect &f = field_;
		paint_rect(cr, f.x, f.y, f.width, f.height, with_alpha(normal.fg, 0.08));
		stroke(cr, f, keys_ ? kAccent : with_alpha(normal.fg, hover_ == kField ? 0.55 : 0.35),
				keys_ ? 2.0 : 1.0);
		const int px = f.x + 8, py = f.y + (f.height - line_h) / 2;
		const int pw = f.width - 16;
		if (spec_.text.empty()) {
			if (!spec_.placeholder.empty())
				paint_text(cr, px, py, spec_.placeholder, with_alpha(normal.fg, 0.45), font, pw);
		} else {
			/* (the text's end shown, as it's typed) */
			std::string shown = spec_.text;
			while (shown.size() > 1 && measure_text(shown, font).width > pw - 4) {
				size_t cut = 1;
				while (cut < shown.size() && (static_cast<unsigned char>(shown[cut]) & 0xC0) == 0x80)
					++cut;
				shown.erase(0, cut);
			}
			paint_text(cr, px, py, shown, normal.fg, font, pw);
		}
		if (keys_) {
			int cx = px + (spec_.text.empty() ? 0
					: std::min(measure_text(spec_.text, font).width, pw - 4)) + 1;
			paint_rect(cr, cx, py, 1.5, line_h, normal.fg);
		}
	}

	/* The buttons, at the bottom right: the default filled in the accent,
	 * the others outlined; the one Return presses framed while the card
	 * has the keys; each lighter under the pointer. */
	for (size_t i = 0; i < buttons_.size(); ++i) {
		const Rect &r = buttons_[i];
		bool is_default = static_cast<int>(i) + 1 == spec_.default_button;
		bool hovered = hover_ == static_cast<int>(i);
		Color fg = is_default ? kOnAccent : normal.fg;
		if (is_default) {
			paint_rect(cr, r.x, r.y, r.width, r.height, kAccent);
			if (hovered)
				paint_rect(cr, r.x, r.y, r.width, r.height, Color{0xFF, 0xFF, 0xFF, 40});
		} else {
			if (hovered)
				paint_rect(cr, r.x, r.y, r.width, r.height, with_alpha(normal.fg, 0.12));
			stroke(cr, r, with_alpha(normal.fg, 0.45), 1.0);
		}
		if (keys_ && static_cast<int>(i) == chosen_) {
			Rect ring{r.x - 3, r.y - 3, r.width + 6, r.height + 6};
			stroke(cr, ring, kAccent, 2.0);
		}
		TextExtents t = measure_text(spec_.buttons[i], font);
		paint_text(cr, r.x + std::max((r.width - t.width) / 2.0, 8.0), r.y + (r.height - t.height) / 2.0,
				spec_.buttons[i], fg, font, r.width - 16);
	}
	canvas_->commit();
	wlr_scene_buffer_set_opacity(canvas_->node(),
			static_cast<float>(std::clamp(style_.panel.opacity, 0.1, 1.0)));
}

}  // namespace wb
