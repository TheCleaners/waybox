#include "wb_test.hpp"
#include <cerrno>
#include <cstring>

#include <dirent.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "waybox/atomic_file.hpp"

namespace {

/* A folder of its own, removed at exit. */
struct Dir {
	std::string path;
	Dir() {
		char t[] = "/tmp/wb-atomic-XXXXXX";
		path = mkdtemp(t);
	}
	~Dir() {
		std::error_code ec;
		std::filesystem::remove_all(path, ec);
	}
};

std::string dir() {
	static Dir d;
	return d.path;
}

std::string read(const std::string &p) {
	std::ifstream f(p);
	std::stringstream ss;
	ss << f.rdbuf();
	return ss.str();
}

int entries(const std::string &d) {
	int n = 0;
	if (DIR *dp = opendir(d.c_str())) {
		while (struct dirent *e = readdir(dp))
			if (e->d_name[0] != '.')
				++n;
		closedir(dp);
	}
	return n;
}

}  // namespace

/* Written whole; a new file gets the usual mode, an old one keeps its own. */
WB_TEST(atomic_write_and_mode) {
	std::string d = dir() + "/mode";
	mkdir(d.c_str(), 0700);
	std::string p = d + "/a.conf";
	std::string err;
	WB_CHECK(wb::write_file_atomic(p, "one\n", &err));
	WB_CHECK(read(p) == "one\n");
	mode_t mask = umask(0);
	umask(mask);
	struct stat st;
	WB_CHECK(stat(p.c_str(), &st) == 0 && (st.st_mode & 0777) == (0666 & ~mask));
	chmod(p.c_str(), 0750);
	WB_CHECK(wb::write_file_atomic(p, "two\n", &err));
	WB_CHECK(read(p) == "two\n");
	WB_CHECK(stat(p.c_str(), &st) == 0 && (st.st_mode & 0777) == 0750);
	WB_CHECK(entries(d) == 1);  /* no temporary file left */
}

/* A symlink where the old fixed temporary name was (or anything else
 * beside the file) isn't written through. */
WB_TEST(atomic_write_ignores_a_planted_link) {
	std::string d = dir() + "/link";
	mkdir(d.c_str(), 0700);
	std::string victim = d + "/victim";
	{
		std::ofstream(victim) << "precious\n";
	}
	std::string p = d + "/settings.ini";
	symlink(victim.c_str(), (p + ".wbconf-new").c_str());
	std::string err;
	WB_CHECK(wb::write_file_atomic(p, "[a]\nb=1\n", &err));
	WB_CHECK(read(victim) == "precious\n");
	WB_CHECK(read(p) == "[a]\nb=1\n");
}

/* Failing (no such directory): false, said why, nothing left behind. */
WB_TEST(atomic_write_failure) {
	std::string err;
	WB_CHECK(!wb::write_file_atomic(dir() + "/missing/x.conf", "x", &err));
	WB_CHECK(err.find("missing/x.conf") != std::string::npos);
}

/* Read only if a regular file, and no bigger than allowed: a FIFO (which
 * would block a plain read) and an oversized file are refused at once. */
WB_TEST(read_regular_file_bounds) {
	std::string d = dir() + "/read";
	mkdir(d.c_str(), 0700);
	std::string ok = d + "/ok.desktop";
	{
		std::ofstream(ok) << "[Desktop Entry]\nIcon=x\n";
	}
	auto got = wb::read_regular_file(ok, 1024);
	WB_CHECK(got && *got == "[Desktop Entry]\nIcon=x\n");
	WB_CHECK(!wb::read_regular_file(ok, 5));  /* longer than allowed */
	std::string fifo = d + "/fifo.desktop";
	WB_CHECK(mkfifo(fifo.c_str(), 0600) == 0);
	WB_CHECK(!wb::read_regular_file(fifo, 1024));  /* returns, refused */
	WB_CHECK(!wb::read_regular_file(d + "/missing", 1024));
	WB_CHECK(!wb::read_regular_file(d, 1024));  /* a directory */
}

/* A file about to be changed: only a missing one starts empty; a link is
 * followed to where it's written; one that can't be read says why. */
WB_TEST(file_to_edit_keeps_what_is_there) {
	std::string d = dir() + "/edit", why;
	mkdir(d.c_str(), 0700);
	mkdir((d + "/dotfiles").c_str(), 0700);
	auto f = wb::file_to_edit(d + "/none", 16, &why);
	WB_CHECK(f && f->text.empty() && f->target == d + "/none" && !f->mode);
	std::string real = d + "/dotfiles/a.ini", link = d + "/a.ini";
	{
		std::ofstream(real) << "[a]\nb=1\n";
	}
	chmod(real.c_str(), 0640);
	symlink("dotfiles/a.ini", link.c_str());
	f = wb::file_to_edit(link, 16, &why);
	WB_CHECK(f && f->text == "[a]\nb=1\n" && f->target == real && f->mode == mode_t{0640});
	WB_CHECK(!wb::file_to_edit(link, 7, &why) && why.starts_with(link + ": it's larger than"));
	WB_CHECK(!wb::file_to_edit(d, 16, &why) && why == d + ": it isn't a regular file");
	if (geteuid() != 0) {
		chmod(real.c_str(), 0);
		WB_CHECK(!wb::file_to_edit(link, 16, &why) &&
				why == link + ": it can't be read: " + strerror(EACCES));
	}
	/* Links to nothing: made there if its folder is, never in the link's place. */
	symlink("dotfiles/new.ini", (d + "/new").c_str());
	f = wb::file_to_edit(d + "/new", 16, &why);
	WB_CHECK(f && f->text.empty() && f->target == d + "/dotfiles/new.ini");
	symlink("gone/x.ini", (d + "/lost").c_str());
	WB_CHECK(!wb::file_to_edit(d + "/lost", 16, &why) &&
			why.find(d + "/gone/x.ini, whose folder isn't there") != std::string::npos);
	symlink("loop", (d + "/loop").c_str());
	WB_CHECK(!wb::file_to_edit(d + "/loop", 16, &why) && why.ends_with("leads nowhere"));
}

/* A read that fails isn't the end of the file. */
WB_TEST(read_error_is_not_a_short_file) {
	struct stat st;
	if (stat("/proc/self/mem", &st) == 0 && S_ISREG(st.st_mode))  /* (address 0: EIO) */
		WB_CHECK(!wb::read_regular_file("/proc/self/mem", 1024));
}

/* A mode given (the session store's private 0600) wins over the file's. */
WB_TEST(atomic_write_fixed_mode) {
	std::string p = dir() + "/private.json";
	{
		std::ofstream(p) << "{}";
	}
	chmod(p.c_str(), 0644);
	std::string err;
	WB_CHECK(wb::write_file_atomic(p, "{\"a\":1}", &err, 0600));
	struct stat st;
	WB_CHECK(stat(p.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
}
