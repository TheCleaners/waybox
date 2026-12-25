/*
 * The hub's audit log (audit.hpp).
 */
#include "waybox/unique_fd.hpp"
#include "waybox/whole_chars.hpp"
#include "audit.hpp"

#include <chrono>
#include <format>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <unordered_map>
#include <sstream>

namespace wb::agent {

namespace {

bool private_dir(const std::string &path, std::string &error) {
	/* Each part made only the user's (the state folder may not exist). */
	for (size_t i = 1; i <= path.size(); ++i) {
		if (i != path.size() && path[i] != '/')
			continue;
		std::string part = path.substr(0, i);
		if (mkdir(part.c_str(), 0700) != 0 && errno != EEXIST) {
			error = part + ": " + strerror(errno);
			return false;
		}
	}
	struct stat st;
	if (lstat(path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid()) {
		error = path + ": not a folder of this user's";
		return false;
	}
	if ((st.st_mode & 077) != 0 && chmod(path.c_str(), 0700) != 0) {
		error = path + ": " + strerror(errno);
		return false;
	}
	return true;
}

bool write_all(int fd, const std::string &s) {
	size_t off = 0;
	while (off < s.size()) {
		ssize_t n = ::write(fd, s.data() + off, s.size() - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		off += static_cast<size_t>(n);
	}
	return true;
}

}  // namespace

Audit::Audit(std::string dir, const Tunables &t) : dir_(std::move(dir)), t_(t) {
	path_ = dir_ + "/audit.log";
	if (private_dir(dir_, error_))
		open_file();
}

Audit::~Audit() = default;

void Audit::open_file() {
	fd_.reset(open(path_.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
	if (!fd_) {
		error_ = path_ + ": " + strerror(errno);
		return;
	}
	struct stat st;
	if (fstat(fd_.get(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != getuid()) {
		error_ = path_ + ": not a file of this user's";
		fd_.reset();
		return;
	}
	if ((st.st_mode & 077) != 0)
		fchmod(fd_.get(), 0600);
	size_ = static_cast<size_t>(st.st_size);
	/* (a hub that crashed, or a full disk, may have left half a line) */
	torn_ = false;
	if (size_ > 0) {
		wb::UniqueFd in(open(path_.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
		char last = '\n';
		if (in && pread(in.get(), &last, 1, st.st_size - 1) == 1)
			torn_ = last != '\n';
	}
}

/* audit.log → audit.log.1 → … (as many kept as AuditRotate says), and a new one. */
void Audit::rotate() {
	std::string oldest = path_ + "." + std::to_string(t_.audit_keep);
	/* What the oldest kept beside it goes with it. */
	{
		std::ifstream f(oldest);
		for (std::string line; std::getline(f, line);) {
			if (line.find("\"kept\"") == std::string::npos)
				continue;
			auto v = json::parse(line);
			const json::Value *kept = v ? v->get("kept") : nullptr;
			const json::Value *file = kept != nullptr ? kept->get("file") : nullptr;
			if (file == nullptr || file->string() == nullptr)
				continue;
			const std::string &name = *file->string();
			/* (only a name of its own making: audit.d/ and no further) */
			if (name.starts_with("audit.d/") && name.find('/', 8) == std::string::npos &&
					name.size() > 8 && name[8] != '.')
				unlink((dir_ + "/" + name).c_str());
		}
	}
	unlink(oldest.c_str());
	for (size_t i = t_.audit_keep; i > 1; --i)
		rename((path_ + "." + std::to_string(i - 1)).c_str(), (path_ + "." + std::to_string(i)).c_str());
	rename(path_.c_str(), (path_ + ".1").c_str());
	open_file();
}

std::string Audit::now_iso() {
	/* UTC, to the millisecond: 2026-11-29T04:13:37.486Z */
	using namespace std::chrono;
	return std::format("{:%FT%T}Z", floor<milliseconds>(system_clock::now()));
}

std::string Audit::keep(const std::string &call, const std::string &content) {
	if (content.size() > t_.audit_keep_max || call.empty() || call.find('/') != std::string::npos ||
			call[0] == '.')
		return {};
	std::string dir = dir_ + "/audit.d", error;
	if (!private_dir(dir, error))
		return {};
	for (int n = 1; n < 100; ++n) {
		std::string name = "audit.d/" + call + (n > 1 ? "." + std::to_string(n) : "");
		std::string path = dir_ + "/" + name;
		wb::UniqueFd fd(open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
		if (!fd) {
			if (errno == EEXIST)
				continue;
			return {};
		}
		if (!write_all(fd.get(), content) || fdatasync(fd.get()) != 0) {
			unlink(path.c_str());
			return {};
		}
		return name;
	}
	return {};
}

bool Audit::write(json::Object line, bool important) {
	if (!fd_)
		return false;
	line["v"] = 1.0;
	line["time"] = now_iso();
	std::string text = json::dump(line) + "\n";
	if (size_ + text.size() > t_.audit_rotate && size_ > 0)
		rotate();
	if (!fd_)
		return false;
	if (torn_)
		text.insert(0, "\n");
	/* One line, one write: lines never interleave. */
	if (!write_all(fd_.get(), text)) {
		error_ = path_ + ": " + strerror(errno);
		/* What was written of it taken back, or the next line would be read
		 * as the rest of this one. */
		if (ftruncate(fd_.get(), static_cast<off_t>(size_)) != 0)
			torn_ = true;
		return false;
	}
	torn_ = false;
	size_ += text.size();
	bool sync = t_.audit_sync == "all" || (t_.audit_sync == "important" && important);
	if (sync && fdatasync(fd_.get()) != 0) {
		error_ = path_ + ": not synced: " + strerror(errno);
		return false;
	}
	return true;
}

size_t Audit::recover() {
	std::unordered_map<std::string, json::Object> open;  /* call id → its intent (order: below) */
	std::vector<std::string> order;
	std::vector<std::string> files;
	for (size_t i = t_.audit_keep; i >= 1; --i)
		files.push_back(path_ + "." + std::to_string(i));
	files.push_back(path_);
	for (const std::string &file : files) {
		std::ifstream f(file);
		for (std::string line; std::getline(f, line);) {
			auto v = json::parse(line);
			if (!v || v->object() == nullptr)
				continue;
			std::string call = v->str("call");
			if (call.empty())
				continue;
			if (v->str("event") == "intent") {
				if (!open.contains(call))
					order.push_back(call);
				open[call] = *v->object();
			} else if (v->str("event") == "call") {
				open.erase(call);
			}
		}
	}
	size_t n = 0;
	for (const std::string &call : order) {
		auto it = open.find(call);
		if (it == open.end())
			continue;
		json::Object end = it->second;
		end.erase("v");
		end.erase("time");
		end.erase("args");
		end["event"] = "call";
		end["outcome"] = "outcome-unknown";
		end["why"] = "hub-restarted";
		write(std::move(end), true);
		++n;
	}
	return n;
}

json::Value Audit::audit_args(const json::Value &args, const std::unordered_set<std::string> &secrets,
		bool cut) const {
	if (const json::Object *o = args.object()) {
		json::Object out;
		for (const auto &[k, v] : *o)
			out[k] = secrets.count(k) ? json::Value("<redacted>") : audit_args(v, secrets, cut);
		return out;
	}
	if (const json::Array *a = args.array()) {
		json::Array out;
		for (const json::Value &v : *a)
			out.push_back(audit_args(v, secrets, cut));
		return out;
	}
	if (const std::string *s = args.string(); cut && s != nullptr && s->size() > t_.audit_cut) {
		/* (cut at a character's start, never inside one) */
		return json::Object{{"cut", true}, {"length", static_cast<double>(s->size())},
				{"start", std::string(wb::whole_chars(*s, t_.audit_cut))}};
	}
	return args;
}

namespace {

/* Each secret value's texts (a string's, a number's as JSON writes it). */
void secret_texts(const json::Value &v, std::vector<std::string> &out) {
	if (const json::Object *o = v.object()) {
		for (const auto &[k, m] : *o)
			secret_texts(m, out);
	} else if (const json::Array *a = v.array()) {
		for (const json::Value &m : *a)
			secret_texts(m, out);
	} else if (const std::string *s = v.string()) {
		out.push_back(*s);
		std::string escaped = json::dump(v);  /* (as a provider writing JSON would echo it) */
		out.push_back(escaped.substr(1, escaped.size() - 2));
	} else if (v.number() != nullptr) {
		out.push_back(json::dump(v));
	}
}

void secrets_in(const json::Value &args, const std::unordered_set<std::string> &secrets,
		std::vector<std::string> &out) {
	if (const json::Object *o = args.object()) {
		for (const auto &[k, v] : *o) {
			if (secrets.contains(k))
				secret_texts(v, out);
			else
				secrets_in(v, secrets, out);
		}
	} else if (const json::Array *a = args.array()) {
		for (const json::Value &v : *a)
			secrets_in(v, secrets, out);
	}
}

}  // namespace

std::string Audit::audit_text(const std::string &text, const json::Value &args,
		const std::unordered_set<std::string> &secrets) {
	std::vector<std::string> found;
	secrets_in(args, secrets, found);
	std::erase(found, std::string());
	if (found.empty())
		return text;
	/* Longest first: a secret that contains another is redacted whole. */
	std::ranges::sort(found, [](const std::string &a, const std::string &b) { return a.size() > b.size(); });
	std::string out;
	for (size_t at = 0; at < text.size();) {
		auto hit = std::ranges::find_if(found, [&](const std::string &s) {
			return text.compare(at, s.size(), s) == 0;
		});
		if (hit != found.end()) {
			out += "<redacted>";
			at += hit->size();
		} else {
			out += text[at++];
		}
	}
	return out;
}

}  // namespace wb::agent
