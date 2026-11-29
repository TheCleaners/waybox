#include "wb_test.hpp"

#include "waybox/glib_ptr.hpp"

#include <string>

namespace {

/* An object's reference count (GObject's own field: for tests only). */
unsigned refs(GObject *o) {
	return g_atomic_int_get(&o->ref_count);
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
		wb::GObjectPtr<GObject> o(static_cast<GObject *>(g_object_new(G_TYPE_OBJECT, nullptr)));
		seen = o.get();
		g_object_add_weak_pointer(seen, reinterpret_cast<gpointer *>(&seen));
		WB_CHECK(refs(o.get()) == 1);
	}
	WB_CHECK(seen == nullptr);

	/* ref(): a borrowed object kept with a reference of its own. */
	GObject *borrowed = static_cast<GObject *>(g_object_new(G_TYPE_OBJECT, nullptr));
	{
		wb::GObjectPtr<GObject> kept(wb::ref(borrowed));
		WB_CHECK(refs(borrowed) == 2);
	}
	WB_CHECK(refs(borrowed) == 1);
	g_object_unref(borrowed);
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
