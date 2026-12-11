#ifndef WB_SCRIPT_UI_HPP
#define WB_SCRIPT_UI_HPP

/*
 * The parts of scripts' level OSD (desktop_popup.hpp) and cards
 * (script_card.hpp) that need no screen: the level bar's measures, a
 * card's field's editing, the boost's color.
 */
#include <cstddef>
#include <cstdint>
#include <string>

#include "waybox/theme.hpp"

namespace wb {

/* A level bar `width` px wide for `level` of `max` (max at least 1; the
 * level within 0..max): the fill up to 100%; with a boost (max above 1),
 * the mark at 100% and the boost's width past it. */
struct LevelBar {
	int fill = 0;
	int mark = 0;   /* 0: no boost possible, no mark */
	int boost = 0;
};
LevelBar level_bar(int width, double level, double max);

/* The boost's color beside the level's `on`: amber, or red where `on` is
 * near amber, so the boost always stands out. */
Color boost_color(const Color &on);

/* A key typed into a card's field (`text` at most `max` bytes): true if
 * it's the field's. BackSpace removes a whole character; a printable
 * key (`plain`: no Ctrl, Alt or Super held) adds its character if it
 * fits. Other keys aren't the field's. */
bool field_key(std::string &text, uint32_t sym, bool plain, size_t max);

}  // namespace wb

#endif /* WB_SCRIPT_UI_HPP */
