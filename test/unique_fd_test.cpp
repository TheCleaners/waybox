#include "wb_test.hpp"

#include "waybox/unique_fd.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <utility>

namespace {

/* Whether `fd` is an open descriptor. */
bool open_fd(int fd) {
	return fd >= 0 && fcntl(fd, F_GETFD) != -1;
}

}  // namespace

WB_TEST(unique_fd_closes_once) {
	int p[2];
	WB_CHECK(pipe(p) == 0);
	close(p[1]);
	int raw = p[0];
	{
		wb::UniqueFd a(raw);
		WB_CHECK(a && a.get() == raw && open_fd(raw));
		wb::UniqueFd b = std::move(a);  /* handed over, not shared */
		WB_CHECK(!a && b.get() == raw && open_fd(raw));
		wb::UniqueFd c;
		c = std::move(b);
		WB_CHECK(!b && c.get() == raw && open_fd(raw));
	}
	WB_CHECK(!open_fd(raw));  /* the last owner closed it */
}

WB_TEST(unique_fd_reset_and_release) {
	int p[2];
	WB_CHECK(pipe(p) == 0);
	wb::UniqueFd a(p[0]);
	a.reset(p[1]);  /* the old one closed, the new one held */
	WB_CHECK(!open_fd(p[0]) && open_fd(p[1]) && a.get() == p[1]);
	int out = a.release();
	WB_CHECK(!a && out == p[1] && open_fd(out));
	close(out);
	wb::UniqueFd none;
	WB_CHECK(!none && none.get() == -1);
	none.reset();  /* nothing to close */
}
