#include "waybox/unique_fd.hpp"
#include "waybox/atomic_file.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace wb {

namespace {

bool write_all(int fd, const std::string &text) {
	size_t done = 0;
	while (done < text.size()) {
		ssize_t n = write(fd, text.data() + done, text.size() - done);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return false;
		done += static_cast<size_t>(n);
	}
	return true;
}

/* 0666 less the umask: what a file made the ordinary way gets. */
mode_t new_file_mode() {
	mode_t mask = umask(0);
	umask(mask);
	return 0666 & ~mask;
}

}  // namespace

bool write_file_atomic(const std::string &path, const std::string &text, std::string *error,
		std::optional<mode_t> fixed_mode) {
	auto fail = [&](const std::string &why) {
		if (error != nullptr)
			*error = path + ": " + why;
		return false;
	};
	/* The mode given, else the one to keep (the file's own; a script stays
	 * executable). */
	struct stat st;
	mode_t mode = fixed_mode ? *fixed_mode
			: stat(path.c_str(), &st) == 0 ? (st.st_mode & 07777) : new_file_mode();

	std::string name = path + ".wbconf-XXXXXX";
	std::vector<char> tmp(name.begin(), name.end());
	tmp.push_back('\0');
	int fd = mkstemp(tmp.data());  /* new, exclusive, 0600; no link followed */
	if (fd < 0)
		return fail(strerror(errno));
	bool ok = write_all(fd, text) && fchmod(fd, mode) == 0 && fsync(fd) == 0;
	int saved = errno;
	if (close(fd) != 0 && ok) {
		ok = false;
		saved = errno;
	}
	if (!ok || rename(tmp.data(), path.c_str()) != 0) {
		if (ok)
			saved = errno;
		unlink(tmp.data());  /* only the one this save made */
		return fail(strerror(saved));
	}
	return true;
}

std::string resolve_links(const std::string &path) {
	std::filesystem::path at = path;
	for (int hops = 0; hops < 40; ++hops) {
		std::error_code ec;
		if (!std::filesystem::is_symlink(std::filesystem::symlink_status(at, ec)))
			return at.string();
		std::filesystem::path to = std::filesystem::read_symlink(at, ec);
		if (ec)
			return path;
		at = to.is_absolute() ? to : at.parent_path() / to;
	}
	return path;
}

std::optional<std::string> save_target(const std::string &path, std::string *why) {
	namespace fs = std::filesystem;
	std::error_code ec;
	const fs::path target = resolve_links(path);
	struct stat st;
	if (stat(target.c_str(), &st) != 0) {
		if (fs::is_symlink(fs::symlink_status(target, ec))) {
			*why = "it's a link that leads nowhere";
			return std::nullopt;
		}
		if (target != fs::path(path) && !fs::is_directory(target.parent_path(), ec)) {
			*why = "it's a link to " + target.string() + ", whose folder isn't there";
			return std::nullopt;
		}
	}
	return target.string();
}

std::optional<FileToEdit> file_to_edit(const std::string &path, size_t max_bytes,
		std::string *why) {
	auto fail = [&](const std::string &what) {
		*why = path + ": " + what;
		return std::nullopt;
	};
	std::string reason;
	std::optional<std::string> target = save_target(path, &reason);
	if (!target)
		return fail(reason);
	struct stat st;
	if (stat(target->c_str(), &st) != 0) {
		if (errno == ENOENT)
			return FileToEdit{*target, "", std::nullopt};
		return fail(std::string("it can't be read: ") + strerror(errno));
	}
	if (!S_ISREG(st.st_mode))
		return fail("it isn't a regular file");
	if (static_cast<unsigned long long>(st.st_size) > max_bytes)
		return fail("it's larger than " + std::to_string(max_bytes >> 10) + " KiB");
	errno = 0;
	std::optional<std::string> text = read_regular_file(*target, max_bytes);
	if (!text)
		return fail(std::string("it can't be read") + (errno != 0 ? std::string(": ") + strerror(errno) : ""));
	return FileToEdit{*target, *text, st.st_mode & 07777};
}

std::optional<std::string> read_regular_file(const std::string &path, size_t max_bytes) {
	wb::UniqueFd fd(open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
	if (!fd)
		return std::nullopt;
	struct stat st;
	if (fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode) ||
			static_cast<unsigned long long>(st.st_size) > max_bytes)
		return std::nullopt;
	std::string out;
	char buf[8192];
	while (out.size() <= max_bytes) {
		ssize_t n = read(fd.get(), buf, sizeof buf);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			return std::nullopt;  /* (what came before isn't the file) */
		if (n == 0)
			break;
		out.append(buf, static_cast<size_t>(n));
	}
	fd.reset();
	if (out.size() > max_bytes)  /* grew while read */
		return std::nullopt;
	return out;
}

}  // namespace wb
