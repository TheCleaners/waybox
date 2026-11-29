/* The hub's own tools (agent/desktop_tools.hpp): what's offered when, an
 * image as MCP content, and calls refused before they're sent. */
#include "wb_test.hpp"
#include "../agent/desktop_tools.hpp"

#include <glib.h>

#include <string>

using wb::agent::desktop_call;
using wb::agent::desktop_tools;
using wb::agent::desktop_tools_start;
using wb::agent::desktop_tools_stop;
using wb::agent::png_result;
namespace json = wb::json;

namespace {

/* A PNG's signature and IHDR (WxH), nothing more: enough for its header. */
std::string png_header(uint32_t w, uint32_t h) {
	std::string s("\x89PNG\r\n\x1a\n", 8);
	s += std::string("\0\0\0\x0d", 4) + "IHDR";
	for (uint32_t v : {w, h})
		for (int shift = 24; shift >= 0; shift -= 8)
			s += static_cast<char>((v >> shift) & 0xff);
	s += std::string("\x08\x06\0\0\0", 5);
	return s;
}

}  // namespace

WB_TEST(desktop_capture_offered_only_with_the_indicator) {
	wb::agent::Tunables t;
	desktop_tools_start(true, false, t);
	WB_CHECK(desktop_tools().empty());
	desktop_tools_start(false, true, t);
	WB_CHECK(desktop_tools().empty());
	desktop_tools_start(true, true, t);
	WB_CHECK(desktop_tools().size() == 1);
	const auto &tool = desktop_tools().front();
	WB_CHECK(tool.name == "desktop__capture_window" && tool.provider == "desktop" &&
			tool.manifest.sensitivity == "capture" && tool.manifest.untrusted);
	desktop_tools_stop();
	WB_CHECK(desktop_tools().empty());
}

WB_TEST(desktop_png_as_content) {
	std::string why;
	WB_CHECK(!png_result("not an image", "w1", &why) && why.find("PNG") != std::string::npos);
	/* Long enough, an IHDR where a PNG's would be, but not a PNG's signature. */
	std::string forged = png_header(300, 200);
	forged[1] = 'J';
	WB_CHECK(!png_result(forged, "w1", &why));
	std::string png = png_header(300, 200);
	auto r = png_result(png, "w1", &why);
	WB_CHECK(r.has_value());
	const json::Array *content = r ? r->at("content").array() : nullptr;
	WB_CHECK(content != nullptr && content->size() == 2);
	if (content != nullptr && content->size() == 2) {
		WB_CHECK((*content)[0].str("text").find("300×200") != std::string::npos);
		WB_CHECK((*content)[1].str("mimeType") == "image/png");
		gsize n = 0;
		guchar *raw = g_base64_decode((*content)[1].str("data").c_str(), &n);
		WB_CHECK(std::string(reinterpret_cast<char *>(raw), n) == png);
		g_free(raw);
	}
}

WB_TEST(desktop_calls_refused_before_sending) {
	wb::agent::Tunables t;
	desktop_tools_start(true, true, t);
	const auto tool = desktop_tools().front();
	bool refused = false, unsent = false;
	desktop_call(tool, json::Object{}, "", false, [&](bool ok, const json::Object &body) {
		refused = !ok;
		unsent = body.contains("not_sent");
	});
	WB_CHECK(refused && unsent);
	/* No compositor connected: said so, as a failure. */
	std::string message;
	desktop_call(tool, json::Object{{"window", "w1"}}, "", false, [&](bool ok, const json::Object &body) {
		if (!ok)
			message = body.contains("message") && body.at("message").string() != nullptr
					? *body.at("message").string() : "";
	});
	WB_CHECK(message.find("isn't connected") != std::string::npos);
	desktop_tools_stop();
}
