#ifndef WB_FIND_PTR_HPP
#define WB_FIND_PTR_HPP

/*
 * The first element of a range equal to `value` (through `proj`, as
 * std::ranges::find takes it), or nullptr: for a lookup whose answer is
 * the element itself.
 *
 *   const Menu *m = wb::find_ptr(menus, id, &Menu::id);
 *
 * The range is taken by lvalue reference, so the pointer can't outlive a
 * temporary it points into.
 */
#include <algorithm>
#include <functional>
#include <memory>
#include <ranges>

namespace wb {

template <std::ranges::forward_range R, class T, class Proj = std::identity>
constexpr auto find_ptr(R &range, const T &value, Proj proj = {})
		-> decltype(std::addressof(*std::ranges::begin(range))) {
	auto it = std::ranges::find(range, value, std::move(proj));
	return it == std::ranges::end(range) ? nullptr : std::addressof(*it);
}

}  // namespace wb

#endif
