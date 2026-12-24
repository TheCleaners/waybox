#include "wb_test.hpp"

#include "waybox/edge_tiling.hpp"
#include "waybox/enum_names.hpp"
#include "waybox/geometry_actions.hpp"
#include "waybox/integrations.hpp"
#include "waybox/mousebind.hpp"
#include "waybox/page_protocol.hpp"
#include "waybox/placement.hpp"
#include "waybox/style.hpp"
#include "waybox/theme.hpp"

#include <string>
#include <unordered_set>

namespace {

/* What every table owes: each row's name reads back to its value; each
 * value's written name (its first row) reads back to it; no name is in
 * two rows. Returns how many rows broke one. */
template <wb::NamedEnum E>
int table_faults() {
	int faults = 0;
	std::unordered_set<std::string> seen;
	for (const auto &[value, name] : wb::EnumNames<E>::table) {
		if (wb::enum_from_name<E>(name) != value)
			++faults;
		if (wb::enum_from_name<E>(wb::enum_name(value)) != value)
			++faults;
		if (!seen.insert(std::string(name)).second)
			++faults;
	}
	return faults;
}

}  // namespace

WB_TEST(enum_tables_round_trip) {
	WB_CHECK(table_faults<wb::TileZone>() == 0);
	WB_CHECK(table_faults<wb::EdgeDir>() == 0);
	WB_CHECK(table_faults<wb::Dir8>() == 0);
	WB_CHECK(table_faults<wb::Justify>() == 0);
	WB_CHECK(table_faults<wb::FontPlace>() == 0);
	WB_CHECK(table_faults<wb::MouseContext>() == 0);
	WB_CHECK(table_faults<wb::MouseEvent>() == 0);
	WB_CHECK(table_faults<wb::OptionType>() == 0);
	WB_CHECK(table_faults<wb::PlacementPolicy>() == 0);
	WB_CHECK(table_faults<wb::OsdPosition>() == 0);
	WB_CHECK(table_faults<wb::SubmenuOpen>() == 0);
	WB_CHECK(table_faults<wb::SwitcherOrder>() == 0);
	WB_CHECK(table_faults<wb::page::Kind>() == 0);
}

WB_TEST(enum_names_aliases_and_case) {
	/* An alias reads; the first row is what's written. */
	WB_CHECK(wb::justify_from_name("centre") == wb::Justify::Center);
	WB_CHECK(wb::enum_name(wb::Justify::Center) == "center");
	/* The tile zones Waybox writes ("top-left") read back, as the older
	 * names (Openbox's "up-left") still do; None isn't read. */
	WB_CHECK(wb::tile_zone_from_name(wb::tile_zone_name(wb::TileZone::TopLeft)) == wb::TileZone::TopLeft);
	WB_CHECK(wb::tile_zone_from_name("up-left") == wb::TileZone::TopLeft);
	WB_CHECK(wb::tile_zone_name(wb::TileZone::None) == "none" && !wb::tile_zone_from_name("none"));
	/* Openbox's font places in any case; the case-sensitive ones exactly. */
	WB_CHECK(wb::font_place_from_name("activeOnScreenDisplay") == wb::FontPlace::OnScreenDisplay);
	WB_CHECK(wb::mouse_event_from_name("DoubleClick") == wb::MouseEvent::DoubleClick &&
			wb::mouse_event_from_name("doubleclick") == wb::MouseEvent::DoubleClick);
	/* Type= falls back to text. */
	WB_CHECK(wb::option_type_from_name("colour") == wb::OptionType::Color &&
			wb::option_type_from_name("nonsense") == wb::OptionType::Text);
	WB_CHECK(std::string(wb::page::kind_name(wb::page::Kind::Sections)) == "sections");
	/* Usable at compile time. */
	static_assert(wb::enum_from_name<wb::SwitcherOrder>("spatial") == wb::SwitcherOrder::Spatial);
}
