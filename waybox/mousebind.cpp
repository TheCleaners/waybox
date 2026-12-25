/*
 * Pure parsing/matching for mouse bindings. Depends only on the C++ standard
 * library so it can be linked into the standalone unit test.
 */
#include "waybox/mousebind.hpp"

#include "waybox/modifier_names.hpp"

#include <algorithm>
#include <array>
#include <string>

namespace wb {

namespace {

constexpr uint32_t kCaps = static_cast<uint32_t>(Modifier::Caps);
constexpr uint32_t kMod2 = static_cast<uint32_t>(Modifier::Mod2);

/* Openbox's names, in any case; its numbered buttons are X11's (4 and 5 the
 * wheel, 8 and 9 the side buttons; 6 and 7, scrolling sideways, aren't
 * bindable here). */
std::optional<uint32_t> button_from_token(std::string_view token) {
	static constexpr std::pair<std::string_view, uint32_t> kButtons[] = {
		{"left", MOUSE_BUTTON_LEFT}, {"right", MOUSE_BUTTON_RIGHT},
		{"middle", MOUSE_BUTTON_MIDDLE}, {"up", MOUSE_BUTTON_UP}, {"down", MOUSE_BUTTON_DOWN},
		{"button1", MOUSE_BUTTON_LEFT}, {"button2", MOUSE_BUTTON_MIDDLE},
		{"button3", MOUSE_BUTTON_RIGHT}, {"button4", MOUSE_BUTTON_UP},
		{"button5", MOUSE_BUTTON_DOWN}, {"button8", 0x113 /* BTN_SIDE */},
		{"button9", 0x114 /* BTN_EXTRA */},
	};
	std::string low(token);
	std::ranges::transform(low, low.begin(), enum_names_detail::lower);
	auto it = std::ranges::find(kButtons, low, &std::pair<std::string_view, uint32_t>::first);
	return it != std::end(kButtons) ? std::optional(it->second) : std::nullopt;
}

}  // namespace

std::optional<MouseButtonSpec> parse_mouse_button(std::string_view spec) {
	uint32_t modifiers = 0;
	std::optional<uint32_t> button;

	std::size_t start = 0;
	while (start <= spec.size()) {
		std::size_t dash = spec.find('-', start);
		std::string_view token = spec.substr(
				start, dash == std::string_view::npos ? std::string_view::npos
				                                       : dash - start);
		const bool is_last = dash == std::string_view::npos;

		if (is_last) {
			button = button_from_token(token);
			if (!button)
				return std::nullopt;
			break;
		}
		/* A non-final token must be a modifier. */
		std::optional<Modifier> mod = modifier_from_name(token);
		if (!mod)
			return std::nullopt;
		modifiers |= static_cast<uint32_t>(*mod);
		start = dash + 1;
	}

	if (!button)
		return std::nullopt;
	return MouseButtonSpec{modifiers, *button};
}

bool mouse_context_matches(MouseContext binding, MouseContext actual) {
	if (binding == actual)
		return true;
	auto is_desktop = [](MouseContext c) {
		return c == MouseContext::Root || c == MouseContext::Desktop;
	};
	/* As in Openbox: Desktop covers the empty desktop and desktop windows
	 * (here: a background- or bottom-layer surface, such as a desktop-icon
	 * program); Root only the empty desktop. So a desktop-icon program gets
	 * its own clicks unless Desktop bindings say otherwise. */
	if (binding == MouseContext::Desktop)
		return is_desktop(actual);
	if (binding == MouseContext::Root)
		return actual == MouseContext::Root;
	if (binding == MouseContext::Frame)
		return !is_desktop(actual);
	return false;
}

bool mouse_binding_matches(const MouseBinding &binding, MouseContext context,
		uint32_t button, uint32_t modifiers, MouseEvent event) {
	constexpr uint32_t kLocks = kCaps | kMod2;
	return mouse_context_matches(binding.context, context) &&
			binding.button == button && binding.event == event &&
			(binding.modifiers & ~kLocks) == (modifiers & ~kLocks);
}

int wheel_notches(int32_t *accum, int32_t value120, bool from_wheel, double delta) {
	if (value120 != 0) {
		if ((*accum < 0) != (value120 < 0))
			*accum = 0;  /* changed direction: drop the old fraction */
		*accum += value120;
		int notches = *accum / 120;
		*accum -= notches * 120;
		return notches;
	}
	if (from_wheel && delta != 0)
		return delta < 0 ? -1 : 1;
	return 0;
}

std::vector<MouseEvent> ClickTracker::press(uint32_t button,
		MouseContext context, uintptr_t target, uint32_t modifiers, double x,
		double y, uint32_t time_ms) {
	(void) time_ms;
	pressed_ = Pressed{button, context, target, modifiers};
	press_x_ = x;
	press_y_ = y;
	dragged_ = false;
	return {MouseEvent::Press};
}

std::vector<MouseEvent> ClickTracker::motion(double x, double y) {
	if (!pressed_ || dragged_)
		return {};
	double dx = x - press_x_, dy = y - press_y_;
	if (dx * dx + dy * dy < kDragThreshold * kDragThreshold)
		return {};
	dragged_ = true;
	last_click_.reset();  /* a drag breaks a double-click */
	return {MouseEvent::Drag};
}

std::vector<MouseEvent> ClickTracker::release(uint32_t button, uint32_t time_ms) {
	if (!pressed_ || pressed_->button != button)
		return {};
	Pressed p = *pressed_;
	pressed_.reset();
	std::vector<MouseEvent> events{MouseEvent::Release};
	if (dragged_)
		return events;
	events.push_back(MouseEvent::Click);
	bool doubled = last_click_ && last_click_->button == p.button &&
			last_click_->target == p.target &&
			last_click_->context == p.context &&
			time_ms - last_click_ms_ <= kDoubleClickMs;
	if (doubled) {
		events.push_back(MouseEvent::DoubleClick);
		last_click_.reset();  /* a third click starts over */
	} else {
		last_click_ = p;
		last_click_ms_ = time_ms;
	}
	return events;
}

void ClickTracker::forget(uintptr_t target) {
	if (pressed_ && pressed_->target == target)
		pressed_.reset();
	if (last_click_ && last_click_->target == target)
		last_click_.reset();
}

}  // namespace wb
