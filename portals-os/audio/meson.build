project('portals-audio', 'c',
  version: '0.1.0',
  license: 'MIT',
  meson_version: '>= 0.60',
  default_options: ['c_std=gnu11', 'warning_level=2', 'buildtype=debugoptimized'])

cc = meson.get_compiler('c')
alsa = dependency('alsa')
m = cc.find_library('m')
dl = cc.find_library('dl', required: false)
add_project_arguments(
  '-DPORTALS_AUDIO_VERSION="@0@"'.format(meson.project_version()),
  '-Wno-unused-parameter',
  '-D_GNU_SOURCE',
  language: 'c')

common = files('src/util.c', 'src/tagstruct.c', 'src/dsp.c', 'src/resample.c')
engine = files('src/device.c', 'src/alsa_cards.c', 'src/core.c')

executable('portals-audiod',
  common + engine + files('src/server.c', 'src/main.c'),
  include_directories: include_directories('src'),
  dependencies: [alsa, m],
  install: true)

install_data('systemd/portals-audio.service', 'systemd/portals-audio.socket',
  install_dir: get_option('prefix') / 'lib/systemd/user')
install_data('alsa/99-portals-audio.conf',
  install_dir: get_option('datadir') / 'portals/audio')

if get_option('tests')
  units = executable('test-units',
    common + files('tests/test_units.c'),
    include_directories: include_directories('src'),
    dependencies: [m, dl])
  test('units', units)
  # test_core.c includes core.c (to reach its internals)
  flow = executable('test-core',
    common + files('src/device.c', 'src/alsa_cards.c', 'tests/test_core.c'),
    include_directories: include_directories('src'),
    dependencies: [alsa, m])
  test('core', flow)
  # a libpulse client for the integration tests (when libpulse-dev is there)
  libpulse = dependency('libpulse', required: false)
  if libpulse.found()
    executable('pulse-client', 'tests/pulse_client.c', dependencies: [libpulse, m])
  endif
endif
