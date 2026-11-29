#pragma once

/* Owning handles for GLib's C objects: each frees its object its own way
 * when it goes, and moves rather than copies.
 *
 *   wb::GCharPtr path{g_find_program_in_path("foot")};   // g_free
 *   wb::GObjectPtr<GDBusConnection> bus{g_bus_get_sync(...)};  // one reference
 *   wb::GVariantPtr r{g_dbus_connection_call_sync(...)};
 *   wb::GErrorPtr err;  some_call(..., wb::out_ptr(err));
 *
 * Each adopts what it's given: give it what the call returns as "transfer
 * full", never a borrowed ("transfer none") pointer. To keep a borrowed one,
 * take a reference first: wb::GObjectPtr<T>{wb::ref(p)}, or
 * wb::GVariantPtr{g_variant_ref_sink(v)} for a floating variant. */

#include <glib-object.h>
#include <glib.h>

#include <cstdarg>
#include <memory>
#include <string>

namespace wb {

namespace glib_detail {

template <auto Free>
struct Deleter {
	template <class T>
	void operator()(T *p) const {
		Free(p);
	}
};

}  // namespace glib_detail

/* Memory g_free()s: a string, or an array whose items it doesn't own
 * (g_variant_get_strv's: GPtr<const char *>). */
template <class T>
using GPtr = std::unique_ptr<T, glib_detail::Deleter<g_free>>;
using GCharPtr = GPtr<char>;
using GStrvPtr = std::unique_ptr<char *, glib_detail::Deleter<g_strfreev>>;
using GErrorPtr = std::unique_ptr<GError, glib_detail::Deleter<g_error_free>>;
using GVariantPtr = std::unique_ptr<GVariant, glib_detail::Deleter<g_variant_unref>>;
using GVariantIterPtr = std::unique_ptr<GVariantIter, glib_detail::Deleter<g_variant_iter_free>>;
using GBytesPtr = std::unique_ptr<GBytes, glib_detail::Deleter<g_bytes_unref>>;
using GKeyFilePtr = std::unique_ptr<GKeyFile, glib_detail::Deleter<g_key_file_unref>>;
using GDateTimePtr = std::unique_ptr<GDateTime, glib_detail::Deleter<g_date_time_unref>>;

/* One reference to a GObject (a GFile, GDBusConnection, GSubprocess...). */
template <class T>
using GObjectPtr = std::unique_ptr<T, glib_detail::Deleter<g_object_unref>>;

/* A new reference to a borrowed object, to adopt: GObjectPtr<T>{ref(p)}. */
template <class T>
T *ref(T *object) {
	return object != nullptr ? static_cast<T *>(g_object_ref(object)) : nullptr;
}

/* For GLib's out parameters (GError **, gchar **): what the call stores is
 * adopted by `owner` once the full expression ends (C++23's std::out_ptr,
 * which C++20 doesn't have). `owner` is emptied first. */
template <class Owner>
class OutPtr {
public:
	explicit OutPtr(Owner &owner) : owner_(owner) { owner_.reset(); }
	OutPtr(const OutPtr &) = delete;
	OutPtr &operator=(const OutPtr &) = delete;
	~OutPtr() { owner_.reset(raw_); }
	operator typename Owner::pointer *() { return &raw_; }

private:
	Owner &owner_;
	typename Owner::pointer raw_ = nullptr;
};

template <class Owner>
OutPtr<Owner> out_ptr(Owner &owner) {
	return OutPtr<Owner>(owner);
}

/* g_strdup_printf's text as a std::string: for translated text, whose
 * formats are printf's (gettext's c-format, positional arguments). Its
 * format is checked as printf's is (G_GNUC_PRINTF; _() keeps that). */
G_GNUC_PRINTF(1, 2) inline std::string printf_string(const char *format, ...) {
	va_list args;
	va_start(args, format);
	GCharPtr text(g_strdup_vprintf(format, args));
	va_end(args);
	return text ? std::string(text.get()) : std::string();
}

/* The same for Pango markup: the arguments escaped (g_markup_printf_escaped),
 * the format not. */
G_GNUC_PRINTF(1, 2) inline std::string markup_printf(const char *format, ...) {
	va_list args;
	va_start(args, format);
	GCharPtr text(g_markup_vprintf_escaped(format, args));
	va_end(args);
	return text ? std::string(text.get()) : std::string();
}

/* Text made safe to put in markup ("<" as "&lt;"). */
inline std::string markup_escape(const std::string &text) {
	return GCharPtr(g_markup_escape_text(text.c_str(), static_cast<gssize>(text.size()))).get();
}

}  // namespace wb
