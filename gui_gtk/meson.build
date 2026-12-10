# The GTK4 + libadwaita interface. Optional: skipped with a message when GTK 4.12+ or libadwaita 1.4+ is missing
# (Arch/CachyOS: gtk4 libadwaita; Ubuntu/Debian: libgtk-4-dev libadwaita-1-dev), so the rest of the build never depends on it.
gtk4_dep = dependency('gtk4', version: '>=4.12', required: false)
adw_dep = dependency('libadwaita-1', version: '>=1.4', required: false)

if host_machine.system() == 'windows'
  # Native Windows (WINDOWS_PORT.md stage 3): the same window. Linux-only parts are greyed out in it.
  # GUI subsystem: no console window behind it.
  if not (gtk4_dep.found() and adw_dep.found())
    error('windows_gui: GTK4/libadwaita not found; run windows/fetch_gtk_sysroot.sh and use meson/cross-clang-ucrt64-gtk.ini')
  endif
  executable('dlssnr_gui',
    files(
      'main.cpp',
      '../layer_linux/src/hotkey_win.cpp',
      '../common/runner_discovery.cpp',
    ),
    include_directories: include_directories('../common', '../layer_linux/src'),
    cpp_args: ['-DWIN32_LEAN_AND_MEAN', '-DNOMINMAX'],
    dependencies: [gtk4_dep, adw_dep],
    # libstdc++-6.dll, libgcc_s_seh-1.dll and libwinpthread-1.dll ship in the bundle (windows/bundle_gui.sh).
    link_args: ['-lpthread', '-ldwmapi'],
    win_subsystem: 'windows',
    install: false,
  )
elif gtk4_dep.found() and adw_dep.found()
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
