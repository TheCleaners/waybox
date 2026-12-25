/* Preloaded into what the integration tests start (integration/wbtest.py),
 * never installed. Two things the programs under test can't be asked for:
 *
 * No X display below WB_TEST_X_FIRST. wlroots takes the first free display
 * from :0 up, and has no setting for it. X displays are machine-wide
 * (/tmp/.X11-unix, the abstract sockets), and a session's DISPLAY stays in
 * its D-Bus and systemd environment after its compositor ends: a test's
 * Waybox on :0 then got the windows of the user's programs. wlroots skips a
 * display whose lock file it can neither create nor read: here, those of the
 * low displays, before anything of theirs is created, read or removed.
 *
 * A sanitizer's report, from any program at any depth, in a file of its own
 * in $WB_TEST_REPORTS, where wbtest.py finds it: a program's output and exit
 * status may be nobody's to look at (the agent hub's are Waybox's). */

/* The headers as they come: fortified, they define open themselves; with
 * 64-bit offsets asked for, open is open64; POSIX's alone have no RTLD_NEXT. */
#undef _FORTIFY_SOURCE
#undef _FILE_OFFSET_BITS
#undef _TIME_BITS
#undef _POSIX_C_SOURCE

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

#define WB_EXPORT extern "C" __attribute__((visibility("default")))

namespace {

bool refused(const char *path) {
	constexpr char kLock[] = "/tmp/.X";
	if (path == nullptr || strncmp(path, kLock, sizeof kLock - 1) != 0)
		return false;
	const char *digits = path + sizeof kLock - 1;
	char *end = nullptr;
	if (*digits < '0' || *digits > '9')
		return false;
	long display = strtol(digits, &end, 10);
	return strcmp(end, "-lock") == 0 && display < WB_TEST_X_FIRST;
}

using OpenFn = int (*)(const char *, int, ...);

int open_unless_refused(const char *name, const char *path, int flags, mode_t mode) {
	if (refused(path)) {
		errno = EACCES;
		return -1;
	}
	auto real = reinterpret_cast<OpenFn>(dlsym(RTLD_NEXT, name));
	if (real == nullptr) {
		errno = ENOSYS;
		return -1;
	}
	return real(path, flags, mode);
}

/* The mode is there only when a file may be created. */
mode_t mode_of(int flags, va_list args) {
	bool creates = (flags & O_CREAT) != 0;
#ifdef O_TMPFILE
	creates = creates || (flags & O_TMPFILE) == O_TMPFILE;
#endif
	return creates ? static_cast<mode_t>(va_arg(args, int)) : 0;
}

}  // namespace

WB_EXPORT int open(const char *path, int flags, ...) {
	va_list args;
	va_start(args, flags);
	mode_t mode = mode_of(flags, args);
	va_end(args);
	return open_unless_refused("open", path, flags, mode);
}

#ifdef __GLIBC__
WB_EXPORT int open64(const char *path, int flags, ...) {
	va_list args;
	va_start(args, flags);
	mode_t mode = mode_of(flags, args);
	va_end(args);
	return open_unless_refused("open64", path, flags, mode);
}
#endif

/* GCC's AddressSanitizer wants to be the first library loaded, and stops the
 * program when a preloaded one is. It replaces no open, so the order is fine. */
WB_EXPORT const char *__asan_default_options() {
	return "verify_asan_link_order=0";
}

/* (Set at run time: the tests give ASAN_OPTIONS of their own, which would
 * replace a log_path. The runtime adds ".PID".) */
__attribute__((constructor)) static void reports_to_files() {
	const char *folder = getenv("WB_TEST_REPORTS");
	auto set_path = reinterpret_cast<void (*)(const char *)>(
			dlsym(RTLD_DEFAULT, "__sanitizer_set_report_path"));
	if (folder == nullptr || *folder == '\0' || set_path == nullptr)
		return;  /* (not sanitized) */
	char path[4096];
	if (snprintf(path, sizeof path, "%s/report", folder) >= static_cast<int>(sizeof path))
		return;
	set_path(path);
	/* Told apart from the rest, so the test waits for its last words. */
	if (snprintf(path, sizeof path, "%s/runs.%d", folder, static_cast<int>(getpid())) <
			static_cast<int>(sizeof path))
		if (int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600); fd >= 0)
			close(fd);
}
