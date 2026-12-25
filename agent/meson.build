# waybox-agent-hub: the agent hub (doc/agent-tools.md), started and
# supervised by the compositor; GIO only.
agent_hub_src = files('mcp_agent.cpp', 'tunables.cpp', 'mcp_client.cpp', 'catalog.cpp', 'audit.cpp',
    'levels.cpp')
agent_hub_xml_h = configure_file(
  input: 'agent_hub_xml.h.in',
  output: 'agent_hub_xml.h',
  configuration: {'AGENT_HUB_XML':
      import('fs').read(meson.project_source_root() / 'doc' / 'dbus' / 'org.waybox.AgentHub1.xml')},
)
agent_portal_xml_h = configure_file(
  input: 'agent_portal_xml.h.in',
  output: 'agent_portal_xml.h',
  configuration: {'AGENT_PORTAL_XML':
      import('fs').read(meson.project_source_root() / 'doc' / 'dbus' / 'org.freedesktop.portal.Agent.xml')},
)
agent_portal_src = files('portal_identity.cpp', 'portal_sessions.cpp')
agent_hub_exe = executable(
  'waybox-agent-hub',
  ['hub_main.cpp', 'agents.cpp', 'providers.cpp', 'calls.cpp', 'compositor_link.cpp', 'settings.cpp',
   'hub_state.cpp', 'bindings.cpp', 'peer.cpp', 'desktop_tools.cpp', 'ui_providers.cpp',
  'ui_tools.cpp', 'file_chooser.cpp', 'ui_choice.cpp', 'tool_list.cpp', 'line_diff.cpp', 'asks.cpp', 'ask_hub.cpp', 'provider_store.cpp', 'json_schema.cpp', 'portal.cpp', agent_hub_xml_h, agent_portal_xml_h,
   agent_portal_src, agent_hub_src,
   json_src, ini_doc_src, agent_clients_src, agent_settings_files_src, atomic_file_src],
  include_directories: [inc_dir],
  dependencies: [dependency('gio-unix-2.0')],
  cpp_args: ['-DWB_HUB_VERSION="' + meson.project_version() + '"', '-DWB_SCHEMA_GREGEX',
             '-DWB_AGENT_UI="' + get_option('prefix') / get_option('libexecdir') / 'waybox-agent-ui' + '"'],
  install: true,
  install_dir: get_option('prefix') / get_option('libexecdir'),
)

# waybox-dbus-tools: tools generated from the D-Bus interfaces the user
# turned on, an activated provider writing its own manifest; GIO only.
dbus_tools_exe = executable(
  'waybox-dbus-tools',
  ['dbus_main.cpp', 'dbus_tools.cpp', 'provider_stdio.cpp', 'mcp_agent.cpp', json_src, ini_doc_src],
  include_directories: [inc_dir],
  dependencies: [dependency('gio-unix-2.0')],
  cpp_args: ['-DWB_DBUS_TOOLS_VERSION="' + meson.project_version() + '"',
             '-DWB_DBUS_TOOLS_EXEC="' + get_option('prefix') / get_option('libexecdir') / 'waybox-dbus-tools' + '"'],
  install: true,
  install_dir: get_option('prefix') / get_option('libexecdir'),
)

# waybox-mcp: the shim an agent starts as its MCP server (stdio), passing
# MCP to the hub. Plain C++: every assistant starts one.
agent_shim_exe = executable(
  'waybox-mcp',
  ['shim_main.cpp', 'shim_session.cpp', 'peer.cpp', json_src],
  include_directories: [inc_dir],
  cpp_args: ['-DWB_SHIM_VERSION="' + meson.project_version() + '"',
             '-DWB_AGENT_HUB="' + get_option('prefix') / get_option('libexecdir') /
             'waybox-agent-hub' + '"'],
  install: true,
)
