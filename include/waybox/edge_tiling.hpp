#ifndef WB_EDGE_TILING_HPP
#define WB_EDGE_TILING_HPP

#include <optional>
#include <span>
#include <string_view>

#include "waybox/enum_names.hpp"
#include "waybox/geometry.hpp"

namespace wb {

/*
 * Edge tiling: drag a window to a monitor edge to tile it there (left or
 * right half, a quarter in a corner, maximized at the top), or use the
 * SnapToEdge action. This is the pure geometry; the live part (preview,
 * applying the tile) is in cursor.cpp and xdg_shell.cpp.
 */
enum class TileZone { None, Left, Right, Top, TopLeft, TopRight, BottomLeft, BottomRight };

/* The zone the pointer at (x, y) is in on `output` (layout coordinates):
 * within `range` pixels of an edge. Near the ends of an edge (a sixth of its
 * length) the zone is the corner quarter. Only outer edges count: an edge
 * that another monitor in `outputs` continues across is not a zone, so
 * dragging from one monitor to the next doesn't tile. */
TileZone edge_zone(int x, int y, const Rect &output, std::span<const Rect> outputs,
		int range);

/* The rectangle a zone covers within `area` (the usable area). Top is the
 * whole area (maximize). */
Rect tile_rect(TileZone zone, const Rect &area);

/* SnapToEdge's <direction>: left, right, up, up-left, up-right, down-left,
 * down-right. ("down", which restores, is handled by the caller.) */
template <>
struct EnumNames<TileZone> {
	static constexpr std::pair<TileZone, std::string_view> table[] = {
		{TileZone::Left, "left"},
		{TileZone::Right, "right"},
		{TileZone::Top, "top"},
		{TileZone::Top, "up"},
		{TileZone::TopLeft, "top-left"},
		{TileZone::TopLeft, "up-left"},
		{TileZone::TopRight, "top-right"},
		{TileZone::TopRight, "up-right"},
		{TileZone::BottomLeft, "bottom-left"},
		{TileZone::BottomLeft, "down-left"},
		{TileZone::BottomRight, "bottom-right"},
		{TileZone::BottomRight, "down-right"},
	};
};
inline std::optional<TileZone> tile_zone_from_name(std::string_view name) { return enum_from_name<TileZone>(name); }

/* A short name for logs: "left", "top-right", ... */
/* (None, which nothing reads: "none") */
inline std::string_view tile_zone_name(TileZone zone) {
	std::string_view n = enum_name(zone);
	return n.empty() ? "none" : n;
}

}  // namespace wb

#endif /* WB_EDGE_TILING_HPP */
