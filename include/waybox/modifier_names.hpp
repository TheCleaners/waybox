#ifndef WB_MODIFIER_NAMES_HPP
#define WB_MODIFIER_NAMES_HPP

/*
 * The modifiers of key="W-S-a" and button="A-Left": Openbox's names, in any
 * case, and Waybox's own (Caps, Ctrl, Logo). One reader for the key and mouse
 * bindings and for wbconf, which shows and compares what Waybox binds.
 *
 * The bits mirror WLR_MODIFIER_* (the xkb modifiers' order; config.cpp
 * static_asserts it), so this needs no wlroots.
 */
#include <cstdint>
#include <optional>
#include <string_view>

#include "waybox/enum_names.hpp"

namespace wb {

enum class Modifier : uint32_t {
	Shift = 1u << 0,
	Caps = 1u << 1,
	Ctrl = 1u << 2,
	Alt = 1u << 3,
	Mod2 = 1u << 4,
	Mod3 = 1u << 5,
	Logo = 1u << 6,
	Mod5 = 1u << 7,
};

template <>
struct EnumNames<Modifier> {
	static constexpr bool ignore_case = true;
	static constexpr std::pair<Modifier, std::string_view> table[] = {
		{Modifier::Shift, "S"}, {Modifier::Shift, "Shift"},
		{Modifier::Caps, "Caps"},
		{Modifier::Ctrl, "C"}, {Modifier::Ctrl, "Ctrl"}, {Modifier::Ctrl, "Control"},
		/* (Meta is on Alt's modifier and Hyper on Super's in the usual
		 * keymaps, which is what Openbox finds there) */
		{Modifier::Alt, "A"}, {Modifier::Alt, "Alt"}, {Modifier::Alt, "Mod1"},
		{Modifier::Alt, "M"}, {Modifier::Alt, "Meta"},
		{Modifier::Mod2, "Mod2"},
		{Modifier::Mod3, "Mod3"},
		{Modifier::Logo, "W"}, {Modifier::Logo, "Super"}, {Modifier::Logo, "Mod4"},
		{Modifier::Logo, "Logo"}, {Modifier::Logo, "H"}, {Modifier::Logo, "Hyper"},
		{Modifier::Mod5, "Mod5"},
	};
};

inline std::optional<Modifier> modifier_from_name(std::string_view name) {
	return enum_from_name<Modifier>(name);
}

}  // namespace wb

#endif /* WB_MODIFIER_NAMES_HPP */
