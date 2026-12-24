#ifndef WB_FILE_SAVER_HPP
#define WB_FILE_SAVER_HPP

/*
 * A file saved again and again while its owner runs, never making it wait
 * for the disk (a sync can take seconds on a busy one): each save is a job
 * for a worker, written whole (atomic_file.hpp), the folder synced too.
 *
 * - The newest save wins: one a newer save overtook isn't written.
 * - A text that's already what the file has isn't written again.
 * - save_now() is for the end: it writes here, waiting for a write under
 *   way, never for the queue; saves still queued then do nothing.
 *
 * Pure C++20 (no wlroots), unit-tested.
 */
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <sys/types.h>

namespace wb {

class MainQueue;
class Scheduler;

class FileSaver {
public:
	/* `mode`: the file's; its folder is made if it's missing. */
	FileSaver(std::string path, mode_t mode);

	/* What the file has now, if known (as loaded). */
	void set_on_disk(std::string text);
	/* On `worker`; then done(error) on `main`: "" if saved (or there was
	 * nothing to do). */
	void save(std::string text, Scheduler &worker, std::shared_ptr<MainQueue> main,
			std::function<void(const std::string &error)> done);
	/* Here and now: "" if saved. */
	std::string save_now(std::string text);

private:
	struct State;
	std::shared_ptr<State> state_;  /* (a job may outlive this) */
	uint64_t next_ = 0;
};

}  // namespace wb

#endif /* WB_FILE_SAVER_HPP */
