#ifndef WB_AGENT_FILE_CHOOSER_HPP
#define WB_AGENT_FILE_CHOOSER_HPP

/*
 * ui__pick_file (doc/agent-tools.md, "UI providers"): the portal's
 * FileChooser, never a UI provider's: the user's pick is their consent to
 * share the file. Like all Agent UI it mustn't take focus, so Waybox's own
 * window shows a card for it first (ui_pick_card: held as agent UI), and
 * the portal is asked with the card as the chooser's parent window: the
 * chooser attaches to it (xdg-foreign) and is agent UI as the card is,
 * whichever program draws it. No card, no chooser; closing the card ends
 * the pick. Its title says whom it's for.
 *
 * A host agent gets the path. (A sandboxed agent, through the Agent portal,
 * would get the file through the document portal: not yet, as there's no
 * Agent portal yet.)
 */
#include <gio/gio.h>

#include <string>
#include <vector>

#include "mcp_client.hpp"
#include "tunables.hpp"

namespace wb::agent {

struct PickFile {
	std::string prompt, from;
	bool save = false;
	std::vector<std::string> filters;  /* glob patterns (*.png) */
};

void file_chooser_start(GDBusConnection *bus, const Tunables &t);
void file_chooser_stop();
/* A handle for file_chooser_cancel; 0 if it ended at once. */
unsigned pick_file(PickFile p, McpClient::Done done, McpClient::Progress progress);
void file_chooser_cancel(unsigned handle);

/* The chooser's title: the prompt and whom it's for. */
std::string pick_file_title(const std::string &prompt, const std::string &from);

}  // namespace wb::agent

#endif /* WB_AGENT_FILE_CHOOSER_HPP */
