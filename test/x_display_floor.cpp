/* Preloaded into what the integration tests start (integration/wbtest.py),
 * never installed: a Waybox under test takes no X display below
 * WB_TEST_X_FIRST.
 *
 * wlroots takes the first free display from :0 up, and has no setting for
 * it. X displays are machine-wide (/tmp/.X11-unix, the abstract sockets), and
 * a session's DISPLAY stays in its D-Bus and systemd environment after its
 * compositor ends: a test's Waybox on :0 then got the windows of the user's
 * programs. wlroots skips a display whose lock file it can neither create
 * nor read: here, those of the low displays, before anything of theirs is
 * created, read or removed. */

/* The headers as they come: fortified, they define open themselves; with
 * 64-bit offsets asked for, open is open64; POSIX's alone have no RTLD_NEXT. */
#undef _FORTIFY_SOURCE
#undef _FILE_OFFSET_BITS
#undef _TIME_BITS
#undef _POSIX_C_SOURCE

#include <cerrno>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/types.h>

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
