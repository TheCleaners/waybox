#include "wb_test.hpp"

#include <poll.h>
#include <stdlib.h>
#include <sys/stat.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

#include "waybox/async.hpp"
#include "waybox/file_saver.hpp"

namespace fs = std::filesystem;

namespace {

struct Folder {
	fs::path path;
	Folder() {
		std::string t = (fs::temp_directory_path() / "wb-saver-XXXXXX").string();
		path = mkdtemp(t.data());
	}
	~Folder() {
		std::error_code ec;
		fs::remove_all(path, ec);
	}
};

std::string text_of(const fs::path &p) {
	std::ifstream f(p);
	return {std::istreambuf_iterator<char>(f), {}};
}

/* Jobs run when the test says, in the order it says. */
struct HeldScheduler : wb::Scheduler {
	std::vector<std::function<void()>> jobs;
	void post(std::function<void()> work) override { jobs.push_back(std::move(work)); }
};

struct Env {
	Folder dir;
	fs::path file = dir.path / "state" / "s.json";
	HeldScheduler held;
	std::shared_ptr<wb::MainQueue> main = std::make_shared<wb::MainQueue>();
	std::vector<std::string> done;
	wb::FileSaver saver{file.string(), 0600};
	void save(const std::string &text) {
		saver.save(text, held, main, [this](const std::string &e) { done.push_back(e); });
	}
};

}  // namespace

WB_TEST(saver_writes_on_the_worker) {
	Env e;
	e.save("one");
	WB_CHECK(!fs::exists(e.file));  /* (nothing on the caller's thread) */
	e.held.jobs[0]();
	WB_CHECK_EQ(text_of(e.file), std::string("one"));
	struct stat st {};
	WB_CHECK_EQ(stat(e.file.c_str(), &st), 0);
	WB_CHECK_EQ(st.st_mode & 0777, 0600u);
	WB_CHECK(e.done.empty());  /* (told on the main thread) */
	e.main->run();
	WB_CHECK_EQ(e.done.size(), 1u);
	WB_CHECK_EQ(e.done[0], std::string());
}

WB_TEST(saver_newest_wins) {
	Env e;
	e.save("old");
	e.save("new");
	e.held.jobs[1]();
	e.held.jobs[0]();
	WB_CHECK_EQ(text_of(e.file), std::string("new"));
	/* At the end: written here; what was queued does nothing after. */
	e.save("queued");
	WB_CHECK_EQ(e.saver.save_now("last"), std::string());
	e.held.jobs[2]();
	WB_CHECK_EQ(text_of(e.file), std::string("last"));
}

WB_TEST(saver_same_text_not_rewritten) {
	Env e;
	e.saver.set_on_disk("known");
	WB_CHECK_EQ(e.saver.save_now("known"), std::string());
	WB_CHECK(!fs::exists(e.file));
	WB_CHECK_EQ(e.saver.save_now("other"), std::string());
	WB_CHECK_EQ(text_of(e.file), std::string("other"));
	/* Back to an earlier text: a change like any other. */
	WB_CHECK_EQ(e.saver.save_now("known"), std::string());
	WB_CHECK_EQ(text_of(e.file), std::string("known"));
}

WB_TEST(saver_failure_told_and_retried) {
	Env e;
	fs::path state = e.dir.path / "state";
	std::ofstream(state) << "a file in the folder's place";
	e.save("text");
	e.held.jobs[0]();
	e.main->run();
	WB_CHECK_EQ(e.done.size(), 1u);
	WB_CHECK(!e.done[0].empty());
	fs::remove(state);
	e.save("text");
	e.held.jobs[1]();
	e.main->run();
	WB_CHECK_EQ(e.done.back(), std::string());
	WB_CHECK_EQ(text_of(e.file), std::string("text"));
}

WB_TEST(saver_on_real_workers) {
	Folder dir;
	fs::path file = dir.path / "s.json";
	auto main = std::make_shared<wb::MainQueue>();
	int told = 0;
	{
		wb::Workers workers{4};
		wb::WorkerScheduler pool{workers};
		wb::FileSaver saver{file.string(), 0600};
		for (int i = 0; i < 50; ++i)
			saver.save(std::to_string(i), pool, main, [&](const std::string &) { ++told; });
		WB_CHECK_EQ(saver.save_now("end"), std::string());
	}
	WB_CHECK_EQ(text_of(file), std::string("end"));
	main->run();
	WB_CHECK(told <= 50);
}
