# A fake libpam.so.0 for tests: portals-lock's PAM code runs against it when
# LD_LIBRARY_PATH points here. Never installed.
shared_library('pam', 'fakepam.c',
  version: '0.0.0', soversion: '0',
  link_args: ['-Wl,--version-script=' + meson.current_source_dir() / 'fakepam.map'],
  link_depends: 'fakepam.map',
  install: false)
