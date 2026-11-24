# The GTK4 + libadwaita interface. Optional: skipped with a message when GTK 4.12+ or libadwaita 1.4+ is missing
# (Arch/CachyOS: gtk4 libadwaita; Ubuntu/Debian: libgtk-4-dev libadwaita-1-dev), so the rest of the build never depends on it.
gtk4_dep = dependency('gtk4', version: '>=4.12', required: false)
adw_dep = dependency('libadwaita-1', version: '>=1.4', required: false)

if gtk4_dep.found() and adw_dep.found()
  executable('dlssnr_gui_gtk',
    files(
      'main.cpp',
      '../layer_linux/src/hotkey.cpp',
      '../common/runner_discovery.cpp',
    ),
    include_directories: include_directories('../common', '../layer_linux/src'),
    dependencies: [gtk4_dep, adw_dep, meson.get_compiler('cpp').find_library('dl', required: false)],
    link_args: ['-static-libstdc++', '-static-libgcc'],
    install: false,
  )
else
  message('GTK 4.12+ or libadwaita 1.4+ not found: dlssnr_gui_gtk is skipped (Arch/CachyOS: pacman -S gtk4 libadwaita)')
endif
