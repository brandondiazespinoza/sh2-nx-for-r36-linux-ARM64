cmake_minimum_required(VERSION 3.20)
project(sh2nx C)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

file(GLOB RT CONFIGURE_DEPENDS src/runtime/*.c src/win32/*.c src/d3d8/*.c src/game/*.c)

# The launcher's images are built into the binary (src/d3d8/launcher.c).
file(SHA1 ${CMAKE_SOURCE_DIR}/assets/splash.png SPLASH_SHA1)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS assets/splash.png)

if(NINTENDO_SWITCH)
  # ---- Switch: monolithic build (unchanged). Needs the generated src/recomp/gen/*.c ----
  file(GLOB GEN CONFIGURE_DEPENDS src/recomp/gen/*.c)
  add_executable(sh2 ${GEN} ${RT})
  target_include_directories(sh2 PRIVATE src/recomp/gen)
  # Lifted code relies on wrapping arithmetic and type punning through guest memory.
  target_compile_options(sh2 PRIVATE -fwrapv -fno-strict-aliasing)
  set_source_files_properties(${GEN} PROPERTIES COMPILE_OPTIONS "-w")
  set_source_files_properties(src/d3d8/launcher.c PROPERTIES COMPILE_DEFINITIONS
                              "SRC_DIR=\"${CMAKE_SOURCE_DIR}\";SPLASH_SHA1=\"${SPLASH_SHA1}\""
                              OBJECT_DEPENDS "${CMAKE_SOURCE_DIR}/assets/splash.png;${CMAKE_SOURCE_DIR}/docs/banner.png;${CMAKE_SOURCE_DIR}/assets/font.png")

  # The movies (src/win32/bink.c): FFmpeg's Bink decoders. On Fedora: dnf install ffmpeg-free-devel.
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libswscale libswresample libavutil)
  target_link_libraries(sh2 PRIVATE PkgConfig::FFMPEG)

  # Built with the devkitPro toolchain (tools/build-switch.sh); OpenGL comes through EGL and mesa.
  target_include_directories(sh2 PRIVATE ${DEVKITPRO}/portlibs/switch/include)
  target_link_libraries(sh2 PRIVATE SDL2 EGL glapi drm_nouveau stdc++ pthread m)
  # The release NRO: no log (log=1, nxlink), call trace or debugging hooks. -DSH2_LEAN=OFF brings them back.
  option(SH2_LEAN "Switch build without logs, traces or debugging hooks" ON)
  if(SH2_LEAN)
    target_compile_definitions(sh2 PRIVATE SH2_LEAN RECOMP_NO_ICALL_TRACE)
  endif()
  nx_generate_nacp(sh2.nacp NAME "Silent Hill 2" AUTHOR "sh2-nx" VERSION "1.03")
  nx_create_nro(sh2 OUTPUT sh2-nx.nro NACP sh2.nacp NOICON)
else()
  # ---- Linux ARM64 (PortMaster): split architecture --------------------------------
  # `sh2` is the open-source host. The recompiled game code lives in sh2_recomp.so, generated on
  # the user's PC from their own sh2pc.exe (SH2-Bin-Generator). No src/recomp/gen/ is needed here.
  enable_language(CXX)
  include(CheckCCompilerFlag)

  set(SH2_RECOMP_SO "" CACHE FILEPATH "Path to the generated sh2_recomp.so to link against (or a stub, see tools/build_host.py)")
  if(NOT SH2_RECOMP_SO OR NOT EXISTS "${SH2_RECOMP_SO}")
    message(FATAL_ERROR "Set -DSH2_RECOMP_SO=/path/to/sh2_recomp.so (generated with SH2-Bin-Generator). "
                        "tools/build_host.py can build a link-only stub when you do not have one yet.")
  endif()

  # etcpak (ETC2 texture compression), C++20 without exceptions or RTTI.
  add_library(etcpak STATIC
    third_party/etcpak/ProcessRGB.cpp
    third_party/etcpak/Tables.cpp
    third_party/etcpak/Dither.cpp
    third_party/etcpak/sh2_etc_wrap.cpp)
  target_compile_features(etcpak PRIVATE cxx_std_20)
  target_compile_options(etcpak PRIVATE -fno-exceptions -fno-rtti -fno-math-errno
                         -Wno-logical-not-parentheses -Wno-return-type)
  target_include_directories(etcpak PRIVATE third_party/etcpak)
  set_target_properties(etcpak PROPERTIES POSITION_INDEPENDENT_CODE ON)

  add_executable(sh2 ${RT})
  # recomp_types.h (third_party/.../runtime) is the only thing the host needs from recomp.
  target_include_directories(sh2 PRIVATE
    src src/runtime src/d3d8 src/game
    third_party/xboxrecomp/templates/runtime)
  target_compile_definitions(sh2 PRIVATE SH2_LINUX SH2_GLES RECOMP_NO_ICALL_TRACE _GNU_SOURCE)
  # Lifted code relies on wrapping arithmetic and type punning through guest memory.
  target_compile_options(sh2 PRIVATE -O3 -fwrapv -fno-strict-aliasing -fno-math-errno)
  check_c_compiler_flag(-mcpu=cortex-a35 SH2_HAVE_CORTEX_A35)
  if(SH2_HAVE_CORTEX_A35)
    target_compile_options(sh2 PRIVATE -mcpu=cortex-a35)
  endif()
  set_source_files_properties(src/d3d8/launcher.c PROPERTIES COMPILE_DEFINITIONS
                              "SRC_DIR=\"${CMAKE_SOURCE_DIR}\";SPLASH_SHA1=\"${SPLASH_SHA1}\""
                              OBJECT_DEPENDS "${CMAKE_SOURCE_DIR}/assets/splash.png;${CMAKE_SOURCE_DIR}/docs/banner.png;${CMAKE_SOURCE_DIR}/assets/font.png")

  # The movies (src/win32/bink.c): FFmpeg's Bink decoders (shipped in release/SilentHill2/lib).
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libswscale libswresample libavutil)
  # GL is loaded at run time through SDL (src/d3d8/gl.c), so nothing links libGL.
  find_package(SDL2 REQUIRED)

  # ENABLE_EXPORTS = -Wl,--export-dynamic: sh2_recomp.so resolves engine symbols
  # (ee_populate_flat_table, rt_resolve, g_eax, ...) from the host.
  # Linking the .so by path gives DT_NEEDED sh2_recomp.so (its SONAME); RUNPATH $ORIGIN lets
  # the loader find it next to the binary. No dlopen involved.
  set_target_properties(sh2 PROPERTIES
    ENABLE_EXPORTS ON
    BUILD_WITH_INSTALL_RPATH TRUE
    INSTALL_RPATH "$ORIGIN")
  target_link_options(sh2 PRIVATE
    -Wl,--enable-new-dtags -Wl,--no-gc-sections -Wl,--allow-shlib-undefined)
  target_link_libraries(sh2 PRIVATE
    etcpak "${SH2_RECOMP_SO}" PkgConfig::FFMPEG SDL2::SDL2 m pthread dl stdc++)
endif()
