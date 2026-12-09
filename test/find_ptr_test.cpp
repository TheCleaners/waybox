#include "wb_test.hpp"

#include <array>
#include <string>
#include <string_view>
#include <vector>

#include "waybox/find_ptr.hpp"

namespace {

struct Item {
	std::string id;
	int n = 0;
};

struct Named {
	const char *name;
	int value;
};

constexpr std::array<Named, 3> kTable{{{"one", 1}, {"two", 2}, {"two", 22}}};

}  // namespace

WB_TEST(find_ptr_first_match_or_null) {
	std::vector<Item> items{{"a", 1}, {"b", 2}, {"b", 3}};
	Item *b = wb::find_ptr(items, std::string("b"), &Item::id);
	WB_CHECK(b == &items[1]);  /* the first of two */
	WB_CHECK(wb::find_ptr(items, std::string("c"), &Item::id) == nullptr);
	/* Compared as std::ranges::find does: a string_view to the strings. */
	WB_CHECK(wb::find_ptr(items, std::string_view("a"), &Item::id) == &items[0]);
	/* Writable through a non-const range; const through a const one. */
	b->n = 7;
	WB_CHECK(items[1].n == 7);
	const std::vector<Item> &c = items;
	const Item *cb = wb::find_ptr(c, 7, &Item::n);
	WB_CHECK(cb == &items[1]);
	std::vector<Item> none;
	WB_CHECK(wb::find_ptr(none, std::string("a"), &Item::id) == nullptr);
	/* No projection: the elements themselves. */
	std::vector<int> ns{4, 5, 6};
	WB_CHECK(wb::find_ptr(ns, 5) == &ns[1]);
}

WB_TEST(find_ptr_constexpr_table) {
	static_assert(wb::find_ptr(kTable, std::string_view("two"), &Named::name)->value == 2);
	static_assert(wb::find_ptr(kTable, std::string_view("six"), &Named::name) == nullptr);
	WB_CHECK(wb::find_ptr(kTable, std::string("one"), &Named::name) == &kTable[0]);
}
