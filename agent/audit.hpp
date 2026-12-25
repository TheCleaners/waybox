#ifndef WB_AGENT_AUDIT_HPP
#define WB_AGENT_AUDIT_HPP

/*
 * The hub's audit log (doc/agent-tools.md, "The audit log"): one JSON line
 * per event, appended to $XDG_STATE_HOME/agents/tools/audit.log, the
 * user's alone (0600, in a 0700 folder). Lines are only ever added; past
 * AuditRotate the file becomes audit.log.1 (as many kept as AuditRotate says). Important
 * lines (intents, and what AuditSync names) are synced as written.
 *
 * At start, recover() ends each intent line with no ending as outcome
 * unknown: what a crash between dispatch and answer leaves. POSIX file
 * calls only; unit-tested.
 */
#include "waybox/unique_fd.hpp"
#include <unordered_set>
#include <string>
#include <vector>

#include "tunables.hpp"
#include "waybox/json.hpp"

namespace wb::agent {

class Audit {
public:
	/* `dir`: the audit's folder (made, only the user's). */
	Audit(std::string dir, const Tunables &t);
	~Audit();
	Audit(const Audit &) = delete;
	Audit &operator=(const Audit &) = delete;

	/* False (and why) if it can't be written: the hub then says so. */
	bool ok() const { return static_cast<bool>(fd_); }
	const std::string &error() const { return error_; }

	/* A line: "v" and "time" added. `important`: synced as written (as
	 * AuditSync has it). False if it wasn't written, or its sync failed:
	 * no audit file, a failed write (a full disk), a failed sync. */
	bool write(json::Object line, bool important = false);
	/* Intents with no ending, ended as outcome unknown; how many. Read
	 * across the kept files (audit.log.N … audit.log), oldest first: an
	 * intent rotated out of the current one is still found; one in a file
	 * past those AuditRotate keeps is gone with it. */
	size_t recover();

	/* Arguments as the audit keeps them: each `secrets` name's value
	 * redacted, strings past AuditCut cut and marked (`cut` false: none). */
	json::Value audit_args(const json::Value &args, const std::unordered_set<std::string> &secrets,
			bool cut = true) const;
	/* A provider's own text (its error message), which may echo its
	 * arguments: each value of a `secrets` argument in `args` (at any depth,
	 * as audit_args finds them; each string in it, each number) redacted
	 * wherever it appears whole, as is, or escaped as JSON writes it (not
	 * in part, or encoded otherwise). */
	static std::string audit_text(const std::string &text, const json::Value &args,
			const std::unordered_set<std::string> &secrets);
	/* `content` kept in full beside the audit, in audit.d (0600, in a 0700
	 * folder), named for `call`: its path from the audit's folder
	 * ("audit.d/c-…"), or "" if it's larger than AuditKeepMax or can't be
	 * written. Never over another's: a name taken gets a suffix. Removed
	 * with the oldest log that names it (a line's "kept": {"file"}). */
	std::string keep(const std::string &call, const std::string &content);

	/* "2026-11-28T10:01:02.123Z" (UTC). */
	static std::string now_iso();
	const std::string &path() const { return path_; }

private:
	std::string dir_, path_, error_;
	Tunables t_;
	wb::UniqueFd fd_;
	size_t size_ = 0;
	/* The file ends inside a line (a crash, a full disk): the next line
	 * starts on one of its own. */
	bool torn_ = false;
	void open_file();
	void rotate();
};

}  // namespace wb::agent

#endif /* WB_AGENT_AUDIT_HPP */
