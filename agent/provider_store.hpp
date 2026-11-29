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

/* What the user said of each provider. A changed manifest (another digest)
 * is pending again, whatever was said of the old one. */
class Approvals {
public:
	enum class State { Pending, Approved, Refused };
	/* (a missing or unreadable file: nothing said yet) */
	void load(const std::string &path);
	bool save() const;  /* (the hub's state: mode 0600) */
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
	static const char *name(State s);

private:
	struct Said {
		bool approved = false;
		std::string digest, definitions, token;
	};
	std::string path_;
	std::map<std::string, Said> by_id_;
};

/* A tool's arguments as the model will read them, a line each, for the
 * user to review: "  name (type, required): description (one of: a, b)".
 * Every text in them shown, nested properties indented; at most `max`
 * lines, the rest counted. */
std::vector<std::string> argument_lines(const json::Value &input_schema, size_t max = 40);

/* Whether a program is an interpreter (python3, sh, node...): any script
 * would match it, so it's no identity of its own. */
bool interpreter_program(std::string_view path);

/* How a registering provider is known (doc/agent-tools.md, "Identity"): by
 * the token minted at its approval, or by its program being the manifest's
 * Exec program (resolved), when that isn't an interpreter; else refused. */
enum class RegisterAs { Refused, ByExecutable, ByToken };
RegisterAs registration_identity(std::string_view exec_program, std::string_view peer_exe,
		bool token_ok);

}  // namespace wb::agent

#endif /* WB_AGENT_PROVIDER_STORE_HPP */
