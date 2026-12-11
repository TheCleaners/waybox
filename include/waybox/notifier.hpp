#ifndef WB_NOTIFIER_HPP
#define WB_NOTIFIER_HPP

/*
 * Waybox as a client of the desktop's notification daemon
 * (org.freedesktop.Notifications, on the session bus): notifications sent,
 * updated and closed, their actions and closing heard back.
 *
 * Used from the compositor's thread; the D-Bus side runs on the GLib
 * thread (glib_thread.hpp), and what comes back (a notification sent, an
 * action chosen, one closed) runs on the compositor's thread through the
 * main queue (threads.hpp). Nothing waits: send() returns a handle at
 * once, the daemon's id follows. A handle names one notification for its
 * life, updates (replaces) included; an update sent before the daemon gave
 * the first one its id waits for it.
 *
 * Without a session bus or a daemon, sends fail (Sent's `ok` false, its
 * `why`), and available() says so for a while (kRetryMs), then the next
 * send tries again: a daemon may start later.
 */
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace wb {

class GLibThread;
class MainQueue;

class Notifier {
public:
	struct Note {
		std::string app = "Waybox";
		std::string summary, body, icon;
		uint8_t urgency = 1;   /* 0 low, 1 normal, 2 critical */
		int32_t expire_ms = -1;  /* -1: the daemon's default; 0: never */
		uint64_t replaces = 0;   /* a handle: that notification updated */
		/* Each action's key and label, in order. */
		std::vector<std::pair<std::string, std::string>> actions;
	};
	/* What comes back for a handle (each optional), on the compositor's
	 * thread. A notification closed (or a send that failed) ends its
	 * handle: nothing more comes. An update's callbacks replace its
	 * first's. */
	struct Callbacks {
		std::function<void(bool ok, const std::string &why)> sent;
		std::function<void(const std::string &key)> action;
		/* The spec's reason: 1 expired, 2 dismissed, 3 closed (by a
		 * CloseNotification), 4 other. */
		std::function<void(uint32_t reason)> closed;
	};
	enum class Availability { Unknown, Yes, No };

	Notifier(GLibThread &glib, std::shared_ptr<MainQueue> main);
	/* Waits for the GLib thread to let go (it must still be running). */
	~Notifier();
	Notifier(const Notifier &) = delete;
	Notifier &operator=(const Notifier &) = delete;

	/* A handle (never 0). */
	uint64_t send(Note note, Callbacks callbacks = {});
	/* Closed on the daemon (its `closed` follows, reason 3). */
	void close(uint64_t handle);
	/* Its callbacks dropped (the notification stays up). */
	void forget(uint64_t handle);
	/* The daemon's capabilities, asked afresh: an empty optional without
	 * a daemon. */
	void capabilities(std::function<void(std::optional<std::vector<std::string>>)> done);
	/* As last seen (the capabilities asked once a send first worked, and
	 * whenever asked since). */
	Availability available() const;
	std::optional<std::vector<std::string>> last_capabilities() const;

	static constexpr int kRetryMs = 10000;

	struct Bus;  /* (the GLib thread's side) */

private:
	struct Main;
	GLibThread &glib_;
	std::shared_ptr<MainQueue> queue_;
	std::shared_ptr<Main> main_;
	std::shared_ptr<Bus> bus_;
	uint64_t next_ = 1;
};

}  // namespace wb

#endif /* WB_NOTIFIER_HPP */
