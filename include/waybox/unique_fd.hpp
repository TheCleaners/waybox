#pragma once

/* A file descriptor that closes itself: move-only, -1 when it holds none.
 *
 *   wb::UniqueFd fd{open(path, O_RDONLY | O_CLOEXEC)};
 *   if (!fd) return;
 *   read(fd.get(), ...);
 *   give_to_something(fd.release());  // theirs to close now */

#include <unistd.h>

#include <utility>

namespace wb {

class UniqueFd {
public:
	UniqueFd() = default;
	explicit UniqueFd(int fd) : fd_(fd) {}
	UniqueFd(const UniqueFd &) = delete;
	UniqueFd &operator=(const UniqueFd &) = delete;
	UniqueFd(UniqueFd &&o) noexcept : fd_(o.release()) {}
	UniqueFd &operator=(UniqueFd &&o) noexcept {
		if (this != &o)
			reset(o.release());
		return *this;
	}
	~UniqueFd() { reset(); }

	int get() const { return fd_; }
	explicit operator bool() const { return fd_ >= 0; }
	/* The descriptor, handed over: the caller closes it. */
	int release() { return std::exchange(fd_, -1); }
	void reset(int fd = -1) {
		if (int old = std::exchange(fd_, fd); old >= 0)
			::close(old);
	}

private:
	int fd_ = -1;
};

}  // namespace wb
