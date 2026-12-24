#include "wb_test.hpp"

#include "../agent/bindings.hpp"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdlib.h>

namespace fs = std::filesystem;
using namespace wb::agent;

namespace {

struct Dirs {
	fs::path root;
	Dirs() {
		char tmpl[] = "/tmp/wb-portalbind-XXXXXX";
		root = mkdtemp(tmpl);
		bindings_load((root / "state").string(), (root / "config").string());
	}
	~Dirs() { fs::remove_all(root); }
	void reload() const { bindings_load((root / "state").string(), (root / "config").string()); }
	std::string state() const {
		std::ifstream in(root / "state" / "bindings.ini");
		return std::string(std::istreambuf_iterator<char>(in), {});
	}
};

}  // namespace

WB_TEST(portal_app_ids_for_bindings) {
	WB_CHECK(bindings_valid_app("org.example.App"));
	WB_CHECK(bindings_valid_app("snap.firefox_beta"));
	WB_CHECK(!bindings_valid_app("snap."));
	WB_CHECK(!bindings_valid_app("snap.Fire fox"));
	WB_CHECK(!bindings_valid_app("org.example.App provider"));
	WB_CHECK(!bindings_valid_app("example"));
}

WB_TEST(portal_remembered_answers_are_the_apps) {
	Dirs d;
	std::string error;
	WB_CHECK(!bindings_app("org.example.App", "agent"));
	auto r = bindings_app_remember("org.example.App", "agent", "trusted", &error);
	WB_CHECK(r.has_value());
	if (!r)
		return;
	auto [b, token] = *r;
	WB_CHECK(b.app_id == "org.example.App" && b.role == "agent" && b.profile == "trusted" && b.id.starts_with("b-"));
	WB_CHECK(token.size() == 43 && b.token_file.empty() && b.hash.empty());
	/* Only the hash is kept. */
	std::string state = d.state();
	WB_CHECK(state.find("[Binding app:org.example.App]") != std::string::npos);
	WB_CHECK(state.find(token) == std::string::npos);
	/* A restore token isn't a shim's token. */
	WB_CHECK(!bindings_lookup(token));
	WB_CHECK(bindings_app("org.example.App", "agent").has_value());
	WB_CHECK(!bindings_app("org.example.App", "provider"));
	WB_CHECK(b.label == "org.example.App");
	WB_CHECK(!bindings_app("org.example.Other", "agent"));

	/* Another app presenting it: refused; another role likewise. */
	Binding got;
	std::string next;
	WB_CHECK(bindings_app_redeem("org.example.Other", "agent", token, &got, &next) == Restore::OtherApp);
	WB_CHECK(bindings_app_redeem("org.example.App", "provider", token, &got, &next) == Restore::OtherApp);
	WB_CHECK(next.empty());
	WB_CHECK(bindings_app_redeem("org.example.App", "agent", "made-up", &got, &next) == Restore::Unknown);
	WB_CHECK(bindings_app_redeem("org.example.App", "agent", "", &got, &next) == Restore::Unknown);

	/* Its own: redeemed, once; a new one in its place. */
	WB_CHECK(bindings_app_redeem("org.example.App", "agent", token, &got, &next) == Restore::Redeemed);
	WB_CHECK(got.id == b.id && got.profile == "trusted" && !next.empty() && next != token);
	std::string again;
	WB_CHECK(bindings_app_redeem("org.example.App", "agent", token, &got, &again) == Restore::Unknown);

	/* Kept through a restart: the new one works, the old one doesn't. */
	d.reload();
	WB_CHECK(bindings_app("org.example.App", "agent").has_value());
	WB_CHECK(bindings_app_redeem("org.example.App", "agent", token, &got, &again) == Restore::Unknown);
	WB_CHECK(bindings_app_redeem("org.example.App", "agent", next, &got, &again) == Restore::Redeemed);
	WB_CHECK(got.profile == "trusted");

	/* Remembered again (asked once more, yes): its profile kept, a new token. */
	auto r2 = bindings_app_remember("org.example.App", "agent", "safe", &error);
	WB_CHECK(r2 && r2->first.id == b.id && r2->first.profile == "trusted");
	WB_CHECK(bindings_app_redeem("org.example.App", "agent", again, &got, &next) == Restore::Unknown);

	/* Listed for surfaces with its app id; revoked: its token works no more. */
	auto listed = bindings_state();
	WB_CHECK(listed.size() == 1);
	std::string unsaved;
	WB_CHECK(bindings_remove(b.id, &unsaved) && unsaved.empty());
	WB_CHECK(!bindings_app("org.example.App", "agent"));
	WB_CHECK(bindings_app_redeem("org.example.App", "agent", r2->second, &got, &next) == Restore::Unknown);
	d.reload();
	WB_CHECK(!bindings_app("org.example.App", "agent"));
}

WB_TEST(portal_remembered_answers_refuse_bad_input) {
	Dirs d;
	std::string error;
	WB_CHECK(!bindings_app_remember("not an app", "agent", "safe", &error));
	WB_CHECK(!bindings_app_remember("org.example.App", "boss", "safe", &error));
	WB_CHECK(!bindings_app_remember("org.example.App", "agent", "godmode", &error));
	/* A Snap's app id, as the portal gives it. */
	WB_CHECK(bindings_app_remember("snap.firefox", "agent", "safe", &error).has_value());
	d.reload();
	WB_CHECK(bindings_app("snap.firefox", "agent").has_value());
}

WB_TEST(portal_state_file_is_read_strictly) {
	Dirs d;
	fs::create_directories(d.root / "state");
	std::ofstream(d.root / "state" / "bindings.ini")
			<< "[Binding app:org.example.App]\nRole=agent\nProfile=full\nRestoreHash=x\nCreated=1\n"
			   "[Binding app:org.example.Two provider]\nRole=provider\nProfile=safe\n"
			   "[Binding app:org.example.Odd]\nRole=provider\nProfile=full\n"
			   "[Binding app:not-an-id]\nProfile=full\n"
			   "[Binding app:org.example.Weird]\nProfile=godmode\n";
	d.reload();
	WB_CHECK(bindings_app("org.example.App", "agent").has_value());
	auto two = bindings_app("org.example.Two", "provider");
	WB_CHECK(two && two->label == "org.example.Two (offers tools)");  /* (told apart in the settings) */
	WB_CHECK(!bindings_app("org.example.Two", "agent"));
	/* (a role inside that the section doesn't say: not read) */
	WB_CHECK(!bindings_app("org.example.Odd", "agent") && !bindings_app("org.example.Odd", "provider"));
	WB_CHECK(!bindings_app("not-an-id", "agent"));
	auto weird = bindings_app("org.example.Weird", "agent");
	WB_CHECK(weird && weird->profile == "safe");
}
