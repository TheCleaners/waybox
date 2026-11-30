#ifndef WB_AGENT_SAVE_RETRY_HPP
#define WB_AGENT_SAVE_RETRY_HPP

/*
 * A state file the hub couldn't write (a full disk, its folder made
 * read-only), written again every few seconds until it is. What the user
 * took away (a binding revoked, a provider refused) is gone at once in the
 * running hub; until its file is written, a restart would read the old
 * one: the caller says so, and this keeps trying.
 */
#include <glib.h>

#include <functional>
#include <string>

namespace wb::agent {

class SaveRetry {
public:
	/* `save`: writes the state as it is now; false and why if it can't. */
	explicit SaveRetry(std::function<bool(std::string *error)> save, unsigned seconds = 5)
		: save_(std::move(save)), seconds_(seconds) {}
	~SaveRetry() { cancel(); }
	SaveRetry(const SaveRetry &) = delete;
	SaveRetry &operator=(const SaveRetry &) = delete;

	/* Written now: true. Else false, `error` why, tried again until it is
	 * (each later save writes the state as it is then). */
	bool save(std::string *error) {
		std::string why;
		if (save_(&why)) {
			cancel();
			return true;
		}
		if (error != nullptr)
			*error = why;
		if (source_ == 0)
			source_ = g_timeout_add_seconds(seconds_, &SaveRetry::tick, this);
		return false;
	}
	/* Still unwritten. */
	bool pending() const { return source_ != 0; }
	void cancel() {
		if (source_ != 0)
			g_source_remove(source_);
		source_ = 0;
	}

private:
	static gboolean tick(gpointer d) {
		auto *self = static_cast<SaveRetry *>(d);
		std::string why;
		if (!self->save_(&why))
			return G_SOURCE_CONTINUE;
		self->source_ = 0;
		return G_SOURCE_REMOVE;
	}
	std::function<bool(std::string *)> save_;
	unsigned seconds_;
	guint source_ = 0;
};

}  // namespace wb::agent

#endif /* WB_AGENT_SAVE_RETRY_HPP */
