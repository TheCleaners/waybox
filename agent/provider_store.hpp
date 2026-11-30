#ifndef WB_AGENT_PROVIDER_STORE_HPP
#define WB_AGENT_PROVIDER_STORE_HPP

/*
 * Other programs' providers (doc/agent-tools.md, "The manifest",
 * "Identity"), the parts without I/O but files: the manifests installed in
 * the XDG data folders, each with its digest (what an approval is pinned
 * to), and the user's answers about them, kept in the hub's state
 * (providers.ini: approved or refused, and for which digest). Pure but for
 * reading and writing those files; unit-tested.
 */
#include <map>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "catalog.hpp"

namespace wb::agent {

struct ManifestFile {
	std::string path, text, digest;  /* digest: "sha256:" and the text's hash */
	Manifest manifest;
};

/* Every .ini in agents/tools/: the user's data folder first, then each system
 * one; a file name seen already is skipped (the user's wins, as XDG has
 * it). Manifests that don't read come with their error. */
std::vector<ManifestFile> discover_manifests(const std::string &data_home,
		const std::vector<std::string> &data_dirs);

std::string manifest_digest(const std::string &text);
/* What an approval pins of a manifest (doc/agent-tools.md, "What's
 * pinned"): its text but each translated line (Key[xx]=) in a language
 * not in `languages`, as one digest. A translation in a language the user
 * doesn't read changes nothing of it. */
std::string approval_digest(const std::string &text, const std::vector<std::string> &languages);
/* The languages a manifest has translations in (the xx of Key[xx]=). */
std::vector<std::string> translated_languages(const std::string &text);
/* The user's languages, most preferred first, from the locale's
 * ("de_DE.UTF-8", "de_DE", "de": as g_get_language_names gives them),
 * without "C" or "POSIX". */
std::vector<std::string> user_languages(const std::vector<std::string> &language_names);

/* What the user said of each provider. A changed manifest (another digest)
 * is pending again, whatever was said of the old one. */
class Approvals {
public:
	enum class State { Pending, Approved, Refused };
	/* (a missing or unreadable file: nothing said yet) */
	void load(const std::string &path);
	/* (the hub's state: mode 0600; replaced whole or left as it was) */
	bool save(std::string *error = nullptr) const;
	State state(const std::string &id, const std::string &digest) const;
	void approve(const std::string &id, const std::string &digest);
	void refuse(const std::string &id, const std::string &digest);
	/* Nothing said any more (pending again: its tools changed). */
	void forget(const std::string &id);
	/* Its tools' definitions as first listed after the approval (their
	 * digest): "" until then; dropped by approve and forget. */
	std::string definitions(const std::string &id) const;
	void pin_definitions(const std::string &id, const std::string &digest);
	/* A registering provider's token (its hash), minted at its approval. */
	std::string token_hash(const std::string &id) const;
	void set_token_hash(const std::string &id, const std::string &hash);
	/* The languages whose translations its approval pinned (the user's
	 * then, and any reviewed since); none if nothing's said of it. */
	std::optional<std::vector<std::string>> languages(const std::string &id) const;
	void set_languages(const std::string &id, const std::vector<std::string> &languages);
	/* Approved again for another digest (more languages reviewed): its
	 * definitions and token kept. */
	void reapprove(const std::string &id, const std::string &digest);
	static const char *name(State s);

private:
	struct Said {
		bool approved = false;
		std::string digest, definitions, token;
		std::vector<std::string> languages;
	};
	std::string path_;
	std::map<std::string, Said> by_id_;
};

/* A tool's arguments as the model will read them, a line each, for the
 * user to review: "  name (type, required): description (one of: a, b)".
 * Every text in them shown, nested properties indented; at most `max`
 * lines, the rest counted. */
std::vector<std::string> argument_lines(const json::Value &input_schema, size_t max = 40);
/* The same, as fields: {name, depth (nested properties: 1 deeper), type,
 * required, description?, values? (an enum's)}; at most `max`, the rest
 * counted in `more`. */
json::Array argument_fields(const json::Value &input_schema, size_t max = 40, size_t *more = nullptr);

/* Whether a file is a script by its own say: it starts with "#!", naming
 * its interpreter (any interpreter, a new one too: nothing to keep up). */
bool declares_script(const std::string &path);

/* Who a program is, to mute it ("don't ask again"):
 * - running a script by the script's own say (an argument that
 *   declares_script): that script ("/usr/bin/python3 /home/u/pushy.py");
 * - else its executable, unless it's a known interpreter (a guess, for
 *   what nothing declares: python3 -c, node -e), when it's the module
 *   ("python3 -m pkg"), env's program, or "" when there's none to name:
 *   not muted rather than every program of that interpreter.
 * `is_script` answers declares_script for an argument (resolved against
 * the process's folder). */
std::string mute_identity(const std::string &exe, const std::vector<std::string> &args,
		const std::function<bool(const std::string &)> &is_script);

/* Whether a program is an interpreter (python3, sh, node...): any script
 * would match it, so it's no identity of its own. */
bool interpreter_program(std::string_view path);

/* How a registering provider is known (doc/agent-tools.md, "Identity"): by
 * the token minted at its approval, or by its program being the manifest's
 * Exec program (resolved), when that isn't an interpreter; else refused. */
enum class RegisterAs { Refused, ByExecutable, ByToken };
/* (runs_script: the peer runs a script, by the script's own say: its
 * executable is an interpreter whatever the guess says) */
RegisterAs registration_identity(std::string_view exec_program, std::string_view peer_exe, bool runs_script,
		bool token_ok);

/* Whether the process runs a script, by the script's own say (an argument
 * naming a file that starts with "#!", resolved against its folder): the
 * check mute_identity and registration_identity take. */
std::function<bool(const std::string &)> script_check(int pid);

}  // namespace wb::agent

#endif /* WB_AGENT_PROVIDER_STORE_HPP */
