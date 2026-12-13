# portals-lock: the lock screen client (ext-session-lock-v1), with PAM.
libpam = cc.find_library('pam')
lock_proto_xml = wp_dir / 'staging/ext-session-lock/ext-session-lock-v1.xml'
lock_proto = [
  custom_target('lock-client-h', input: lock_proto_xml,
    output: 'ext-session-lock-v1-client-protocol.h',
    command: [scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
  custom_target('lock-code', input: lock_proto_xml,
    output: 'ext-session-lock-v1-protocol.c',
    command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
]
lock_args = get_option('tests') ? ['-DPL_TESTS'] : []
glib = dependency('glib-2.0')

executable('portals-lock', 'portals-lock.c', 'auth.c', lock_proto,
  c_args: lock_args,
  dependencies: [wayland_client, xkbcommon, cairo, pangocairo, glib, libpam, math],
  install: true)

install_data('portals-lock.pam', rename: 'portals-lock',
  install_dir: get_option('sysconfdir') / 'pam.d')

if get_option('tests')
  # The real PAM code against a fake libpam (tests/fakepam): reads a
  # password on stdin, prints ok / wrong / error.
  executable('pc-lock-auth-test', 'auth-test.c', 'auth.c', c_args: lock_args,
    dependencies: [libpam], install: false)
endif
