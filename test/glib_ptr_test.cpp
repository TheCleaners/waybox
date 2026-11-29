#include "wb_test.hpp"

#include "waybox/glib_ptr.hpp"

#include <string>

namespace {

/* A new object, and a weak pointer that's nulled when it goes. */
GObject *watched(GObject **seen) {
	auto *o = static_cast<GObject *>(g_object_new(G_TYPE_OBJECT, nullptr));
	*seen = o;
	g_object_add_weak_pointer(o, reinterpret_cast<gpointer *>(seen));
	return o;
}

/* A GError, as a failing call stores one. */
gboolean fails(GError **error) {
	g_set_error_literal(error, G_FILE_ERROR, G_FILE_ERROR_NOENT, "no such thing");
	return FALSE;
}

}  // namespace

WB_TEST(glib_ptr_frees_what_it_holds) {
	/* An object's last reference goes with the handle: a weak pointer
	 * sees it go. */
	GObject *seen = nullptr;
	{
		wb::GObjectPtr<GObject> o(watched(&seen));
		WB_CHECK(seen != nullptr);
	}
	WB_CHECK(seen == nullptr);

	/* ref(): a borrowed object kept with a reference of its own: it
	 * outlives the borrowed one, and goes with the handle. */
	GObject *kept_seen = nullptr;
	GObject *borrowed = watched(&kept_seen);
	{
		wb::GObjectPtr<GObject> kept(wb::ref(borrowed));
		g_object_unref(borrowed);  /* the lender's reference */
		WB_CHECK(kept_seen != nullptr);
	}
	WB_CHECK(kept_seen == nullptr);
	WB_CHECK(wb::ref(static_cast<GObject *>(nullptr)) == nullptr);

	/* A floating variant, sunk, then held. */
	wb::GVariantPtr v(g_variant_ref_sink(g_variant_new_string("hi")));
	WB_CHECK(std::string(g_variant_get_string(v.get(), nullptr)) == "hi");
}

WB_TEST(glib_ptr_out_parameters) {
	wb::GErrorPtr err;
	WB_CHECK(!fails(wb::out_ptr(err)));
	WB_CHECK(err && std::string(err->message) == "no such thing");
	/* Used again: the old error freed first (out_ptr empties its owner),
	 * as GLib wants an empty GError ** going in. */
	WB_CHECK(!fails(wb::out_ptr(err)));
	WB_CHECK(err != nullptr);

	wb::GStrvPtr argv;
	WB_CHECK(g_shell_parse_argv("prog --flag 'two words'", nullptr, wb::out_ptr(argv), nullptr));
	WB_CHECK(argv && g_strv_length(argv.get()) == 3 && std::string(argv.get()[2]) == "two words");
}

WB_TEST(glib_ptr_printf_string) {
	WB_CHECK(wb::printf_string("%s has %d", "foot", 3) == "foot has 3");
	/* positional, as translations reorder them */
	WB_CHECK(wb::printf_string("%2$s, %1$s", "a", "b") == "b, a");
	wb::GCharPtr text(g_strdup("kept"));
	WB_CHECK(std::string(text.get()) == "kept");
}

WB_TEST(glib_ptr_markup) {
	/* the arguments escaped, the format not */
	WB_CHECK(wb::markup_printf("<b>%s</b> & %d", "a<b>&c", 2) == "<b>a&lt;b&gt;&amp;c</b> & 2");
	WB_CHECK(wb::markup_escape("Tom & \"Jerry\" <3") == "Tom &amp; &quot;Jerry&quot; &lt;3");
	WB_CHECK(wb::markup_escape("") == "");
}
