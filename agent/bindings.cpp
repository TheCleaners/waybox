/*
 * Agents bound to profiles (bindings.hpp).
 */
#include "waybox/glib_ptr.hpp"
#include "bindings.hpp"
#include "waybox/platform.hpp"
#include "save_retry.hpp"

#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>   /* explicit_memset (NetBSD) */
#include <strings.h>  /* explicit_bzero (FreeBSD's is here; glibc's in string.h too) */
#include <unistd.h>   /* getentropy */

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <cstddef>
#include <format>
#include <functional>
#include <vector>
#include <memory>
#include <numeric>
#include <ranges>
#include <span>
#include <unordered_map>

#include "waybox/ini_doc.hpp"
#include "waybox/contains.hpp"

namespace wb::agent {

namespace {

constexpr std::string_view kSection = "Binding sha256:";

bool save(std::string *error);

struct Store {
	std::string path, tokens_dir;
	std::unordered_map<std::string, Binding> by_id;
	/* Revoked bindings' token files not removed yet (tried again with
	 * each save; a copy elsewhere works no more anyway: its hash is gone). */
	std::vector<std::string> stale_tokens;
	SaveRetry retry{save};
};

std::unique_ptr<Store> g;

std::string sha256_hex(std::string_view s) {
	wb::GCharPtr h(g_compute_checksum_for_string(G_CHECKSUM_SHA256, s.data(), static_cast<gssize>(s.size())));
	return h.get();
}

/* Equal, in time that doesn't depend on where they differ (every byte
 * looked at: no early exit). */
bool same(std::string_view a, std::string_view b) {
	if (a.size() != b.size())
		return false;
	return std::transform_reduce(a.begin(), a.end(), b.begin(), 0u, std::bit_or<>{},
			[](char x, char y) { return static_cast<unsigned>(static_cast<unsigned char>(x ^ y)); }) == 0;
}

/* base64url, unpadded (RFC 4648 §5). */
std::string base64url(std::span<const std::byte> data) {
	wb::GCharPtr b64(g_base64_encode(reinterpret_cast<const guchar *>(data.data()), data.size()));
	std::string s = b64.get();
	std::ranges::replace(s, '+', '-');
	std::ranges::replace(s, '/', '_');
	std::erase(s, '=');
	return s;
}

/* A label made a file name's start: [a-z0-9-], at most 24. */
std::string slug(std::string_view label) {
	std::string s;
	for (unsigned char c : label | std::views::take(64)) {
		if (std::isalnum(c))
			s += static_cast<char>(std::tolower(c));
		else if (!s.empty() && !s.ends_with('-'))
			s += '-';
	}
	s.resize(std::min<size_t>(s.size(), 24));
	while (s.ends_with('-'))
		s.pop_back();
	return s.empty() ? "agent" : s;
}

int64_t to_int(std::string_view s) {
	int64_t v = 0;
	std::from_chars(s.data(), s.data() + s.size(), v);
	return v;
}

/* Most recent last: the file's and the surfaces' order. */
std::vector<const Binding *> in_order() {
	auto all = g->by_id | std::views::values | std::views::transform([](const Binding &b) { return &b; });
	std::vector<const Binding *> out(all.begin(), all.end());
	std::ranges::sort(out, {}, [](const Binding *b) { return std::pair(b->created, b->id); });
	return out;
}

/* The bindings written (their file replaced whole, or left as it was), and
 * revoked tokens' files removed: false and why if the file couldn't be. */
bool save(std::string *error) {
	std::erase_if(g->stale_tokens, [](const std::string &f) {
		return g_unlink(f.c_str()) == 0 || errno == ENOENT;
	});
	ini::Document doc = ini::Document::parse(
			"# Agents bound to profiles: written by the hub once the compositor's\n"
			"# confirmation said yes. The tokens themselves are only in their files.\n");
	for (const Binding *b : in_order()) {
		std::string sec = std::string(kSection) + b->hash;
		doc.set(sec, "Profile", b->profile);
		doc.set(sec, "Label", b->label);
		doc.set(sec, "Shown", b->shown);
		doc.set(sec, "TokenFile", b->token_file);
		if (!b->integration.empty())
			doc.set(sec, "Integration", b->integration);
		doc.set(sec, "Remote", b->remote ? "true" : "false");
		doc.set(sec, "Created", std::to_string(b->created));
	}
	wb::GCharPtr dir(g_path_get_dirname(g->path.c_str()));
	if (g_mkdir_with_parents(dir.get(), 0700) != 0) {
		*error = std::format("{}: {}", dir.get(), strerror(errno));
		return false;
	}
	std::string text = doc.text();
	wb::GErrorPtr err;
	if (!g_file_set_contents_full(g->path.c_str(), text.c_str(), static_cast<gssize>(text.size()),
			G_FILE_SET_CONTENTS_CONSISTENT, 0600, wb::out_ptr(err))) {
		*error = err->message;
		return false;
	}
	return true;
}

}  // namespace

bool bindings_known_profile(const std::string &p) {
	return p == "safe" || p == "trusted" || p == "full";
}

void bindings_load(const std::string &state_dir, const std::string &config_dir) {
	g = std::make_unique<Store>();
	g->path = state_dir + "/bindings.ini";
	g->tokens_dir = config_dir + "/tokens";
	wb::GCharPtr text;
	gsize len = 0;
	if (!g_file_get_contents(g->path.c_str(), wb::out_ptr(text), &len, nullptr))
		return;
	auto doc = ini::Document::parse(std::string_view(text.get(), len));
	for (const std::string &sec : doc.sections()) {
		if (!sec.starts_with(kSection) || sec.size() != kSection.size() + 64)
			continue;
		std::string profile = doc.get(sec, "Profile").value_or("safe");
		Binding b{
			.id = "b-" + sec.substr(kSection.size(), 12),
			.hash = sec.substr(kSection.size()),
			/* (one this hub doesn't know: the least) */
			.profile = bindings_known_profile(profile) ? profile : "safe",
			.label = doc.get(sec, "Label").value_or(""),
			.shown = doc.get(sec, "Shown").value_or(""),
			.token_file = doc.get(sec, "TokenFile").value_or(""),
			.integration = doc.get(sec, "Integration").value_or(""),
			.remote = doc.get(sec, "Remote").value_or("") == "true",
			.created = to_int(doc.get(sec, "Created").value_or("0")),
		};
		g->by_id.emplace(b.id, std::move(b));
	}
}

std::optional<Binding> bindings_lookup(const std::string &token) {
	if (!g || token.empty())
		return std::nullopt;
	std::string h = sha256_hex(token);
	std::optional<Binding> found;
	for (const Binding &b : g->by_id | std::views::values)
		if (same(b.hash, h))
			found = b;  /* (every one compared: no early exit) */
	return found;
}

bool bindings_label_taken(std::string_view label) {
	return g && !label.empty() &&
			std::ranges::any_of(g->by_id | std::views::values, [&](const Binding &b) { return b.label == label; });
}

bool bindings_valid_integration(std::string_view id) {
	/* (as the Desktop Entry spec names files: at least two parts, each of
	 * [A-Za-z0-9_-], not starting with a digit; at most 255) */
	if (id.empty() || id.size() > 255 || id.front() == '.' || id.back() == '.' ||
			!wb::contains(id, '.') || wb::contains(id, ".."))
		return false;
	bool part_start = true;
	for (char c : id) {
		if (c == '.') {
			part_start = true;
			continue;
		}
		bool ok = g_ascii_isalnum(c) || c == '_' || c == '-';
		if (!ok || (part_start && g_ascii_isdigit(c)))
			return false;
		part_start = false;
	}
	return true;
}

std::optional<Binding> bindings_create(const std::string &profile, const std::string &label,
		const std::string &shown, const std::string &integration, bool remote, std::string *error) {
	if (!g || !bindings_known_profile(profile)) {
		*error = "not a profile: safe, trusted or full";
		return std::nullopt;
	}
	if (bindings_label_taken(label)) {
		*error = std::format("a binding labeled \"{}\" exists: labels name bindings, one each", label);
		return std::nullopt;
	}
	if (!integration.empty() && !bindings_valid_integration(integration)) {
		*error = "not an app id: " + integration;
		return std::nullopt;
	}
	std::array<std::byte, 32> raw{};
	if (getentropy(raw.data(), raw.size()) != 0) {
		*error = std::format("no random source: {}", strerror(errno));
		return std::nullopt;
	}
	std::string token = base64url(raw);
	/* (NetBSD's is explicit_memset; the others', explicit_bzero) */
#if defined(__NetBSD__)
	explicit_memset(raw.data(), 0, raw.size());
#elif defined(__linux__) || defined(__FreeBSD__) || defined(__DragonFly__)
	explicit_bzero(raw.data(), raw.size());
#else
	WB_PLATFORM_FALLBACK("explicit_bzero assumed (a token's random bytes wiped)");
	explicit_bzero(raw.data(), raw.size());
#endif
	std::string hash = sha256_hex(token);
	Binding b{
		.id = "b-" + hash.substr(0, 12),
		.hash = hash,
		.profile = profile,
		.label = label,
		.shown = shown,
		.token_file = std::format("{}/{}-{}.token", g->tokens_dir, slug(label), hash.substr(0, 6)),
		.integration = integration,
		.remote = remote,
		.created = g_get_real_time() / G_USEC_PER_SEC,
	};
	if (g_mkdir_with_parents(g->tokens_dir.c_str(), 0700) != 0) {
		*error = std::format("{}: {}", g->tokens_dir, strerror(errno));
		return std::nullopt;
	}
	g_chmod(g->tokens_dir.c_str(), 0700);
	std::string content = token + "\n";
	wb::GErrorPtr err;
	if (!g_file_set_contents_full(b.token_file.c_str(), content.c_str(),
			static_cast<gssize>(content.size()), G_FILE_SET_CONTENTS_CONSISTENT, 0600, wb::out_ptr(err))) {
		*error = err->message;
		return std::nullopt;
	}
	g->by_id.emplace(b.id, b);
	/* (not written: no binding, its token gone too; else it would work now
	 * and not after a restart) */
	if (std::string why; !g->retry.save(&why)) {
		g->by_id.erase(b.id);
		g_unlink(b.token_file.c_str());
		*error = "its state couldn't be written: " + why;
		return std::nullopt;
	}
	return b;
}

bool bindings_remove(const std::string &id, std::string *unsaved) {
	if (!g)
		return false;
	auto node = g->by_id.extract(id);
	if (node.empty())
		return false;
	if (!node.mapped().token_file.empty())
		g->stale_tokens.push_back(node.mapped().token_file);
	g->retry.save(unsaved);
	return true;
}

bool bindings_unsaved() {
	return g && g->retry.pending();
}

json::Array bindings_state() {
	json::Array out;
	if (!g)
		return out;
	for (const Binding *b : in_order())
		out.push_back(json::Object{{"id", b->id}, {"profile", b->profile}, {"label", b->label},
				{"token_file", b->token_file}, {"app_id", ""}, {"integration", b->integration},
				{"remote", b->remote},
				{"created", static_cast<double>(b->created)}});
	return out;
}

}  // namespace wb::agent
