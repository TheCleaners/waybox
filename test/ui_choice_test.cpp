#include "wb_test.hpp"

#include "../agent/ui_choice.hpp"

using namespace wb::agent;

using Ids = std::vector<std::string>;

/* The chosen first, in order; the rest after, as they came; one not
 * there skipped. */
WB_TEST(ui_choice_order) {
	UiChoice c;
	std::vector<std::string> notes;
	c.apply("[Agent UI]\nask = org.b.Ui ; org.gone.Ui;org.waybox.AgentUI\n", notes);
	WB_CHECK(notes.empty());
	Ids ids{"org.a.Ui", "org.b.Ui", "org.c.Ui", "org.waybox.AgentUI"};
	WB_CHECK(c.order("ask", ids) == (Ids{"org.b.Ui", "org.waybox.AgentUI", "org.a.Ui", "org.c.Ui"}));
	WB_CHECK(c.order("form", ids) == ids);
	WB_CHECK(!c.off("ask") && !c.off("form"));
}

/* off; the user's file over a distribution's, key by key; an empty value
 * back to no choice. */
WB_TEST(ui_choice_off_and_layers) {
	UiChoice c;
	std::vector<std::string> notes;
	c.apply("[Agent UI]\nprogress=off\nask=org.b.Ui\nchoose=org.b.Ui\n", notes);
	c.apply("[Agent UI]\nask=off\nchoose=\nnotify=off\npick_file=off\n", notes);
	WB_CHECK(notes.empty());
	WB_CHECK(c.off("progress") && c.off("ask") && c.off("notify") && c.off("pick_file"));
	WB_CHECK(c.order("choose", Ids{"org.a.Ui", "org.b.Ui"}) == (Ids{"org.a.Ui", "org.b.Ui"}));
	c.apply("[Agent UI]\nask=org.b.Ui\n", notes);
	WB_CHECK(!c.off("ask"));
}

/* What's wrong is said and ignored. */
WB_TEST(ui_choice_notes) {
	UiChoice c;
	std::vector<std::string> notes;
	c.apply("[Agent UI]\nsing=off\nnotify=org.b.Ui\n[Other]\nask=off\n", notes);
	WB_CHECK(notes.size() == 2);
	WB_CHECK(c.kinds.empty());
	WB_CHECK(ui_choice_by_provider("ask") && !ui_choice_by_provider("notify") && !ui_choice_by_provider("sing"));
}
