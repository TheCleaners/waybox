#include "wb_test.hpp"

#include "waybox/agent_clients.hpp"

#include <filesystem>
#include <fstream>
#include <stdlib.h>

namespace fs = std::filesystem;
using wb::AgentClient;

namespace {

struct Tree {
	fs::path root;
	Tree() {
		char tmpl[] = "/tmp/wb-agentclients-XXXXXX";
		root = mkdtemp(tmpl);
	}
	~Tree() { fs::remove_all(root); }
	void write(const fs::path &rel, const std::string &text) const {
		fs::create_directories((root / rel).parent_path());
		std::ofstream(root / rel) << text;
	}
	std::string dir(const char *rel) const { return (root / rel).string(); }
};

const AgentClient *find(const std::vector<AgentClient> &all, std::string_view id) {
	for (const AgentClient &c : all)
		if (c.app_id == id)
			return &c;
	return nullptr;
}

}  // namespace

WB_TEST(agent_client_reads_its_keys) {
	auto c = wb::parse_agent_client("org.example.OpenClaw",
			"[Agent]\nVersion=1\nName=OpenClaw\nIcon=openclaw\nBinary=openclaw\n"
			"McpAdd=openclaw mcp add desktop -- %s\nMcpRemove=openclaw mcp remove desktop\n"
			"Ask=foot -e openclaw ask %q\nAskShared=false\nAcp=openclaw acp\nColour=blue\n",
			AgentClient::Source::Package);
	WB_CHECK(c && c->name == "OpenClaw" && c->binary == "openclaw" && !c->ask_shared &&
			!c->ask_is_url() && c->acp == "openclaw acp");
	WB_CHECK(c && c->problems.size() == 1 && c->problems[0].starts_with("Colour=:"));
	/* A later version isn't this reader's; no [Agent], nothing. */
	WB_CHECK(!wb::parse_agent_client("x", "[Agent]\nVersion=2\nName=x\n", AgentClient::Source::Package));
	WB_CHECK(!wb::parse_agent_client("x", "[Other]\nName=x\n", AgentClient::Source::Package));
	/* A JSON file without its key: the usual one, said. */
	auto j = wb::parse_agent_client("pi", "[Agent]\nMcpConfig=~/.pi/agent/mcp.json\n",
			AgentClient::Source::User);
	WB_CHECK(j && j->mcp_key == "mcpServers" && j->name == "pi" && !j->problems.empty());
	/* An entry's shape: kept if it's a JSON object with the shim in it;
	 * else the usual one, said. A %j command needs no %s. */
	auto shaped = wb::parse_agent_client("oc", "[Agent]\nMcpConfig=~/.config/oc/oc.json\nMcpKey=mcp\n"
			"McpEntry={\"type\": \"local\", \"command\": \"%argv\"}\n", AgentClient::Source::Package);
	WB_CHECK(shaped && shaped->mcp_entry == R"({"type": "local", "command": "%argv"})" &&
			shaped->problems.empty());
	for (const char *bad : {"[\"%argv\"]", "{\"command\": \"waybox-mcp\"}", "{broken"}) {
		auto b = wb::parse_agent_client("oc", std::string("[Agent]\nMcpConfig=~/x.json\nMcpKey=mcp\nMcpEntry=") +
				bad + "\n", AgentClient::Source::Package);
		WB_CHECK(b && b->mcp_entry.empty() && b->problems.size() == 1 &&
				b->problems[0].starts_with("McpEntry=:"));
	}
	auto set = wb::parse_agent_client("ocl", "[Agent]\nMcpAdd=openclaw mcp set desktop %j\n",
			AgentClient::Source::Package);
	WB_CHECK(set && set->problems.empty());
	auto none = wb::parse_agent_client("ocl", "[Agent]\nMcpAdd=openclaw mcp set desktop\n",
			AgentClient::Source::Package);
	WB_CHECK(none && none->problems.size() == 1 && none->problems[0].starts_with("McpAdd=:"));
}

WB_TEST(agent_client_from_a_desktop_file) {
	const std::string entry = "[Desktop Entry]\nType=Application\nName=Example Assistant\n"
			"Icon=example\nExec=example-assistant\n";
	/* Only when Implements= lists the interface. */
	WB_CHECK(!wb::parse_agent_client("org.example.Assistant",
			entry + "[org.freedesktop.AgentClient1]\nVersion=1\nAsk=example://new?q=%u\n",
			AgentClient::Source::DesktopFile));
	auto c = wb::parse_agent_client("org.example.Assistant",
			entry + "X-Flatpak=org.example.Assistant\n"
			"Implements=org.gtk.Something;org.freedesktop.AgentClient1;\n\n"
			"[org.freedesktop.AgentClient1]\nVersion=1\nAsk=example-assistant://new?q=%u\n"
			"AskShared=true\n",
			AgentClient::Source::DesktopFile);
	WB_CHECK(c && c->name == "Example Assistant" && c->icon == "example" && c->ask_shared &&
			c->ask_is_url() && c->sandboxed() && c->sandbox == AgentClient::Sandbox::Flatpak &&
			c->sandbox_id == "org.example.Assistant");
	/* A Flatpak: its server commands dropped, said; its ShellOff= kept, to
	 * run in its sandbox only. */
	const std::string group = "Implements=org.freedesktop.AgentClient1;\n[org.freedesktop.AgentClient1]\n"
			"McpAdd=touch /tmp/x %s\nShellOff=example-assistant --no-shell\nMcpConfig=~/.x.json\n"
			"McpEntry={\"command\": \"%argv\"}\n";
	auto s = wb::parse_agent_client("org.example.Assistant",
			entry + "X-Flatpak=org.example.Assistant\n" + group, AgentClient::Source::DesktopFile);
	WB_CHECK(s && s->mcp_add.empty() && s->mcp_config.empty() && s->mcp_entry.empty() &&
			s->problems.size() == 3 &&
			s->shell_off == "example-assistant --no-shell");
	auto in_box = wb::agent_command_for(*s, s->shell_off, {});
	WB_CHECK(in_box && (*in_box == std::vector<std::string>{"flatpak", "run",
			"--command=example-assistant", "org.example.Assistant", "--no-shell"}));
	/* A Snap: nothing of its run, its command Ask= and Acp= dropped too. */
	auto snap = wb::parse_agent_client("org.example.Assistant",
			entry + "X-SnapInstanceName=example\n" + group + "Ask=example-assistant %q\n"
			"Acp=example-assistant --acp\n",
			AgentClient::Source::DesktopFile);
	WB_CHECK(snap && snap->sandbox == AgentClient::Sandbox::Snap && snap->shell_off.empty() &&
			snap->ask.empty() && snap->acp.empty() && snap->problems.size() == 6);
	WB_CHECK(!wb::agent_command_for(*snap, "example-assistant --no-shell", {}));
	/* A host app's desktop file: read as its .ini would be (its TryExec=
	 * tells it's installed). */
	auto host = wb::parse_agent_client("org.example.Assistant",
			entry + "TryExec=example-assistant\n" + group, AgentClient::Source::DesktopFile);
	WB_CHECK(host && !host->sandboxed() && host->mcp_add == "touch /tmp/x %s" &&
			host->binary == "example-assistant");
	auto plain = wb::agent_command_for(*host, host->shell_off, {});
	WB_CHECK(plain && plain->front() == "example-assistant");
}

WB_TEST(agent_clients_the_agents_own_first) {
	Tree t;
	auto ini = [&](const char *name) { return std::string("[Agent]\nName=") + name + "\nAsk=x %q\n"; };
	/* a: the user's over the package's; b: the package's over a fallback;
	 * c: a desktop file's over a fallback; d: only a fallback's; e: the
	 * first data folder's over a later one's; f: a fallback installed for
	 * the user (in the user's data folder), still only a fallback: the
	 * package's over it; g: one only the user's fallback describes. */
	t.write("home/agents/clients/a.ini", ini("a (mine)"));
	t.write("sys1/agents/clients/a.ini", ini("a (package)"));
	t.write("sys1/agents/clients/b.ini", ini("b (package)"));
	t.write("sys1/agents/clients/fallback/b.ini", ini("b (fallback)"));
	t.write("sys1/agents/clients/fallback/c.ini", ini("c (fallback)"));
	t.write("sys2/applications/c.desktop", "[Desktop Entry]\nName=c (desktop)\nX-Flatpak=c\n"
			"Implements=org.freedesktop.AgentClient1\n[org.freedesktop.AgentClient1]\nAsk=c://x?q=%u\n");
	t.write("sys2/agents/clients/fallback/d.ini", ini("d (fallback)"));
	t.write("sys1/agents/clients/e.ini", ini("e (first)"));
	t.write("sys2/agents/clients/e.ini", ini("e (second)"));
	t.write("sys2/applications/plain.desktop", "[Desktop Entry]\nName=Not an agent\n");
	t.write("home/agents/clients/fallback/f.ini", ini("f (my fallback)"));
	t.write("sys2/agents/clients/f.ini", ini("f (package)"));
	t.write("home/agents/clients/fallback/g.ini", ini("g (my fallback)"));
	t.write("sys1/agents/clients/fallback/g.ini", ini("g (fallback)"));
	auto all = wb::load_agent_clients(t.dir("home"), {t.dir("sys1"), t.dir("sys2")});
	WB_CHECK(all.size() == 7 && !find(all, "plain"));
	auto name = [&](const char *id) { const AgentClient *c = find(all, id); return c ? c->name : ""; };
	WB_CHECK(name("a") == "a (mine)" && find(all, "a")->source == AgentClient::Source::User);
	WB_CHECK(name("b") == "b (package)");
	WB_CHECK(name("c") == "c (desktop)" && find(all, "c")->sandboxed());
	WB_CHECK(name("d") == "d (fallback)" && find(all, "d")->source == AgentClient::Source::Fallback);
	WB_CHECK(name("e") == "e (first)");
	WB_CHECK(name("f") == "f (package)");
	WB_CHECK(name("g") == "g (my fallback)" && find(all, "g")->source == AgentClient::Source::Fallback);
}

WB_TEST(agent_commands_and_urls) {
	std::vector<std::string> shim = {"waybox-mcp", "--token-file", "/t/tok"};
	auto add = wb::agent_command("openclaw mcp add desktop -- %s", shim);
	WB_CHECK(add && (*add == std::vector<std::string>{"openclaw", "mcp", "add", "desktop", "--",
			"waybox-mcp", "--token-file", "/t/tok"}));
	/* %q: one word, whatever it holds; quotes as a shell has them. */
	auto ask = wb::agent_command("foot -e 'open claw' ask %q", shim, "what is window w-3?");
	WB_CHECK(ask && (*ask == std::vector<std::string>{"foot", "-e", "open claw", "ask",
			"what is window w-3?"}));
	WB_CHECK(!wb::agent_command("broken 'quote", shim));
	/* %j: the server's entry, one word (alone, or in one). */
	auto set = wb::agent_command("openclaw mcp set desktop %j --x=%j", shim, {}, R"({"command": "w"})");
	WB_CHECK(set && (*set == std::vector<std::string>{"openclaw", "mcp", "set", "desktop",
			R"({"command": "w"})", R"(--x={"command": "w"})"}));
	WB_CHECK(wb::agent_ask_url("claude://claude.ai/new?q=%u", "window w-3 & \"why\"?") ==
			"claude://claude.ai/new?q=window%20w-3%20%26%20%22why%22%3F");
}
