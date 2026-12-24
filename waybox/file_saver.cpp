/*
 * A file saved off its owner's thread (file_saver.hpp).
 */
#include "waybox/file_saver.hpp"

#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <unistd.h>

#include "waybox/async.hpp"
#include "waybox/atomic_file.hpp"

namespace wb {

struct FileSaver::State {
	std::string path;
	mode_t mode = 0600;
	std::mutex mutex;  /* held while writing */
	uint64_t newest = 0;  /* the newest save written, or found there already */
	std::optional<std::string> on_disk;

	std::string write(uint64_t seq, const std::string &text) {
		std::scoped_lock lock(mutex);
		if (seq < newest)
			return "";  /* (overtaken) */
		if (on_disk != text) {
			std::filesystem::path dir = std::filesystem::path(path).parent_path();
			std::error_code ec;
			std::filesystem::create_directories(dir, ec);
			std::string error;
			if (!write_file_atomic(path, text, &error, mode)) {
				on_disk.reset();
				return error;
			}
			/* The rename itself kept across a crash. */
			int dfd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
			if (dfd >= 0) {
				fsync(dfd);
				close(dfd);
			}
			on_disk = text;
		}
		newest = seq;
		return "";
	}
};

FileSaver::FileSaver(std::string path, mode_t mode) : state_(std::make_shared<State>()) {
	state_->path = std::move(path);
	state_->mode = mode;
}

void FileSaver::set_on_disk(std::string text) {
	std::scoped_lock lock(state_->mutex);
	state_->on_disk = std::move(text);
}

void FileSaver::save(std::string text, Scheduler &worker, std::shared_ptr<MainQueue> main,
		std::function<void(const std::string &error)> done) {
	worker.post([s = state_, seq = ++next_, text = std::move(text), main = std::move(main),
			done = std::move(done)] {
		std::string error = s->write(seq, text);
		main->post([done, error] { done(error); });
	});
}

std::string FileSaver::save_now(std::string text) {
	return state_->write(++next_, text);
}

}  // namespace wb
