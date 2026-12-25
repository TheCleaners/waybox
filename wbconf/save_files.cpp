/*
 * What a save writes, kept first (#243): every file and GSettings key Save &
 * Apply changes goes through here, so the history has it as it was and the
 * save can be undone (history_window.cpp). Where the history can't be
 * written (a full disk, a folder that isn't the user's), the file is kept
 * beside itself as FILE.bak, as wbconf did before it had one, and the
 * save's message says so. Neither possible: the file isn't written.
 */
#include "wbconf_ui.hpp"

#include <cerrno>
#include <cstring>
#include <memory>
#include <unistd.h>

#include "waybox/atomic_file.hpp"
#include "waybox/glib_ptr.hpp"

namespace wbconf {

namespace H = wb::history;

namespace {

/* Why this save couldn't be kept in the history ("" when it could). */
std::string not_kept;

/* "SCHEMA KEY": a GSettings key, if this system has it. */
struct Key {
	wb::GObjectPtr<GSettings> settings;
	std::string key;
};

std::optional<Key> find_key(const std::string &name) {
	size_t space = name.find(' ');
	GSettingsSchemaSource *source = g_settings_schema_source_get_default();
	if (space == std::string::npos || source == nullptr)
		return std::nullopt;
	std::string schema = name.substr(0, space), key = name.substr(space + 1);
	GSettingsSchema *found = g_settings_schema_source_lookup(source, schema.c_str(), TRUE);
	if (found == nullptr)
		return std::nullopt;
	bool has = g_settings_schema_has_key(found, key.c_str()) != FALSE;
	g_settings_schema_unref(found);
	if (!has)
		return std::nullopt;
	return Key{wb::GObjectPtr<GSettings>(g_settings_new(schema.c_str())), key};
}

/* The user's own value, as GVariant text; none: the default applies. */
H::Now read_setting(const H::Item &item) {
	auto k = find_key(item.name);
	if (!k)
		return {H::Now::Kind::Unreadable, {}, _("this system doesn't have it")};
	wb::GVariantPtr v(g_settings_get_user_value(k->settings.get(), k->key.c_str()));
	if (!v)
		return {};
	wb::GCharPtr text(g_variant_print(v.get(), TRUE));
	return {H::Now::Kind::Present, {text.get(), 0}, ""};
}

bool write_setting(const H::Item &item, const std::optional<H::Content> &content,
		std::string *error) {
	auto k = find_key(item.name);
	if (!k || !g_settings_is_writable(k->settings.get(), k->key.c_str())) {
		*error = item.name + ": " + (k ? _("it can't be changed") : _("this system doesn't have it"));
		return false;
	}
	if (!content) {
		g_settings_reset(k->settings.get(), k->key.c_str());
	} else {
		wb::GErrorPtr err;
		wb::GVariantPtr v(g_variant_parse(nullptr, content->text.c_str(), nullptr, nullptr,
				wb::out_ptr(err)));
		if (!v || !g_settings_set_value(k->settings.get(), k->key.c_str(), v.get())) {
			*error = item.name + ": " + (err ? err->message : _("it can't be changed"));
			return false;
		}
	}
	g_settings_sync();
	return true;
}

H::Store store() {
	H::Store files = H::file_store();
	return {[files](const H::Item &i) {
				return i.kind == H::Item::Kind::File ? files.read(i) : read_setting(i);
			},
			[files](const H::Item &i, const std::optional<H::Content> &c, std::string *e) {
				return i.kind == H::Item::Kind::File ? files.write(i, c, e)
						: write_setting(i, c, e);
			}};
}

/* The file beside itself as FILE.bak, as private as it is. */
bool keep_beside(const std::string &target, std::string *error) {
	H::Now now = H::file_store().read({H::Item::Kind::File, target, target, {}, {}});
	if (now.kind == H::Now::Kind::Missing)
		return true;
	if (now.kind == H::Now::Kind::Unreadable) {
		*error = target + ": " + now.error;
		return false;
	}
	return wb::write_file_atomic(target + ".bak", now.content.text, error, now.content.mode);
}

}  // namespace

H::History &save_history() {
	static H::History history(std::string(g_get_user_state_dir()) + "/wbconf/history", store());
	return history;
}

void begin_save(H::Save::Kind kind) {
	not_kept.clear();
	save_history().begin(kind);
}

std::string end_save(std::vector<wb::ChangeItem> words) {
	save_history().finish(std::move(words));
	return std::exchange(not_kept, "");
}

bool keep_file(const std::string &path, std::string *error) {
	if (!save_history().open())
		return true;  /* not a save: wbconf's own notes */
	std::string why, ignored;
	if (save_history().keep(H::Item::Kind::File, path, &why))
		return true;
	if (!keep_beside(H::resolve_links(path), error != nullptr ? error : &ignored))
		return false;
	not_kept = why;
	return true;
}

void keep_setting(const char *schema, const char *key) {
	std::string why;
	if (save_history().open() && !save_history().keep(H::Item::Kind::Setting,
			std::string(schema) + " " + key, &why))
		not_kept = why;
}

bool write_file_atomic(const std::string &path, const std::string &text, std::string *error) {
	/* Written where a link leads, the link kept (dotfile managers). */
	return keep_file(path, error) && wb::write_file_atomic(H::resolve_links(path), text, error);
}

std::optional<std::string> file_text(const std::string &path) {
	wb::GCharPtr text;
	gsize len = 0;
	if (!g_file_get_contents(path.c_str(), wb::out_ptr(text), &len, nullptr))
		return std::nullopt;
	return std::string(text.get(), len);
}

bool remove_file(const std::string &path, std::string *error) {
	if (!keep_file(path, error))
		return false;
	if (unlink(path.c_str()) != 0 && errno != ENOENT) {
		*error = std::string(_("couldn't remove ")) + path + ": " + strerror(errno);
		return false;
	}
	return true;
}

void keep_rc_saves() {
	/* rc.xml: by Save & Apply, or on its own by the monitor settings no one
	 * confirmed, put back (monitors.cpp). */
	static bool own = false;
	wb::RcDocument::set_keeper({
		.before = [](const std::string &path, std::string *error) {
			own = !save_history().open();
			if (own)
				begin_save(H::Save::Kind::Reverted);
			return keep_file(path, error);
		},
		.after = [] {
			if (std::exchange(own, false))
				end_save({{_("Monitors"), "", ""}});
		},
	});
}

}  // namespace wbconf
