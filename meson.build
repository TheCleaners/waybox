project(
  'waybox',
  ['c', 'cpp'],
  version: '0.2.3',
  license: 'MIT',
  meson_version: '>=0.60.0',
  default_options: [
    'c_std=c11',
    'cpp_std=c++20',
    'warning_level=2',
    'werror=true',
  ],
)

project_args = [
  '-Wno-unused-parameter',
  '-D_DEFAULT_SOURCE',
  '-DWL_HIDE_DEPRECATED', # Hide the deprecated parts of the Wayland API
  '-DWLR_USE_UNSTABLE',
  '-DPACKAGE_NAME="Waybox"',
  '-DPACKAGE_VERSION="' + meson.project_version() + '"',
  '-DWB_SYSCONFDIR="' + get_option('prefix') / get_option('sysconfdir') + '"',
]
# On the BSDs everything is visible by default, and _POSIX_C_SOURCE would
# hide what's used (SOCK_CLOEXEC, O_CLOEXEC, pipe2, memfd_create, mkdtemp,
# MSG_NOSIGNAL); glibc's _DEFAULT_SOURCE keeps them with it.
if host_machine.system() not in ['freebsd', 'netbsd', 'openbsd', 'dragonfly']
  project_args += ['-D_POSIX_C_SOURCE=200112L']
endif
add_project_arguments(project_args, language: ['c', 'cpp'])

# wl_container_of() expands to offsetof(), which the C++ wlroots glue must use
# on the intrusive listener structs even though some of them are no longer
# standard-layout (they hold std::unique_ptr / wb::Listener members). offsetof
# is well defined for these layouts in practice; silence the warning rather
# than fight the C API. (clang makes this an error under -Werror; gcc does not.)
cpp = meson.get_compiler('cpp')
if cpp.has_argument('-Wno-invalid-offsetof')
  add_project_arguments('-Wno-invalid-offsetof', language: 'cpp')
endif

# GCC's -Wmaybe-uninitialized is unreliable at -O2+ and raises false positives
# from the inlined std::string machinery of std::variant<...> alternatives
# (our wb::Paint), breaking -Werror release builds. Keep it as a warning but
# not an error on GCC; clang has no such false positive and its uninitialized
# analysis still guards us under -Werror, so real bugs are not masked.
if cpp.get_id() == 'gcc' and cpp.has_argument('-Wno-error=maybe-uninitialized')
  add_project_arguments('-Wno-error=maybe-uninitialized', language: ['c', 'cpp'])
endif

cc = meson.get_compiler('c')

# Optionally build with AddressSanitizer + UndefinedBehaviorSanitizer. With the
# default 'auto' value this is enabled for debug buildtypes (the Meson default)
# so that leaks and UB are caught early during development, and disabled for
# release builds. Force with -Dsanitize=enabled / -Dsanitize=disabled.
sanitize_opt = get_option('sanitize')
build_is_debug = get_option('buildtype').startswith('debug')
if get_option('tsan')
  tsan_args = ['-fsanitize=thread', '-fno-omit-frame-pointer']
  add_project_arguments(tsan_args, language: ['c', 'cpp'])
  add_project_link_arguments(tsan_args, language: ['c', 'cpp'])
  message('Building with ThreadSanitizer')
elif sanitize_opt.enabled() or (sanitize_opt.auto() and build_is_debug)
  sanitize_args = [
    '-fsanitize=address,undefined',
    '-fno-omit-frame-pointer',
    '-fno-sanitize-recover=all',
    # Not the alignment check: wl_list_for_each forms a pointer to an
    # "element" from the list head to know where the list ends (never
    # used), misaligned wherever elements hold a std::function (16-byte
    # aligned with libc++). Every other UB check stays.
    '-fno-sanitize=alignment',
  ]
  add_project_arguments(sanitize_args, language: ['c', 'cpp'])
  add_project_link_arguments(sanitize_args, language: ['c', 'cpp'])
  message('Building with AddressSanitizer + UndefinedBehaviorSanitizer')
endif

# C++20's std::jthread and std::stop_token are used as the standard means
# them. libc++ before 20 (FreeBSD's clang 19) keeps them behind
# -fexperimental-library: added only where that's what makes them build.
cxx = meson.get_compiler('cpp')
jthread_test = '''#include <stop_token>
#include <thread>
int main() { std::jthread t([](std::stop_token s) { (void)s.stop_requested(); }); }
'''
if not cxx.links(jthread_test, args: ['-pthread'], name: 'std::jthread')
  if cxx.links(jthread_test, args: ['-pthread', '-fexperimental-library'],
      name: 'std::jthread with -fexperimental-library')
    add_project_arguments('-fexperimental-library', language: 'cpp')
    add_project_link_arguments('-fexperimental-library', language: 'cpp')
  else
    error('std::jthread is needed (C++20)')
  endif
endif
threads_dep = dependency('threads')

# Adding include directory
inc_dir = include_directories('include')

# Pure, wlroots-free sources shared by the compositor and the unit tests.
# Defined here (always processed) so the unit tests can build in tests_only mode
# without configuring the full compositor.
action_src = files('waybox/action.cpp')
conditions_src = files('waybox/conditions.cpp')
window_cycle_src = files('waybox/window_cycle.cpp')
geometry_src = files('waybox/geometry.cpp')
geometry_actions_src = files('waybox/geometry_actions.cpp')
action_catalog_src = files('waybox/action_catalog.cpp')
key_label_src = files('waybox/key_label.cpp')
binding_clash_src = files('waybox/binding_clash.cpp')
mousebind_src = files('waybox/mousebind.cpp')
placement_src = files('waybox/placement.cpp')
applications_src = files('waybox/applications.cpp')
app_rule_xml_src = files('waybox/app_rule_xml.cpp')
xml_edit_src = files('waybox/xml_edit.cpp')
menu_doc_src = files('waybox/menu_doc.cpp')
geo_src = files('waybox/geo.cpp', 'waybox/numbers.cpp')
decor_mode_src = files('waybox/decor_mode.cpp')
frame_src = files('waybox/frame.cpp')
titlebar_draw_src = files('waybox/titlebar_draw.cpp')
icon_src = files('waybox/icon.cpp')
keychain_src = files('waybox/keychain.cpp')
theme_src = files('waybox/theme.cpp', 'waybox/numbers.cpp')
widget_src = files('waybox/widget.cpp')
animation_src = files('waybox/animation.cpp')
style_src = files('waybox/style.cpp')
menu_src = files('waybox/menu.cpp')
app_menu_src = files('waybox/app_menu.cpp')
desktops_src = files('waybox/desktops.cpp')
edge_tiling_src = files('waybox/edge_tiling.cpp')
client_menu_src = files('waybox/client_menu.cpp')
security_src = files('waybox/security.cpp')
output_rules_src = files('waybox/output_rules.cpp', 'waybox/numbers.cpp')
startup_src = files('waybox/startup.cpp')

# The build's version from git (see version.h.in): regenerated each build.
# (Its own repository only: a tarball unpacked inside another, a package's,
# isn't that one's version. It has none: the project's version then.)
wb_version_cmd = ['git', '--git-dir=' + meson.project_source_root() / '.git',
  '--work-tree=' + meson.project_source_root(), 'describe', '--tags',
  '--dirty', '--always', '--abbrev=12']
version_in = files('version.h.in')
integrations_src = files('waybox/integrations.cpp', 'waybox/numbers.cpp')
monitor_layout_src = files('waybox/monitor_layout.cpp')
bell_style_src = files('waybox/bell_style.cpp')
color_text_src = files('waybox/color_text.cpp')
xcursor_themes_src = files('waybox/xcursor_themes.cpp')
change_list_src = files('waybox/change_list.cpp')
setting_problems_src = files('waybox/setting_problems.cpp')
page_protocol_src = files('waybox/page_protocol.cpp')
ini_doc_src = files('waybox/ini_doc.cpp')
launch_options_src = files('waybox/launch_options.cpp')
# Which agent settings files count: needs glib, ini_doc and atomic_file.
agent_settings_files_src = files('waybox/agent_settings_files.cpp')
# Agent integration files (the hub, wbconf): needs glib and ini_doc (json in it).
agent_clients_src = files('waybox/agent_clients.cpp', 'waybox/json.cpp', 'waybox/numbers.cpp')
# wbconf's "Add assistant": an agent's configuration written (glib, jsonc_doc).
assistant_setup_src = files('waybox/assistant_setup.cpp')
jsonc_doc_src = files('waybox/jsonc_doc.cpp', 'waybox/list_edit.cpp', 'waybox/numbers.cpp')
toml_doc_src = files('waybox/toml_doc.cpp', 'waybox/numbers.cpp')
name_list_src = files('waybox/name_list.cpp')
font_spec_src = files('waybox/font_spec.cpp', 'waybox/numbers.cpp')
startup_sources_src = files('waybox/startup_sources.cpp')
gtk_appearance_src = files('waybox/gtk_appearance.cpp')
stall_src = files('waybox/stall.cpp')
# (numbers: locale-free number text, which JSON and every parser here use)
json_src = files('waybox/json.cpp', 'waybox/numbers.cpp')
session_store_src = files('waybox/session_store.cpp')
atomic_file_src = files('waybox/atomic_file.cpp')
# (needs json_src and atomic_file_src beside it)
config_history_src = files('waybox/config_history.cpp')
location_agent_src = files('waybox/location_agent.cpp')
threads_src = files('waybox/threads.cpp')
file_saver_src = files('waybox/file_saver.cpp')
trust_src = files('waybox/trust.cpp')
xml_strict_src = files('waybox/xml_strict.cpp')

# tests_only builds just the dependency-free unit tests (no wlroots, no
# compositor), so they can run sanitized in CI on a stock distro that lacks a
# matching wlroots package. The full build is unaffected.
tests_only = get_option('tests_only')

if not tests_only
  if get_option('wlroots-version') != ''
    # (the version alone, or the pkg-config module's whole name)
    wlroots_version = get_option('wlroots-version')
    if not wlroots_version.startswith('wlroots')
      wlroots_version = 'wlroots-' + wlroots_version
    endif
  else
    wlroots_version = ['wlroots-0.20', 'wlroots-0.19']
  endif

  libevdev = dependency('libevdev')
  libinput = dependency('libinput', version: '>=1.21.0', required: false)
  libxml2 = dependency('libxml-2.0')
  wayland_protos = dependency('wayland-protocols', version: '>=1.43')  # (xdg-toplevel-tag)
  wayland_server = dependency('wayland-server', version: '>=1.15')
  wlroots = dependency(wlroots_version, version: '>=0.17.0')
  xkbcommon = dependency('xkbcommon')
  # X11 windows' pings (_NET_WM_PING's atom), with Xwayland: wlroots built
  # with it needs xcb itself
  xcb = dependency('xcb', required: false)
  # Cairo + Pango: CPU rasterisation of compositor-drawn chrome (menus,
  # titlebars, OSD) into cached buffers that the GPU then composites. Only
  # linked into the compositor; the pure unit tests stay dependency-free.
  cairo = dependency('cairo')
  pango = dependency('pango')
  pangocairo = dependency('pangocairo')
  # librsvg is optional: when present, menu icons can be loaded from SVG
  # (most modern icon themes are SVG-only); otherwise icons are PNG-only and
  # SVG icons are skipped safely.
  rsvg = dependency('librsvg-2.0', required: get_option('svg'))
  if rsvg.found()
    add_project_arguments('-DHAVE_RSVG', language: 'cpp')
  endif
  # Lua scripting (optional): LuaJIT, else Lua 5.5 or 5.4.
  lua = dependency('luajit', 'lua5.5', 'lua-5.5', 'lua55', 'lua5.4', 'lua-5.4', 'lua54',
                   required: get_option('lua'))
  if lua.found()
    add_project_arguments('-DHAVE_LUA', language: 'cpp')
  endif

  # render.cpp needs cairo/pango (not wlroots), so it is shared by the
  # compositor and the pixel test; only defined in the full build.
  render_src = files('waybox/render.cpp')

  if libinput.found()
    add_project_arguments('-DHAS_LIBINPUT', language: ['c', 'cpp'])
  endif

  msgfmt = find_program('msgfmt', required: false)
  if msgfmt.found()
    source_root = meson.current_source_dir()
    subdir('po')
  endif

  # wbconf: an optional GTK4 settings GUI (obconf-style). Built only when GTK4
  # is available, so the compositor still builds on hosts without it.
  gtk4 = dependency('gtk4', required: get_option('wbconf'))
  json_glib = dependency('json-glib-1.0', required: get_option('wbconf'))

  subdir('data')
  subdir('doc')
  subdir('protocol')
  subdir('waybox')
  subdir('agent')
  if gtk4.found() and json_glib.found()
    subdir('wbconf')
  endif

  wbconf_missing = []
  if not gtk4.found()
    wbconf_missing += 'GTK 4'
  endif
  if not json_glib.found()
    wbconf_missing += 'JSON-GLib'
  endif

  # What's built, and why the rest isn't: [the part, whether it's in, the
  # option that turns it off (or ''), what it needs]
  parts = [
    ['Settings (wbconf)', gtk4.found() and json_glib.found(), 'wbconf',
      ' and '.join(wbconf_missing)],
    ['SVG icons', rsvg.found(), 'svg', 'librsvg'],
    ['Lua scripting', lua.found(), 'lua', 'LuaJIT, or Lua 5.4 or later'],
    ['Pointer settings', libinput.found(), '', 'libinput'],
    ['Translations', msgfmt.found(), '', 'msgfmt (gettext)'],
    ['Manual pages', scdoc.found(), 'man-pages', 'scdoc'],
    ['Info manual', makeinfo.found(), 'info', 'makeinfo (Texinfo)'],
  ]
  summary('wlroots', wlroots.version())
  foreach part : parts
    if part[1]
      state = 'yes'
    elif part[2] != '' and get_option(part[2]).disabled()
      state = 'no (-D' + part[2] + '=disabled)'
    else
      state = 'no: ' + part[3] + ' not found'
    endif
    summary(part[0], state, section: 'Optional parts')
  endforeach
endif

# waybox-check-integration: an integration file checked as wbconf reads it,
# for packagers and CI. Pure C++ (built in tests_only too); agent
# integration files too where glib is there.
check_glib = dependency('glib-2.0', required: false)
waybox_check_integration = executable('waybox-check-integration',
  ['msg/waybox-check-integration.cpp', integrations_src, startup_src, page_protocol_src,
   json_src] + (check_glib.found() ? [agent_clients_src, ini_doc_src] : []),
  include_directories: [inc_dir],
  dependencies: check_glib.found() ? [check_glib] : [],
  cpp_args: ['-DWB_PAGE_RUNNER="' + get_option('prefix') / get_option('libexecdir') /
             'wbconf-lua' + '"'] + (check_glib.found() ? ['-DWB_CHECK_AGENTS'] : []),
  install: not get_option('tests_only'),
)

# waybox-msg: the scripting socket from the shell.
if not get_option('tests_only')
  msg_version_h = vcs_tag(
    command: wb_version_cmd,
    fallback: meson.project_version(),
    input: version_in,
    output: 'version.h',
    replace_string: '@WB_VERSION@',
  )
  waybox_msg = executable('waybox-msg', ['msg/waybox-msg.cpp', json_src, msg_version_h],
    include_directories: [inc_dir],
    install: true,
  )
endif

# The Python module for the scripting socket (python/waybox): standard
# library only, installed where the system's Python 3 finds modules.
py_installation = import('python').find_installation('python3',
  required: get_option('python'))
if py_installation.found() and not get_option('python').disabled()
  py_installation.install_sources('python/waybox/__init__.py', subdir: 'waybox')
endif
python_src_dir = meson.project_source_root() / 'python'

subdir('test')

# The release tarball (meson dist) without the images git keeps for the
# README and the documentation's gallery.
meson.add_dist_script('tools/dist.sh')
