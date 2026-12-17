windows_inc = include_directories('../standalone_runner/third_party', '../core')
windows_cpp_link_args = [
  '-static',
  '-nostdlib++',
  '-Wl,--start-group',
  '-lstdc++',
  '-lwinpthread',
  '-Wl,--end-group',
  '-pthread',
]

executable('dlssnr_helper',
  '../helper/main.cpp',
  '../helper/dx_bridge.cpp',
  '../core/ngx_snippet.cpp',
  '../core/guard.cpp',
  include_directories: windows_inc,
  link_args: windows_cpp_link_args,
  install: false,
  gui_app: true
)

# The DX12 / DX11 hook (stage 1a): a dxgi.dll proxy, copied next to a game's .exe.
shared_library('dxgi', '../dx_hook/dxgi_proxy.cpp',
  name_prefix: '',
  cpp_args: ['-DWIN32_LEAN_AND_MEAN', '-DNOMINMAX', '-femulated-tls'],
  link_args: windows_cpp_link_args + ['-Wl,--allow-multiple-definition',
                                      meson.current_source_dir() / '../dx_hook/dxgi.def'],
  install: false,
)

executable('smoke', '../test_layer/smoke.cpp',
  include_directories: windows_inc,
  link_args: windows_cpp_link_args,
  install: false,
)

# Keep a descriptive alias for the Windows cross build's analyzer target.
if scan_build.found()
  run_target('analyze-windows',
    command: [scan_build, '--status-bugs', 'ninja', '-C', meson.project_build_root()],
  )
endif

# The Vulkan layer as a native Windows DLL (WINDOWS_PORT.md stage 1), with its manifests and the
# install scripts copied beside it, so build/windows/windows is the whole Windows install.
# -Dwindows_layer=false leaves it out (the Linux packages only need the helper from this build).
if get_option('windows_layer')
  # The same sources as the Linux layer, except hotkey_win.cpp; common/platform.h carries the rest of the
  # differences. The .def file keeps the exports to the loader's
  # entry points, as dlssnr.map does on Linux.
  layer_win_sources = files(
    '../layer_linux/src/layer.cpp',
    '../layer_linux/src/shader_vk.cpp',
    '../layer_linux/src/dlssnr_pass.cpp',
    '../layer_linux/src/composition.cpp',
    '../layer_linux/src/capture.cpp',
    '../layer_linux/src/scaler_vk.cpp',
    '../layer_linux/src/hotkey_win.cpp',
    '../layer_linux/src/crossfade/crossfade_vk.cpp',
    '../layer_linux/src/motion/globalmotion_vk.cpp',
    '../layer_linux/src/badge/badge_vk.cpp',
    '../layer_linux/src/osd/osd_vk.cpp',
    '../layer_linux/src/warp/framewarp.cpp',
    '../layer_linux/src/warp/mouse_win.cpp',
  )

  shared_library('VkLayer_NV_dlssnr', layer_win_sources,
    name_prefix: '',
    include_directories: include_directories('../layer_linux/src', '../standalone_runner/third_party'),
    # MinGW's libstdc++ keeps std::call_once's state in emulated TLS; clang must match it to link.
    cpp_args: ['-DWIN32_LEAN_AND_MEAN', '-DNOMINMAX', '-femulated-tls'],
    # clang emits GCC 13's out-of-line std::string::_M_replace_cold in the objects as well as libstdc++.a
    # having it; both copies are the same library code, so the linker may keep either.
    link_args: windows_cpp_link_args + ['-Wl,--allow-multiple-definition',
                                        meson.current_source_dir() / 'VkLayer_NV_dlssnr.def'],
    install: false,
  )

  foreach f : ['VkLayer_NV_dlssnr.json', 'VkLayer_NV_dlssnr_auto.json', 'install.ps1', 'uninstall.ps1', 'game-setup.ps1',
            'update.ps1']
    configure_file(input: f, output: f, copy: true)
  endforeach
endif
