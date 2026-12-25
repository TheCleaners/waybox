/*
 * wbconf's shared declarations: the widget state (Ui) and the functions
 * its source files share. See main.cpp for the overview.
 */
#ifndef WBCONF_UI_HPP
#define WBCONF_UI_HPP

#include <gtk/gtk.h>
#include <json-glib/json-glib.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <cstring>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include <dirent.h>
#include <libintl.h>
#include <locale.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "waybox/glib_ptr.hpp"
#include "waybox/binding_clash.hpp"
#include "waybox/font_spec.hpp"
#include "waybox/name_list.hpp"
#include "waybox/page_protocol.hpp"
#include "waybox/change_list.hpp"
#include "waybox/config_history.hpp"
#include "waybox/setting_problems.hpp"
#include "waybox/wbconf.hpp"
#include "waybox/settings_schema.hpp"
#include "waybox/integrations.hpp"
#include "waybox/startup.hpp"
#include "waybox/startup_sources.hpp"
#include "waybox/gtk_appearance.hpp"
#include "waybox/theme.hpp"
#include "waybox/style.hpp"
#include "waybox/render.hpp"

#ifndef GETTEXT_PACKAGE
#define GETTEXT_PACKAGE "waybox"
#endif
#define _(s) gettext(s)
#define N_(s) (s)

namespace wbconf {

/* A process, as listed (procs.cpp): `start` tells it from a later one
 * given the same id (Linux: clock ticks after boot; the BSDs: µs). */
struct ProcessInfo {
	pid_t pid;
	uid_t uid;
	std::string name;  /* at most 15 characters */
	pid_t ppid = 0;
	unsigned long long start = 0;
};

namespace fs = std::filesystem;

/* ---- Monitors, as wlr-randr --json reports them ----------------------- */

struct MonitorInfo {
	std::string name;         /* connector */
	std::string description;  /* make, model */
	std::string make, model, serial;  /* each may be "" */
	std::vector<std::string> modes;  /* "WxH@HZ" */
	/* As it is now: what "Automatic" shows in the arranger. */
	bool enabled = true;
	int width = 0, height = 0;  /* the current mode */
	int x = 0, y = 0;
	double scale = 1;
	std::string transform = "normal";
	bool adaptive_sync = false;
	/* Its make, model and serial came as valid UTF-8, so a rule can match
	 * them exactly (else following it is off). */
	bool identity_ok = true;
	bool operator==(const MonitorInfo &) const = default;
};

/* What asking for them gave (monitor_query.cpp). */
struct MonitorsAnswer {
	enum class Kind {
		Listed,      /* `monitors`, maybe none */
		NoHelper,    /* wlr-randr isn't installed */
		Failed,      /* it couldn't be started or ended with an error: `why` */
		TimedOut,    /* stopped, `why` its seconds */
		Unreadable,  /* not a list of monitors */
	};
	Kind kind;
	std::vector<MonitorInfo> monitors;
	std::string why;
};
/* That in words; "" for a list with monitors in it. */
std::string monitors_answer_text(const MonitorsAnswer &a);

/* Asks for them without waiting: `done` is called on the main loop once
 * wlr-randr has answered, failed or taken too long (it's ended then), or
 * from start() itself where it can't be started. Asked again or destroyed
 * meanwhile, the last question is dropped. */
class MonitorQuery {
public:
	MonitorQuery() = default;
	~MonitorQuery();
	MonitorQuery(const MonitorQuery &) = delete;
	MonitorQuery &operator=(const MonitorQuery &) = delete;
	void start(std::function<void(MonitorsAnswer)> done);
	void cancel();
	bool running() const { return job_ != nullptr; }

private:
	struct Job;
	struct Pending;
	std::shared_ptr<Job> job_;
};

/* ---- A lightweight font picker: family + size + bold ----------------- */

/* The installed font families, sorted (fonts.cpp). */
const std::vector<std::string> &font_families();


/* ---- Widget set, bound to a WayboxSettings on save ------------------- */

/* A color control (color_control.cpp): a tinted text field holding the
 * value, GTK's color button, and an eyedropper (Waybox's pick_color). */
struct ColorControl {
	GtkWidget *box = nullptr;
	GtkEntry *entry = nullptr;  /* the value: its "changed" is the owner's */
	GtkColorDialogButton *button = nullptr;
	GtkWidget *pick = nullptr;
	std::string css_class, default_value, hint;
	bool alpha = false, syncing = false, picking = false;
	std::shared_ptr<ColorControl *> self;  /* nulled when gone: a late pick */
	GtkCssProvider *tint = nullptr;  /* the field's own stylesheet */
	std::string pending;      /* the button's color, for the field soon */
	guint pending_timer = 0;
	std::string tint_css;
	~ColorControl();
};
std::unique_ptr<ColorControl> make_color_control(const std::string &hint,
		const std::string &default_value, bool alpha);
/* After the field's text was set from elsewhere: tint and button. */
void color_control_refresh(ColorControl *c);

/* An ordered list of names (list_control.cpp): rows with Move Up, Move
 * Down and Remove; Add… with suggestions. */
struct ListControl {
	GtkWidget *box = nullptr, *rows = nullptr, *add = nullptr, *popover = nullptr;
	GtkEntry *entry = nullptr;
	GtkWidget *suggest_box = nullptr, *suggest_scroll = nullptr;
	wb::names::List items, suggestions;
	std::vector<std::string> suggestion_labels;
	std::function<void()> on_change;  /* the user changed it */
	bool syncing = false;
};
std::unique_ptr<ListControl> make_list_control(const std::vector<std::string> &suggestions,
		const std::vector<std::string> &labels, const std::string &hint);
/* Shown, without on_change. */
void list_control_set(ListControl *c, const wb::names::List &items);
bool list_control_test(ListControl *c, const std::string &action);

/* A font (font_control.cpp): a page's font { }. */
struct FontControl {
	GtkWidget *box = nullptr, *sample = nullptr;
	GtkDropDown *weight = nullptr, *width = nullptr;
	/* The family: a button saying it, opening a search, a Monospace
	 * toggle and the list, each name in its own font. */
	GtkWidget *family_button = nullptr, *family_label = nullptr, *family_pop = nullptr;
	GtkWidget *family_search = nullptr, *mono_toggle = nullptr, *family_view = nullptr;
	GtkStringList *family_model = nullptr;
	GtkFilterListModel *family_filtered = nullptr;
	GtkCustomFilter *family_filter = nullptr;
	guint family_index = 0;       /* in families: 0 Default */
	std::string default_label;    /* "Default (monospace 10)" */
	GtkSpinButton *size = nullptr;
	GtkSwitch *italic = nullptr;
	/* Weight, width and italic: in a popover, behind a button saying which. */
	GtkWidget *style = nullptr, *style_label = nullptr, *preview = nullptr;
	std::vector<std::string> families;  /* parallel to the list; "" (Default) first */
	bool fontconfig = false;            /* else as Pango writes it */
	double default_size = 11;           /* the default's (its hint's), shown then */
	/* What the weight and width lists offer: 0 (the font's own) first. */
	std::vector<int> weight_values, width_values;
	wb::font::Spec spec;
	PangoFontDescription *pango_desc = nullptr;  /* Pango: what was there */
	std::string value;
	std::function<void()> on_change;
	bool syncing = false;
	~FontControl();
};
/* `monospace`: the list starts showing monospace families only (a
 * terminal's font); the toggle shows the rest. */
std::unique_ptr<FontControl> make_font_control(const std::string &format,
		const std::string &hint, bool monospace = false);
void font_control_set(FontControl *c, const std::string &value);
bool font_control_test(FontControl *c, const std::string &action);

/* Repeated sections (sections_control.cpp): a page's sections { }. */
struct OptionField;
struct SectionsControl {
	GtkWidget *box = nullptr, *rows = nullptr, *add = nullptr, *popover = nullptr;
	GtkEntry *entry = nullptr;
	GtkWidget *suggest_box = nullptr, *suggest_scroll = nullptr;
	std::vector<wb::page::Section> items;
	std::vector<bool> expanded;
	std::vector<wb::page::Control> fields;  /* each section's */
	std::vector<std::string> suggestions, suggestion_labels;
	/* Shown now, a row at a time. */
	std::vector<std::vector<std::unique_ptr<wb::IntegrationOption>>> row_opts;
	std::vector<std::vector<std::unique_ptr<OptionField>>> row_fields;
	std::vector<GtkLabel *> summaries;
	std::vector<GtkEntry *> name_entries;
	std::function<void()> on_change;
	bool syncing = false;
	~SectionsControl();
};
std::unique_ptr<SectionsControl> make_sections_control(const wb::page::Control &control);
void sections_control_set(SectionsControl *c, const std::vector<wb::page::Section> &items);
bool sections_control_test(SectionsControl *c, const std::string &action);

/* One integration option's widget (option_widgets.cpp), by its Type=. */
struct OptionField {
	const wb::IntegrationOption *opt = nullptr;
	GtkWidget *widget = nullptr;   /* what goes in the grid */
	GtkEntry *entry = nullptr;     /* the value, for types that take text */
	GtkDropDown *drop = nullptr;   /* choice */
	GtkStringList *drop_model = nullptr;
	std::vector<std::string> drop_values;  /* "" first: the default */
	GtkSwitch *sw = nullptr;       /* switch */
	GtkPicture *thumb = nullptr;   /* images: the chosen one */
	GtkColorDialogButton *color = nullptr;
	std::unique_ptr<ColorControl> color_control;
	std::unique_ptr<ListControl> list;  /* list (pages only) */
	std::unique_ptr<SectionsControl> sections;  /* sections (pages only) */
	std::unique_ptr<FontControl> font;          /* font (pages only) */
	bool syncing = false;
	std::function<void()> on_change;  /* the user changed it */
};
std::unique_ptr<OptionField> make_option_field(const wb::IntegrationOption &o,
		std::function<void()> on_change);
std::string option_field_value(const OptionField &f);
/* Show `value` (from the command), without calling on_change. */
void set_option_field_value(OptionField &f, const std::string &value);

/* Puts back what an editor held (changes not saved yet included) when it
 * was made. */
using Restore = std::function<void()>;

struct ShortcutEdit;  /* shortcuts_page.cpp */
struct RuleEdit;      /* rules_page.cpp */
struct MenuState;     /* menu_page.cpp */

struct Ui {
	/* Built and shown: a switch changing now is the user's (or a test's). */
	bool ready = false;
	/* WBCONF_TEST_CHOICE: "waybox", "waybox+stop" or "script", in place of
	 * asking when a program the script starts is turned on. */
	std::string test_choice;
	GtkWindow *window = nullptr;
	GtkLabel *status = nullptr;

	/* Theme (its own editor: a list with a live preview) */
	GtkListBox *theme_list = nullptr;
	std::vector<std::string> theme_names;    /* parallel to the list rows */

	/* Monitors: one block per connected monitor. Each dropdown's values are
	 * kept beside it; "" (the first) is Automatic. */
	struct Monitor {
		std::string name;
		GtkSwitch *enabled = nullptr;
		GtkDropDown *mode = nullptr;
		std::vector<std::string> modes;
		GtkDropDown *scale = nullptr;
		std::vector<std::string> scales;
		GtkEntry *position = nullptr;
		GtkDropDown *transform = nullptr;    /* rotation: "", normal, 90, 180, 270 */
		std::vector<std::string> rotations;
		GtkCheckButton *flip = nullptr;
		GtkDropDown *adaptive = nullptr;     /* Automatic, On, Off */
		std::string adaptive_raw;            /* as written, kept while unchanged */
		guint adaptive_initial = 0;
		GtkSwitch *follow = nullptr;         /* match make/model/serial, not the port */
		GtkLabel *matched_by = nullptr;
		std::map<std::string, std::string> kept;  /* attributes not shown here */
		/* The rule this card edits (the one Waybox applies to it), by the
		 * matcher it was read with; empty: none yet. */
		wb::OutputMatch rule_from;
		wb::OutputMatch match_initial;  /* its matcher as loaded */
		bool follow_initial = false;
		/* The rule applying to it applies to another connected monitor too:
		 * changed, it gets a rule of its own, before that one. */
		bool shared = false;
		wb::OutputMatch shared_match;
		std::map<std::string, std::string> shared_attrs;
		std::vector<std::string> shared_with;
		MonitorInfo info;
		/* Not in the last list, its card kept for its unsaved changes. */
		bool gone = false;
		/* What its controls hold, and held once filled in. */
		struct State {
			bool enabled = true, flip = false, follow = false;
			std::string mode, scale, position, transform;
			guint adaptive = 0;
			bool operator==(const State &) const = default;
		};
		State filled;
		GtkWidget *card = nullptr;      /* its settings, shown when selected */
		GtkLabel *looks_like = nullptr;  /* its size on the desktop */
	};
	std::vector<Monitor> monitors;
	/* The arranger (monitor_arranger.cpp): monitors as boxes to drag. */
	struct {
		GtkWidget *area = nullptr;
		GtkCheckButton *advanced = nullptr;  /* every monitor's settings */
		GtkWidget *identify = nullptr;
		GtkWidget *manager_notice = nullptr;  /* kanshi & co. running */
		GtkWidget *manager_stop = nullptr;    /* its Stop or Turn Off (tests) */
		int selected = -1;                   /* in monitors */
		int dragging = -1;
		int drag_x = 0, drag_y = 0;          /* where it's dragged to (logical) */
		int start_x = 0, start_y = 0;
		/* Canvas = (logical - origin) * scale + margin; kept while dragging. */
		double scale = 0.1, origin_x = 0, origin_y = 0, margin_x = 0, margin_y = 0;
	} arranger;
	/* Rules for monitors that aren't connected now: passed through as is. */
	std::vector<wb::OutputSetting> other_outputs;
	/* The rules the cards were last filled from, and those that saving
	 * compares with (ui->shown): the cards are made again from them when
	 * the monitors connected have changed. */
	std::vector<wb::OutputSetting> outputs_filled, outputs_base;
	/* The Monitors page: its cards (`content`) under a line saying how the
	 * last question went, with its Look Again. */
	struct {
		MonitorQuery query;
		GtkWidget *content = nullptr, *spinner = nullptr, *look = nullptr;
		GtkLabel *message = nullptr;
		bool listed = false;  /* `content` shows a list (maybe none) */
	} monitors_page;

	/* HDR: per-monitor checks; names in <hdr outputs> for monitors that
	 * aren't connected; and the attribute as loaded (kept as written when
	 * the set of names doesn't change). */
	std::map<std::string, GtkCheckButton *> hdr;
	std::vector<std::string> hdr_others;
	std::optional<std::string> hdr_loaded;

	/* GTK programs' appearance (gtk_page.cpp): the themes they use, shared
	 * with other desktops through GSettings and settings.ini. */
	struct GtkLook {
		std::string icons, theme, cursor, scheme;  /* scheme: default/prefer-dark/... */
		int size = 24;
		bool operator==(const GtkLook &) const = default;
	};
	struct {
		std::map<std::string, wb::IconTheme> icon_themes;
		std::vector<std::string> icon_values, theme_values, cursor_values, scheme_values;
		GtkDropDown *icons = nullptr, *theme = nullptr, *cursor = nullptr, *scheme = nullptr;
		GtkSpinButton *size = nullptr;
		GtkLabel *health = nullptr;
		GtkWidget *fill = nullptr, *undo = nullptr;
		GtkLook saved;
		bool built = false;
		/* The pointer's fix chosen: Save writes the theme shown to rc.xml
		 * (Waybox's pointer) even if nothing else changed. */
		bool pointer_to_rc = false;
		/* rc.xml's <cursor>, which the pointer controls show (and write) for
		 * every program, not only GTK's: applied whichever of the page and
		 * the settings comes first. */
		std::optional<std::string> rc_cursor_theme, rc_cursor_size;
		/* rc.xml's <theme><icons>, the icons Waybox draws: the Icons control
		 * writes it too when changed, or when its fix was chosen. */
		std::optional<std::string> rc_icon_theme;
		bool icons_to_rc = false;
	} gtk;

	/* Programs started from elsewhere: the autostart script's start lines
	 * and XDG autostart entries, each switchable (startup_sources_page.cpp). */
	struct SourceRow {
		bool script = true;        /* else an XDG autostart entry */
		int line = 0;              /* script: its line */
		std::string command;       /* script: the line as read */
		std::string file, path;    /* XDG: the .desktop's name, the file that counts */
		std::string program;
		bool saved = true;         /* on, as the files have it */
		bool added = false;        /* appeared while wbconf ran */
		GtkSwitch *on = nullptr;
		GtkLabel *status = nullptr;
	};
	std::vector<std::unique_ptr<SourceRow>> source_rows;
	std::string script_path;       /* the script the session runs */
	bool script_is_user = false;   /* in the user's config (else the default) */
	std::vector<wb::ScriptEntry> script_entries;
	std::vector<wb::AutostartEntry> xdg_entries;
	/* Watching them: the files changing on disk refill the lists, keeping
	 * switches not saved yet, with a note saying so. */
	GtkWidget *script_rows = nullptr, *xdg_rows = nullptr;      /* the blocks' rows */
	GtkWidget *script_note = nullptr, *xdg_note = nullptr;      /* "changed outside..." */
	std::vector<GFileMonitor *> source_monitors;
	guint source_refill = 0;  /* the debounce timeout */
	/* Said after a save's own message ("Saved and reloaded waybox."): what
	 * the programs' pages want known (restart one to see its settings). */
	std::vector<std::string> save_notes;

	/* Integrations: one row per known program (from the integration files)
	 * and per other program in <startup>. */
	struct ProgramRow {
		const wb::Integration *in = nullptr;  /* nullptr: a custom program */
		std::string name;                     /* its <startup> name */
		std::map<std::string, std::string> attrs;  /* as loaded (restart...) */
		bool listed = false;                  /* in <startup> when loaded */
		GtkSwitch *on = nullptr;
		GtkEntry *command = nullptr;
		GtkEntry *name_entry = nullptr;       /* custom programs */
		std::map<std::string, std::unique_ptr<OptionField>> options;
		GtkWidget *geo = nullptr;  /* Location=: the map, above its two options */
		GtkWidget *box = nullptr;
		GtkWidget *details = nullptr;  /* options and command: shown when on */
		GtkLabel *status = nullptr;
		/* Its options, and why they can't be set (another program's in the
		 * command too). */
		GtkWidget *options_box = nullptr, *options_note = nullptr;
		bool was_taken = false;  /* its name was another's when loaded */
		GtkWidget *configure = nullptr;  /* Configure=: its settings tool */
		/* Page=: wbconf's page for it (pages/), and how it's told the
		 * options changed. */
		std::shared_ptr<void> page;
		std::function<void()> page_refresh;
		/* "NAME Settings": its typed options or built-in page, folded or
		 * not as "Keep Program Settings Open" says (a Lua page folds its
		 * own). */
		GtkWidget *settings = nullptr;
		/* Its settings unfolded the first time it's turned on (here, this
		 * run), to show what can be set; folded or not after as kept. */
		bool unfolded_once = false;
		bool syncing = false;
		bool removed = false;
		/* Turned on while the autostart script starts it too: asked
		 * once; with "stop it", its running copies go when saving. */
		bool asked = false;
		bool stop_on_save = false;
		std::vector<ProcessInfo> stop_pids;  /* the copies shown when asked */
		bool via_function = false;  /* the script starts it from a function */
	};
	std::vector<wb::Integration> integrations;
	/* Installed programs' versions (Version= in their integration file),
	 * by binary, as they come in; "" while asked or if none was printed. */
	std::map<std::string, std::string> versions;
	std::vector<std::unique_ptr<ProgramRow>> programs;
	GtkWidget *custom_box = nullptr;
	std::vector<std::string> in_autostart;  /* programs the autostart script runs */
	std::set<std::string> running;          /* process names running now */
	std::set<std::string> listed_integrations;  /* ids rc.xml's <startup> uses */

	/* Programs run from a key (Kind=binding: emoji, clipboard pickers): an
	 * Execute key binding each. */
	struct BindingRow {
		const wb::Integration *in = nullptr;
		std::optional<std::pair<std::string, std::string>> saved;  /* key, command */
		GtkSwitch *on = nullptr;
		GtkEntry *key = nullptr;
		GtkEntry *command = nullptr;
		GtkLabel *status = nullptr;
		GtkWidget *details = nullptr;
		std::shared_ptr<void> page;  /* its Lua page, if it has one */
	};
	std::vector<std::unique_ptr<BindingRow>> bindings;
	/* Every Lua page shown (its row owns it): saved, listed, tested. */
	std::vector<std::weak_ptr<void>> lua_pages;
	/* The Shortcuts page's two lists. */
	GtkWidget *shortcut_keys = nullptr;
	GtkWidget *shortcut_mouse = nullptr;
	GtkWidget *shortcut_add = nullptr;
	GtkWidget *shortcut_mouse_add = nullptr;
	GtkWidget *shortcut_suggest = nullptr;  /* "Add a shortcut for ..." */
	wb::GObjectPtr<GtkSizeGroup> shortcut_column;  /* the keys' column */
	wb::GObjectPtr<GtkSizeGroup> shortcut_mouse_column;
	/* Each key binding as saved and as it is now (shared_ptr: the type is
	 * the page's own). */
	std::vector<std::shared_ptr<ShortcutEdit>> shortcut_edits;
	ShortcutEdit *capturing = nullptr;  /* whose keys are being pressed */
	/* The window rules list: each rule as saved and as it is now, in the
	 * list's order (shared_ptr: the type is the page's own). */
	GtkWidget *rules_box = nullptr, *rules_empty = nullptr, *rules_foot = nullptr;
	wb::GObjectPtr<GtkSizeGroup> rules_column;
	std::vector<std::shared_ptr<RuleEdit>> rule_edits;
	std::string rules_script_note;
	/* The Menu page's tree: menu.xml, and the changes made to it. */
	std::shared_ptr<MenuState> menu;  /* "init.lua:3": a script's rules policy (tests) */
	/* Keys scripts bind (init.lua and rc.xml's <scripts>), read at load. */
	std::vector<wb::ScriptKey> script_keys;
	GtkEventController *capture_keys = nullptr;
	std::vector<std::string> bound_keys;  /* every key rc.xml binds */

	/* The input method: None, an installed framework (from the integration
	 * files), or Custom; with its command and variables. */
	struct {
		GtkDropDown *choice = nullptr;
		std::vector<const wb::Integration *> frameworks;  /* choices 1..n */
		GtkEntry *command = nullptr;
		GtkTextView *env = nullptr;   /* NAME=VALUE, one per line */
		GtkWidget *details = nullptr;
		GtkWidget *configure = nullptr;  /* the framework's settings tool */
		bool updating = false;
	} im;

	/* Live theme preview (redrawn when the theme/fonts change), and a
	 * thumbnail per theme in the list, as ObConf has. */
	GtkWidget *preview = nullptr;
	std::map<std::string, wb::Theme> theme_cache;
	std::vector<GtkWidget *> theme_thumbs;

	/* The settings from the schema, one row each (see settings_view.cpp). */
	struct SettingRow {
		const wb::SettingDef *def = nullptr;
		std::string category;                 /* its category's title */
		std::optional<std::string> value;     /* now; nullopt: not set */
		std::optional<std::string> saved;     /* as rc.xml has it */
		GtkWidget *row = nullptr;             /* the whole row (search hides it) */
		GtkWidget *bar = nullptr;             /* the "modified" bar */
		GtkLabel *title = nullptr;            /* "Title", "Category: Title" when searching */
		GtkCheckButton *check = nullptr;
		GtkSpinButton *spin = nullptr;
		GtkDropDown *dropdown = nullptr;
		GtkEntry *entry = nullptr;
		GtkTextView *text = nullptr;
		/* Key: a button showing the key, which captures the next one
		 * pressed; the value as rc.xml writes it ("none": no key). */
		GtkButton *key = nullptr;
		std::string key_value;
		bool capturing = false;
		std::unique_ptr<ColorControl> color;  /* type color */
		std::unique_ptr<FontControl> font;
		bool updating = false;                /* setting the control from code */
		/* A problem found with it: an icon by its title, a note under it. */
		std::optional<wb::SettingProblem> problem;
		GtkWidget *problem_icon = nullptr;
		GtkWidget *problem_note = nullptr;
		GtkLabel *problem_text = nullptr;
		GtkWidget *problem_fix = nullptr;
		GtkLabel *default_note = nullptr;  /* "Default: ...", shown for @modified */
	};
	std::vector<wb::SettingCategory> schema;
	std::vector<std::unique_ptr<SettingRow>> rows;
	/* Each category's heading in the list and its table-of-contents row;
	 * section headings, hidden with their settings while searching. */
	struct CategoryView {
		std::string id;
		GtkWidget *heading = nullptr;
		GtkWidget *toc = nullptr;
		GtkWidget *description = nullptr;
		std::vector<std::pair<GtkWidget *, std::vector<GtkWidget *>>> sections;
		/* In the sidebar: its arrow, and whether it's open (by the user,
		 * or for now because it's what's being read or searched). */
		GtkImage *arrow = nullptr;
		bool open_by_user = false, open_for_now = false;
		GtkWidget *problem_icon = nullptr;  /* a setting in it has a problem */
	};
	std::vector<CategoryView> categories;
	/* The sidebar's rows, a tree: each category, then its sections. */
	struct TocEntry {
		GtkWidget *row = nullptr;
		int category = 0;
		GtkWidget *heading = nullptr;  /* what it scrolls to */
		bool section = false;
		GtkWidget *problem_icon = nullptr;  /* a setting in it has a problem */
	};
	std::vector<TocEntry> toc_entries;
	GtkSearchEntry *search = nullptr;
	GtkListBox *toc = nullptr;
	GtkScrolledWindow *scroller = nullptr;
	GtkWidget *list = nullptr;
	GtkLabel *no_results = nullptr;
	bool scrolling_to = false;            /* ToC click: don't re-select on scroll */
	/* A sidebar click's heading, scrolled to again once things above it
	 * have their sizes (images, statuses), unless the user scrolled since. */
	GtkWidget *scroll_target = nullptr;
	double scroll_set = -1;

	/* What the custom editors (theme, monitors, programs) showed after
	 * loading or the last save: Save writes only what differs. */
	wb::WayboxSettings shown;
	GtkWidget *save = nullptr;
	/* Beside the status: what's not saved yet, listed (hover, click). */
	GtkWidget *changes_button = nullptr;
	GtkWidget *changes_popover = nullptr;
	bool loaded = false;  /* false: rc.xml has an error; nothing is saved */
	GtkWidget *load_problem = nullptr;  /* what's wrong with it, over the list */
	bool comparing = false;  /* searching @modified: defaults shown too */
	/* Reset All to Defaults (reset_all.cpp): what brings back the editors as
	 * they were, until saved; the changes listed right after it; its button. */
	std::function<void()> undo_reset;
	std::string after_reset;
	GtkWidget *undo_reset_button = nullptr;
};

inline std::vector<std::string> kTransforms = {"", "normal", "90", "180", "270", "flipped",
		"flipped-90", "flipped-180", "flipped-270"};

std::string home_dir();
std::string user_rc_path();
std::string system_rc_path();
std::optional<wb::RcDocument> load_document(std::string *problem);
pid_t session_compositor();
bool is_waybox(long pid);
/* SIGUSR2 to this session's Waybox; outside one, to the user's only
 * Waybox (with several, none: `several` set). The number signalled. */
int signal_waybox_reload(bool *several = nullptr);
/* Asks Waybox to reconfigure and says how it went: over its socket, the
 * answer once done (applied, or kept as it was and why); without one, the
 * signal (sent, not confirmed). */
struct ReloadResult {
	enum Kind { Applied, Refused, Signalled, Several, NoWaybox } kind = NoWaybox;
	std::string error;  /* Refused: why */
};
ReloadResult reload_waybox();
/* One request to Waybox's socket; its answer, or nullptr after
 * `timeout_s` seconds or with no socket. */
JsonObject *waybox_request(const std::string &request, int timeout_s = 1);
/* The monitor arranger (monitor_arranger.cpp). */
GtkWidget *build_arranger(Ui *ui);
void arranger_changed(Ui *ui);   /* a monitor's settings changed: redraw */
/* For tests: the sidebar driven step by step (WBCONF_TEST_TOC). */
void start_toc_script(Ui *ui, const char *spec);
void arranger_select(Ui *ui, int index);
/* For tests: drop monitor NAME at logical x,y, as a drag would. */
bool arranger_test_drop(Ui *ui, const std::string &name, int x, int y);
/* For tests and screenshots: a monitor's make, model or description. */
void arranger_test_describe(Ui *ui, const std::string &what, const std::string &name,
		const std::string &text);
/* After saving changed monitor settings: keep them, or (unanswered) put
 * back the <outputs> and <hdr> elements as they were (snapshots). */
void ask_keep_monitors(Ui *ui, const std::string &outputs_xml, const std::string &hdr_xml);
void populate_hdr(Ui *ui, const std::optional<std::string> &hdr_outputs);
/* The notice above the monitors: a program that sets monitors itself
 * (Manages=outputs) is running, so its profiles win on a hotplug. */
void refresh_output_manager_notice(Ui *ui);
bool output_manager_test_stop(Ui *ui);
/* A monitor's card: its transform (rotation and flip, or one written by
 * hand), and the <output> rule it gives (nullopt: none to write). */
std::string monitor_transform(const Ui::Monitor &m);
std::optional<wb::OutputSetting> monitor_rule(const Ui::Monitor &m);
/* For tests: "monitor.NAME.KEY=VALUE" (rotation, flip, adaptive, follow,
 * scale), as the card's controls would. */
bool monitor_test_set(Ui *ui, const std::string &name, const std::string &key,
		const std::string &value);
std::string running_waybox_version();
std::string format_hz(double hz);
/* Ask which monitors are connected, the cards kept as they are (and in
 * use) meanwhile; then make them again if that has changed, with the
 * changes not saved yet. */
void refresh_monitors(Ui *ui);
/* For tests: until that's done. */
void monitors_test_wait(Ui *ui);
void populate_monitors(Ui *ui, const std::vector<wb::OutputSetting> &outputs);
int index_of(const char *const *list, const std::string &value, int fallback);
GtkWidget *make_page();
GtkWidget *section(GtkWidget *page, const char *title);
GtkWidget *section_grid(GtkWidget *content);
GtkWidget *grid_label(GtkWidget *grid, int row, const char *text);
/* `w` in the row, named by the row's label. */
GtkWidget *grid_control(GtkWidget *grid, int row, GtkWidget *w);
/* The controls in `w` (itself, or within it) named by `label`'s text, with
 * `of`'s before it (a group's title), for a screen reader. One that has a
 * name keeps it. */
void name_controls(GtkWidget *w, GtkWidget *label, GtkWidget *of = nullptr);
/* The same, where no label is shown. */
void name_control(GtkWidget *w, const char *name);
/* Tests: the controls shown that have no name, "TYPE (hint)|...", and the
 * text fields that keep the Tab key. Needs GTK_A11Y=test. */
std::string unnamed_controls(GtkWidget *top);
GtkSpinButton *add_spin(GtkWidget *grid, int row, const char *label,
		int min, int max);
GtkSwitch *add_switch(GtkWidget *grid, int row, const char *label);
GtkDropDown *add_dropdown(GtkWidget *grid, int row, const char *label,
		const char *const *items);
GtkDropDown *values_dropdown(const std::vector<std::string> &values);
GtkDropDown *choice_dropdown(const std::vector<std::pair<std::string, std::string>> &items,
		std::vector<std::string> &values);
std::vector<std::string> split_names(const std::string &list);
void select_value(GtkDropDown *dd, std::vector<std::string> &values,
		const std::string &value);
std::string selected_value(GtkDropDown *dd, const std::vector<std::string> &values);
void to_cairo(cairo_t *cr, const wb::Color &c);
void preview_draw(GtkDrawingArea *, cairo_t *cr, int width, int height,
		gpointer data);
void preview_refresh(Ui *ui);
void thumb_draw(GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer data);
/* Signal `p` only if it's still that process: the same start time and
 * owner (a process id can be reused, by a program of the same name too).
 * With a pidfd (Linux): checked through it, then signalled through it,
 * nothing reused in between. False if it's gone or another. */
bool signal_process(const ProcessInfo &p, int sig);
/* One process now (nullopt: gone, or a zombie). */
std::optional<ProcessInfo> process_info(pid_t pid);
std::vector<ProcessInfo> list_processes();
std::string process_name(pid_t pid);
/* Its arguments (argv), or none if it's gone or not ours to read. */
std::vector<std::string> process_args(pid_t pid);
/* A variable of its environment: nullopt if unreadable, "" if unset. */
std::optional<std::string> process_env(pid_t pid, const std::string &name);
/* It runs in this Wayland session (WAYLAND_DISPLAY, XDG_RUNTIME_DIR as
 * ours), not another one of the user's. */
bool in_this_session(pid_t pid);
std::set<std::string> running_processes();
bool is_running(Ui *ui, const std::string &binary);
bool installed(const std::string &binary);

/* Integration pages (Page= in an integration file), in pages/: built into
 * a program's row, from its options; nullptr if wbconf has no such page,
 * or it doesn't suit the options. */
GtkWidget *build_integration_page(Ui *ui, Ui::ProgramRow *row);
GtkWidget *build_wallpaper_page(Ui *ui, Ui::ProgramRow *row);
/* Page=location (pages/location.cpp): the location answers kept always,
 * each forgotten; for the tests, a step ("dump", "forget:APP",
 * "forget-all") on the page showing, "dump" giving what it lists. */
GtkWidget *build_location_page(Ui *ui, Ui::ProgramRow *row);
/* The Launch Options page (launch_options_page.cpp): per-application
 * arguments and environment through desktop entries. Its changes listed
 * and saved with the rest; for tests, a step ("pick=ID", "args=TEXT",
 * "env=A=1|B=2", "remove", "search=TEXT", "only-set", "dump"). */
GtkWidget *build_launch_options_block(Ui *ui);
struct UnsavedChange;
void launch_options_changes(Ui *ui, const std::string &where, GtkWidget *target,
		std::vector<UnsavedChange> &out);
bool save_launch_options(Ui *ui, std::string *error);
bool launch_options_set();
std::string launch_options_test(const std::string &step);
/* Every stored option put in effect again where it isn't (a source
 * updated, the user's file rewritten without them): at wbconf's start and
 * by wbconf --apply-launch-options at session start. What was done, and
 * what couldn't be. */
struct LaunchCheck {
	std::vector<std::string> done, errors;
};
LaunchCheck check_launch_options();
/* The Assistants page (agent tools); for tests, assistants_test. */
GtkWidget *build_assistants_block(Ui *ui);
std::string assistants_test(const std::string &step);
std::string location_page_test(const std::string &step);
/* Page=NAME.lua (lua_page.cpp): run by wbconf-lua, drawn here; its
 * changes listed and saved with the rest. */
GtkWidget *build_lua_page(Ui *ui, Ui::ProgramRow *row);
/* A key-bound program's page (owned by `holder`). */
/* A page's command line changed: it opens again for it (if nothing's unsaved). */
void lua_page_command_changed(const std::shared_ptr<void> &page);
/* Pages folded or kept open (the menu's "Keep Program Settings Open"),
 * remembered in $XDG_CONFIG_HOME/waybox/wbconf-view; setting it opens or
 * folds those shown. */
bool lua_pages_open();
/* wbconf's own view settings ($XDG_CONFIG_HOME/waybox/wbconf-view, one
 * KEY=VALUE a line): "" when not set. */
std::string view_get(const std::string &key);
void view_set(const std::string &key, const std::string &value);
std::string lua_page_fold(Ui *ui, const std::string &id);  /* tests: open|folded|hidden */
void set_lua_pages_open(Ui *ui, bool open);
/* A program just turned on: its settings (typed, or its page) unfolded. */
void unfold_program_settings(Ui *ui, Ui::ProgramRow *row);
/* `command`: the program's command line as its row has it now (its options
 * given to the page, wb.option), if it has one. */
GtkWidget *build_lua_page_for(Ui *ui, const wb::Integration *in, std::shared_ptr<void> *holder,
		std::function<std::string()> command = {}, std::function<bool()> in_use = {});
struct UnsavedChange;
void lua_page_changes(Ui *ui, const std::string &id, const std::string &where,
		GtkWidget *target, std::vector<UnsavedChange> &out);
/* A file an editor read, changed since by something else: what it says now
 * (nullopt: it's gone). Written over only once the user says so. */
struct OutsideChange {
	std::string path;
	std::optional<std::string> now;
	bool operator==(const OutsideChange &) const = default;
};
/* The pages with changes asked to save, their answers kept for
 * save_lua_pages (nothing written yet): the files they'd write that
 * changed since they read them. */
std::vector<OutsideChange> prepare_lua_pages(Ui *ui);
/* What prepare_lua_pages had answered, written; `accepted`: the changed
 * files to write over. A page that failed (an error, stopped, no answer)
 * writes nothing and keeps its changes; false with the first one's why. */
bool save_lua_pages(Ui *ui, const std::vector<OutsideChange> &accepted, std::string *error);
/* The pages prepared that would write one of `files`, read again. */
void reread_lua_pages(Ui *ui, const std::vector<OutsideChange> &files);
/* Tests: set a control ("KEY", value) or click ("click", KEY); dump it. */
void lua_page_test(Ui *ui, const std::string &id, const std::string &what,
		const std::string &value);
std::string lua_page_dump(Ui *ui, const std::string &id);
void wallpaper_refresh(void *page);
bool wallpaper_test_choose(void *page, const std::string &what);
std::string wallpaper_test_grid(void *page);  /* the grid's images, by name */
std::string autostart_text();
void program_status(Ui *ui, Ui::ProgramRow *row);
void on_program_toggled(GObject *, GParamSpec *, gpointer data);
void on_option_changed(GtkEditable *, gpointer data);
void on_command_changed(GtkEditable *, gpointer data);
void on_remove_program(GtkButton *, gpointer data);
Ui::ProgramRow *add_program_row(Ui *ui, GtkWidget *parent, const wb::Integration *in,
		const std::string &name, const std::string &command, bool titled);
void on_add_program(GtkButton *, gpointer data);
void populate_programs(Ui *ui, const std::vector<wb::StartupSetting> &startup);
std::vector<wb::StartupSetting> collect_programs(Ui *ui);
/* The programs that can't be saved: added or renamed here to a name another
 * has. Each with the name. */
std::vector<std::pair<const Ui::ProgramRow *, std::string>> programs_of_one_name(Ui *ui);
/* Tests: "NAME|COMMAND|STATUS" of each of the other programs. */
void other_programs_test(Ui *ui, const std::string &what);
/* Saving: the running copies of programs moved from the autostart script
 * that the user chose to stop (before Waybox reloads and starts its own). */
void stop_moved_programs(Ui *ui);
wb::WayboxSettings collect(Ui *ui);
/* What saving compares against (ui->shown): collect(), but a <cursor> in
 * rc.xml as it is, not as shown (GTK's theme where it has a size only), so
 * a save completes it to what's shown. */
wb::WayboxSettings shown_settings(Ui *ui);
void set_status(Ui *ui, const std::string &text);
void on_save(GtkButton *, gpointer data);
void on_close(GtkButton *, gpointer data);
/* Reset All to Defaults (reset_all.cpp). forget_reset: saved or reloaded,
 * so there's nothing to go back to. */
void on_reset_all(GtkButton *, gpointer data);
GtkWidget *build_undo_reset_button(Ui *ui);
void forget_reset(Ui *ui);
void reset_test_step(Ui *ui, const std::string &step);
/* What it asks of each editor: how much differs from Waybox's defaults
 * (what the reset would change), the reset, and what puts it back. */
void set_row_values(Ui *ui, const std::vector<std::optional<std::string>> &values);
Restore keep_program_edits(Ui *ui);
int shortcuts_from_default(Ui *ui);
void reset_shortcuts(Ui *ui);
Restore keep_shortcut_edits(Ui *ui);
int rules_from_default(Ui *ui);
void reset_rules(Ui *ui);
Restore keep_rule_edits(Ui *ui);
bool menu_from_default(Ui *ui);
void reset_menu(Ui *ui);
Restore keep_menu_edits(Ui *ui);
bool gtk_defaults_known();
int gtk_from_default(Ui *ui);
void reset_gtk(Ui *ui);
Restore keep_gtk_edits(Ui *ui);
int launch_options_count();
void reset_launch_options();
Restore keep_launch_edits();

/* ---- What a save writes, kept (save_files.cpp) ----
 * Between begin_save and end_save every file written goes into the history
 * first, as it was. */
wb::history::History &save_history();
void begin_save(wb::history::Save::Kind kind = wb::history::Save::Kind::Saved);
/* Why the save can't be undone ("" when it can). */
std::string end_save(std::vector<wb::ChangeItem> words);
/* `path` about to change: false with why when it can't be kept. */
bool keep_file(const std::string &path, std::string *error);
void keep_setting(const char *schema, const char *key);
bool remove_file(const std::string &path, std::string *error);
void keep_rc_saves();
/* The History window (history_window.cpp), and files compared line by line
 * (compare.cpp). */
void on_history(GtkButton *, gpointer data);
void history_test_step(Ui *ui, const std::string &step);
void show_compare(Ui *ui, const std::string &file);
void show_file_change(GtkWindow *parent, const std::string &path,
		const std::optional<std::string> &before, const std::optional<std::string> &after);
std::string compare_test_note();
void close_on_escape(GtkWidget *window);
/* Every editor read again from its files, changes not saved yet dropped;
 * `undone`: files an undo just put back (their programs told). Why rc.xml
 * couldn't be read, or "". */
std::string reload_editors(Ui *ui, const std::vector<std::string> &undone = {});
void reload_gtk(Ui *ui);
void reload_sources(Ui *ui);
void reload_launch_options();
void reload_lua_pages(Ui *ui, const std::vector<std::string> &undone);
/* Waybox's own files, for comparing. */
std::string default_menu_path();
std::string default_autostart_path();
gboolean on_close_request(GtkWindow *window, gpointer data);
void build_window(GtkApplication *app, Ui *ui);
void on_activate(GtkApplication *app, gpointer data);

/* The custom editors, each a block placed in its setting's row. */
GtkWidget *build_theme_block(Ui *ui);
GtkWidget *build_monitors_block(Ui *ui);
const char *integration_category_title(const std::string &category);
void load_integrations_data(Ui *ui, const wb::WayboxSettings &s);
std::vector<wb::SettingDef> program_settings(Ui *ui);
GtkWidget *build_program_block(Ui *ui, const std::string &id);
GtkWidget *build_other_programs_block(Ui *ui);
GtkWidget *build_binding_block(Ui *ui, const std::string &id);
GtkWidget *build_input_method_block(Ui *ui);
void populate_input_method(Ui *ui, const std::optional<wb::InputMethodSetting> &im);
std::optional<wb::InputMethodSetting> collect_input_method(Ui *ui);
/* Choose by integration id ("" none, "custom"), as the dropdown would. */
void choose_input_method(Ui *ui, const std::string &id);
void populate_bindings(Ui *ui, const wb::RcDocument *doc);
/* The Shortcuts page (shortcuts_page.cpp). */
GtkWidget *build_keybindings_block(Ui *ui);
GtkWidget *build_mousebindings_block(Ui *ui);
void populate_shortcuts(Ui *ui, const wb::RcDocument *doc);
/* The Menu page's tree (menu_page.cpp): built, filled from menu.xml, its
 * changes written at Save & Apply (false with why), listed, and test
 * hooks. */
GtkWidget *build_menu_block(Ui *ui);
void populate_menu(Ui *ui);
bool apply_menu(Ui *ui, std::string *error);
/* False, with why, if apply_menu couldn't: asked before anything is written. */
bool menu_writable(Ui *ui, std::string *error);
/* Its file, if there are changes to write and it changed since it was read. */
std::optional<OutsideChange> menu_changed_outside(Ui *ui);
void menu_dump(Ui *ui);
void menu_test_step(Ui *ui, const std::string &step);
/* The scripts Waybox runs (init.lua, rc.xml's <scripts>): each its file's
 * name and text. */
std::vector<std::pair<std::string, std::string>> script_sources(const wb::RcDocument *doc);
/* Window rules (rules_page.cpp). */
GtkWidget *build_rules_block(Ui *ui);
void populate_rules(Ui *ui, const wb::RcDocument *doc);
/* The rules changed (and their order), into rc.xml at Save & Apply. False
 * with why: rc.xml changed since, and one can't be told in it any more. */
bool apply_rules(Ui *ui, wb::RcDocument &doc, std::string *error);
/* Test hooks: the rules to stderr; a step ("rule-set:2=desktop=all"). */
void rule_dump(Ui *ui);
void rule_test_step(Ui *ui, const std::string &step);
/* The bindings changed, into rc.xml (at Save & Apply). False with why, as
 * apply_rules. */
bool apply_shortcuts(Ui *ui, wb::RcDocument &doc, std::string *error);
/* Search: the "keybindings"/"mousebindings" list's rows matching `q`
 * shown (all when `whole`, the setting itself matching); whether
 * anything is. */
bool shortcuts_filter(Ui *ui, const std::string &widget, const std::string &q, bool setting_hit);
/* For search's @modified and @problems: unsaved rows; rows that never run. */
bool shortcuts_dirty(Ui *ui, const std::string &widget);
bool shortcuts_problem(Ui *ui, const std::string &widget);
/* Test hooks: the rows to stderr; a step ("shortcut-add:W-x=Close"). */
void shortcut_dump(Ui *ui);
void shortcut_test_step(Ui *ui, const std::string &step);
/* The binding rows' changes into `doc`; then what's saved is what's shown. */
void apply_bindings(Ui *ui, wb::RcDocument &doc);
void bindings_saved(Ui *ui);
int bindings_unsaved(Ui *ui);
bool binding_set(Ui *ui, const std::string &id);

/* settings_view.cpp: the searchable list of every setting */
GtkWidget *build_settings_view(Ui *ui);
void populate(Ui *ui, const wb::WayboxSettings &s, const wb::RcDocument *doc);
void populate_rows(Ui *ui, const wb::RcDocument *doc);
void rows_saved(Ui *ui);
/* WBCONF_TEST_SET: change settings as the window would (tests). */
void apply_test_values(Ui *ui, const char *spec);
/* Whether it names something of the Monitors page, there once wlr-randr has
 * answered. */
bool test_values_need_monitors(std::string_view spec);
wb::SettingDef gtk_appearance_setting();
GtkWidget *build_gtk_block(Ui *ui);
int gtk_unsaved(Ui *ui);
bool save_gtk(Ui *ui, std::string *error);
void gtk_test_value(Ui *ui, const std::string &key, const std::string &value);
void load_startup_sources(Ui *ui);
/* Written whole or not at all, where a link leads; kept in the history
 * first during a save. */
bool write_file_atomic(const std::string &path, const std::string &text, std::string *error);
/* A file's text; nullopt: there's none, or it can't be read. */
std::optional<std::string> file_text(const std::string &path);
std::vector<wb::SettingDef> startup_source_settings(Ui *ui);
GtkWidget *build_script_block(Ui *ui);
GtkWidget *build_xdg_block(Ui *ui);
/* Watch the autostart script and folders (once the blocks are built). */
void watch_startup_sources(Ui *ui);
/* Refill the lists from the files now, keeping switches not saved yet;
 * `outside`: the files changed outside wbconf (say so). */
void refill_startup_sources(Ui *ui, bool outside);
/* "sources-dump:script|LINE:PROGRAM=on|off[*][+]...|note:...": tests. */
std::string sources_dump(Ui *ui);
int sources_unsaved(Ui *ui);
bool save_sources(Ui *ui, std::string *error);
void sources_saved(Ui *ui);
void source_test_value(Ui *ui, const std::string &key, const std::string &value);
bool rows_unsaved(Ui *ui);
void reset_all_rows(Ui *ui);
/* A setting's value now (or its default), by id. */
std::string setting_value(Ui *ui, const std::string &id);
/* The value set now, or nullopt when unset (so automatic, not the default). */
std::optional<std::string> setting_if_set(Ui *ui, const std::string &id);
void focus_category(Ui *ui, const std::string &category_id);
/* Save enabled and the status line counting changes, when anything differs
 * from rc.xml. */
void refresh_save_state(Ui *ui);

/* A change not saved yet: how it reads in the list, and the widget to
 * scroll to for it (nullptr: none). Recomputed whenever needed: a reload
 * may destroy the widgets. */
struct UnsavedChange {
	wb::ChangeItem item;
	GtkWidget *target = nullptr;
};
/* A setting's value (or nullopt: its default) as the page says it. */
std::string shown_value(const wb::SettingDef &d, const std::optional<std::string> &v);
/* Every change not saved yet, in the order of the page. */
std::vector<UnsavedChange> unsaved_changes(Ui *ui);
/* The custom editors' own: each change under `where` (its row's place
 * in the page) and `target`, the setting's row. */
void gtk_changes(Ui *ui, const std::string &where, GtkWidget *target,
		std::vector<UnsavedChange> &out);
void sources_changes(Ui *ui, bool script, const std::string &where, GtkWidget *target,
		std::vector<UnsavedChange> &out);
void rule_changes(Ui *ui, const std::string &where, GtkWidget *target,
		std::vector<UnsavedChange> &out);
void menu_changes(Ui *ui, const std::string &where, GtkWidget *target,
		std::vector<UnsavedChange> &out);
void shortcut_changes(Ui *ui, const std::string &widget, const std::string &where,
		GtkWidget *target, std::vector<UnsavedChange> &out);
void binding_changes(Ui *ui, const std::string &id, const std::string &where,
		GtkWidget *target, std::vector<UnsavedChange> &out);
/* The list button beside the status line, and bringing it up to date. */
GtkWidget *build_changes_button(Ui *ui);
void refresh_changes_button(Ui *ui, const std::vector<UnsavedChange> &changes);
void open_changes(Ui *ui);
/* Check the settings for problems again: each row's note, the sidebar's
 * marks. (From refresh_save_state: after every change, load and save.) */
void refresh_problems(Ui *ui);
/* A problem note's fix button. */
void on_problem_fix(GtkButton *button, gpointer data);
/* The GTK page's settings as shown now. */
Ui::GtkLook gtk_look_now(Ui *ui);
/* The pointer check's inputs, as they are now. */
wb::PointerState pointer_state(Ui *ui);
wb::IconsState icons_state(Ui *ui);
/* Scroll the settings to `w` (clearing a search that hides it). */
void reveal_in_list(Ui *ui, GtkWidget *w);

}  // namespace wbconf

#endif
