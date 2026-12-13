# portals-compositor: the Portals Wayland compositor (C, wlroots 0.18).
#   meson setup build && ninja -C build
project('portals-compositor', 'c',
  version: '0.1.0',
  license: 'MIT',
  meson_version: '>=1.0',
  default_options: ['c_std=c11', 'warning_level=2', 'buildtype=release'])

cc = meson.get_compiler('c')
add_project_arguments(
  '-DWLR_USE_UNSTABLE',
  '-DPC_VERSION="@0@"'.format(meson.project_version()),
  '-Wno-unused-parameter',
  '-Wno-missing-field-initializers',
  language: 'c')

wlroots = dependency('wlroots-0.18')
wayland_server = dependency('wayland-server')
wayland_client = dependency('wayland-client')
wayland_protos = dependency('wayland-protocols', version: '>=1.32')
xkbcommon = dependency('xkbcommon')
libdrm = dependency('libdrm').partial_dependency(compile_args: true, includes: true)
pixman = dependency('pixman-1')
cairo = dependency('cairo')
pangocairo = dependency('pangocairo')
libinput = dependency('libinput')
# logind (lock on "loginctl lock-session", lock before suspend): optional
libsystemd = dependency('libsystemd', required: get_option('logind'))
add_project_arguments('-DHAVE_LOGIND=@0@'.format(libsystemd.found() ? 1 : 0), language: 'c')
math = cc.find_library('m')

# Xwayland: on by default (Wine needs it); -Dxwayland=disabled builds without.
have_xwayland = false
xcb = []
if not get_option('xwayland').disabled()
  wlr_has_xwayland = wlroots.get_variable(pkgconfig: 'have_xwayland', default_value: 'false') == 'true'
  xcb = dependency('xcb', required: get_option('xwayland'))
  have_xwayland = wlr_has_xwayland and xcb.found()
  if get_option('xwayland').enabled() and not have_xwayland
    error('xwayland: wlroots was built without it')
  endif
endif
add_project_arguments('-DHAVE_XWAYLAND=@0@'.format(have_xwayland ? 1 : 0), language: 'c')

# Wayland protocol code generated from the XML files.
scanner = find_program(dependency('wayland-scanner', native: true)
  .get_variable(pkgconfig: 'wayland_scanner'), native: true)
wp_dir = wayland_protos.get_variable(pkgconfig: 'pkgdatadir')
protocols = {
  'xdg-shell': wp_dir / 'stable/xdg-shell/xdg-shell.xml',
  'xdg-decoration-unstable-v1': wp_dir / 'unstable/xdg-decoration/xdg-decoration-unstable-v1.xml',
  'cursor-shape-v1': wp_dir / 'staging/cursor-shape/cursor-shape-v1.xml',
  'tablet-unstable-v2': wp_dir / 'unstable/tablet/tablet-unstable-v2.xml',
  'wlr-layer-shell-unstable-v1': 'protocols/wlr-layer-shell-unstable-v1.xml',
  'wlr-foreign-toplevel-management-unstable-v1': 'protocols/wlr-foreign-toplevel-management-unstable-v1.xml',
  'wlr-screencopy-unstable-v1': 'protocols/wlr-screencopy-unstable-v1.xml',
  'wlr-output-power-management-unstable-v1': 'protocols/wlr-output-power-management-unstable-v1.xml',
  'wlr-output-management-unstable-v1': 'protocols/wlr-output-management-unstable-v1.xml',
  'wlr-gamma-control-unstable-v1': 'protocols/wlr-gamma-control-unstable-v1.xml',
  'wlr-virtual-pointer-unstable-v1': 'protocols/wlr-virtual-pointer-unstable-v1.xml',
  'virtual-keyboard-unstable-v1': 'protocols/virtual-keyboard-unstable-v1.xml',
  'input-method-unstable-v2': 'protocols/input-method-unstable-v2.xml',
  'ext-session-lock-v1': wp_dir / 'staging/ext-session-lock/ext-session-lock-v1.xml',
  'ext-idle-notify-v1': wp_dir / 'staging/ext-idle-notify/ext-idle-notify-v1.xml',
  'tearing-control-v1': wp_dir / 'staging/tearing-control/tearing-control-v1.xml',
  'pointer-constraints-unstable-v1': wp_dir / 'unstable/pointer-constraints/pointer-constraints-unstable-v1.xml',
  'relative-pointer-unstable-v1': wp_dir / 'unstable/relative-pointer/relative-pointer-unstable-v1.xml',
  'keyboard-shortcuts-inhibit-unstable-v1': wp_dir / 'unstable/keyboard-shortcuts-inhibit/keyboard-shortcuts-inhibit-unstable-v1.xml',
  'text-input-unstable-v3': wp_dir / 'unstable/text-input/text-input-unstable-v3.xml',
  'idle-inhibit-unstable-v1': wp_dir / 'unstable/idle-inhibit/idle-inhibit-unstable-v1.xml',
}
server_headers = []
client_headers = []
protocol_code = []
foreach name, xml : protocols
  server_headers += custom_target(name + '-server-h', input: xml,
    output: name + '-protocol.h', command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
  client_headers += custom_target(name + '-client-h', input: xml,
    output: name + '-client-protocol.h', command: [scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
  protocol_code += custom_target(name + '-c', input: xml,
    output: name + '-protocol.c', command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
endforeach

sources = files(
  'src/config.c', 'src/control.c', 'src/decor.c', 'src/display.c', 'src/idle.c',
  'src/input.c', 'src/lock.c', 'src/logind.c', 'src/main.c', 'src/output.c',
  'src/pointer.c', 'src/textinput.c', 'src/view.c', 'src/xdg.c')
if have_xwayland
  sources += files('src/xwayland.c')
endif

executable('portals-compositor', sources, server_headers,
  dependencies: [wlroots, wayland_server, xkbcommon, libdrm, pixman, cairo, pangocairo,
    libinput, math, xcb, libsystemd],
  install: true)

# Test client (not installed): windows, a taskbar, the taskbar's window list,
# screenshots. Used by tests/test_compositor.py.
if get_option('tests')
  executable('pc-test-client', 'tests/client.c', client_headers, protocol_code,
    dependencies: [wayland_client, cairo, math, xkbcommon],
    install: false)
endif

# portals-lock: the lock screen (clock, then password; PAM service portals-lock).
subdir('lockscreen')

install_data('session/portals-session', install_dir: get_option('libexecdir') / 'portals-compositor',
  install_mode: 'rwxr-xr-x')
install_data('session/portals-preview.desktop', install_dir: get_option('datadir') / 'wayland-sessions')
install_data('session/portals-portals.conf', install_dir: get_option('datadir') / 'xdg-desktop-portal')
install_data('session/compositor.conf', install_dir: get_option('sysconfdir') / 'portals')
if get_option('tests')
  subdir('tests/fakepam')
endif
