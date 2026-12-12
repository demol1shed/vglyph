cmake_minimum_required(VERSION 3.25)
project(vglyph VERSION 0.0.0 LANGUAGES CXX)

option(VGLYPH_ENABLE_SANITIZERS "Enable ASan + UBSan (GCC/Clang only)" OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Shared compile options for every vglyph target (no exceptions, no RTTI).
add_library(vglyph-options INTERFACE)
if(MSVC)
  # /external:W0 silences SYSTEM headers (FFmpeg, third_party) under /W4 /WX.
  target_compile_options(vglyph-options INTERFACE /W4 /WX /EHs-c- /GR- /external:W0)
  target_compile_definitions(vglyph-options INTERFACE _HAS_EXCEPTIONS=0)
else()
  target_compile_options(vglyph-options INTERFACE
    -Wall -Wextra -Werror -Wpedantic -Wconversion -Wshadow
    -fno-exceptions -fno-rtti)
  if(VGLYPH_ENABLE_SANITIZERS)
    target_compile_options(vglyph-options INTERFACE
      -fsanitize=address,undefined -fno-sanitize-recover=all
      -fno-omit-frame-pointer)
    target_link_options(vglyph-options INTERFACE
      -fsanitize=address,undefined)
  endif()
endif()

# FFmpeg: vcpkg (Windows CI, `media` feature) or the system packages through
# pkg-config (Linux). Exposed as one INTERFACE target; headers are SYSTEM so
# -Werror never applies to them.
add_library(vglyph-ffmpeg INTERFACE)
if(VCPKG_TOOLCHAIN)
  find_package(FFMPEG REQUIRED)
  target_include_directories(vglyph-ffmpeg SYSTEM INTERFACE ${FFMPEG_INCLUDE_DIRS})
  target_link_directories(vglyph-ffmpeg INTERFACE ${FFMPEG_LIBRARY_DIRS})
  target_link_libraries(vglyph-ffmpeg INTERFACE ${FFMPEG_LIBRARIES})
else()
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
    libavformat libavcodec libswscale libavutil)
  target_link_libraries(vglyph-ffmpeg INTERFACE PkgConfig::FFMPEG)
endif()

# The default font is embedded as a generated header (SPEC 7.1), so a build
# needs no font file at run time.
set(VGLYPH_FONT_FILE ${CMAKE_SOURCE_DIR}/assets/fonts/JetBrainsMono-Regular.ttf)
set(VGLYPH_FONT_HEADER ${CMAKE_BINARY_DIR}/generated/vglyph_embedded_font.hpp)
add_custom_command(
  OUTPUT ${VGLYPH_FONT_HEADER}
  COMMAND ${CMAKE_COMMAND} -DINPUT=${VGLYPH_FONT_FILE} -DOUTPUT=${VGLYPH_FONT_HEADER}
          -P ${CMAKE_SOURCE_DIR}/cmake/embed_file.cmake
  DEPENDS ${VGLYPH_FONT_FILE} ${CMAKE_SOURCE_DIR}/cmake/embed_file.cmake
  COMMENT "Embedding the default font")

add_library(vglyph-core STATIC
  ${VGLYPH_FONT_HEADER}
  src/core/convert.cpp
  src/core/utf8.cpp
  src/core/version.cpp
  src/media/ffmpeg_error.cpp
  src/media/media_exporter.cpp
  src/media/quantize.cpp
  src/media/media_reader.cpp
  src/render/glyph_atlas.cpp
  src/render/rasterizer.cpp
  src/render/text_serializer.cpp)
target_include_directories(vglyph-core PUBLIC include PRIVATE src/core src/media)
# The one place that knows the version: project(VERSION) above.
set_source_files_properties(src/core/version.cpp PROPERTIES
  COMPILE_DEFINITIONS "VGLYPH_VERSION=\"${PROJECT_VERSION}\"")
# Vendored single headers are SYSTEM, so -Werror never applies to them.
target_include_directories(vglyph-core SYSTEM PRIVATE third_party)
target_include_directories(vglyph-core PRIVATE ${CMAKE_BINARY_DIR}/generated)
target_link_libraries(vglyph-core PRIVATE vglyph-options vglyph-ffmpeg)
if(MSVC)
  # stb_truetype.h has non-ASCII characters in two comments.
  set_source_files_properties(src/render/glyph_atlas.cpp PROPERTIES COMPILE_OPTIONS /utf-8)
endif()

# CLI logic as a static library so the tests can link it; main.cpp stays tiny.
# platform_*.cpp are the only files that include OS console headers.
add_library(vglyph-cli-impl STATIC
  src/cli/args.cpp
  src/cli/commands.cpp
  src/cli/player.cpp)
if(WIN32)
  target_sources(vglyph-cli-impl PRIVATE src/cli/platform_win32.cpp)
else()
  target_sources(vglyph-cli-impl PRIVATE src/cli/platform_posix.cpp)
endif()
target_include_directories(vglyph-cli-impl PUBLIC src/cli)
target_link_libraries(vglyph-cli-impl PUBLIC vglyph-core PRIVATE vglyph-options)

add_executable(vglyph src/cli/main.cpp)
target_link_libraries(vglyph PRIVATE vglyph-cli-impl vglyph-options)
if(MSVC)
  # UTF-8 active code page: argv and file names arrive as UTF-8 on Windows.
  target_sources(vglyph PRIVATE src/cli/vglyph.manifest)
endif()

# Developer benchmark (SPEC section 9 targets): built so it cannot rot, never installed.
add_executable(vglyph-bench bench/bench.cpp)
target_link_libraries(vglyph-bench PRIVATE vglyph-cli-impl vglyph-options)

# Install rules (also what CPack packages). Only the CLI and the license texts
# are installed: vglyph-bench and the tests are developer tools (SPEC 2.1).
include(GNUInstallDirs)
install(TARGETS vglyph RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES LICENSE THIRD_PARTY_LICENSES.md assets/fonts/OFL.txt
        DESTINATION ${CMAKE_INSTALL_DOCDIR})
if(WIN32)
  # vcpkg copies FFmpeg, x264 and zlib DLLs next to vglyph.exe. They are plain
  # libraries to CMake, not imported targets, so glob that directory (not
  # recursively: vcpkg_installed below it holds the same files).
  install(CODE "
    file(GLOB vglyph_dlls \"$<TARGET_FILE_DIR:vglyph>/*.dll\")
    file(INSTALL \${vglyph_dlls} DESTINATION \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}\")")
  # The MSVC and Universal C runtime DLLs, so the archive runs on a machine
  # without the Visual C++ redistributable.
  set(CMAKE_INSTALL_UCRT_LIBRARIES TRUE)
  set(CMAKE_INSTALL_SYSTEM_RUNTIME_DESTINATION ${CMAKE_INSTALL_BINDIR})
  include(InstallRequiredSystemLibraries)
endif()

enable_testing()
add_executable(vglyph-smoke-test tests/smoke_test.cpp)
target_link_libraries(vglyph-smoke-test PRIVATE vglyph-core vglyph-options)
add_test(NAME smoke COMMAND vglyph-smoke-test)

# Registers tests/<name>_test.cpp as the CTest test "<name>".
function(add_vglyph_test name)
  add_executable(vglyph-${name}-test tests/${name}_test.cpp)
  target_link_libraries(vglyph-${name}-test PRIVATE vglyph-core vglyph-options)
  add_test(NAME ${name} COMMAND vglyph-${name}-test)
endfunction()

add_vglyph_test(error)
add_vglyph_test(grid)
add_vglyph_test(convert)
add_vglyph_test(utf8)
add_vglyph_test(text_serializer)

# Replaces the global operator new to count allocations in the rasterizer loop.
add_vglyph_test(rasterizer)

# Tests of internal (non-installed) headers need the private include dirs.
add_vglyph_test(ffmpeg_error)
target_include_directories(vglyph-ffmpeg_error-test PRIVATE src/media)

# Builds fixtures with FFmpeg's encoders, so it needs FFmpeg's headers directly.
add_vglyph_test(media_reader)
target_include_directories(vglyph-media_reader-test PRIVATE src/media src/core)
target_link_libraries(vglyph-media_reader-test PRIVATE vglyph-ffmpeg)

# Round-trips the exporters through MediaReader; also tests the internal quantizer.
add_vglyph_test(media_exporter)
target_include_directories(vglyph-media_exporter-test PRIVATE src/media)
target_link_libraries(vglyph-media_exporter-test PRIVATE vglyph-ffmpeg)

# CLI tests link the CLI library (which brings in its own include directory).
add_vglyph_test(cli_args)
target_link_libraries(vglyph-cli_args-test PRIVATE vglyph-cli-impl)

# Decodes key bytes (arrow-key escape sequences) without a terminal.
add_vglyph_test(keys)
target_link_libraries(vglyph-keys-test PRIVATE vglyph-cli-impl)

# Writes fixtures with FFmpeg's encoders, like the media_reader test.
add_vglyph_test(cli_convert)
target_include_directories(vglyph-cli_convert-test PRIVATE src/media)
target_link_libraries(vglyph-cli_convert-test PRIVATE vglyph-cli-impl vglyph-ffmpeg)

# Replaces the global operator new to count allocations in the frame hot path.
add_vglyph_test(player)
target_link_libraries(vglyph-player-test PRIVATE vglyph-cli-impl)

# Packaging (`cpack` in the build directory): a .deb and a .tar.gz on Linux, a
# .zip on Windows. Must come after every install() rule.
set(CPACK_PACKAGE_NAME vglyph)
set(CPACK_PACKAGE_VERSION ${PROJECT_VERSION})
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY
    "ASCII art converter and player for photos, GIFs and videos")
set(CPACK_PACKAGE_CONTACT "vglyph contributors <87236892+demol1shed@users.noreply.github.com>")
set(CPACK_PACKAGE_HOMEPAGE_URL https://github.com/demol1shed/vglyph)
set(CPACK_RESOURCE_FILE_LICENSE ${CMAKE_SOURCE_DIR}/LICENSE)
if(WIN32)
  set(CPACK_GENERATOR ZIP)
  set(CPACK_PACKAGE_FILE_NAME vglyph-${PROJECT_VERSION}-windows-x64)
else()
  set(CPACK_GENERATOR "DEB;TGZ")
  set(CPACK_PACKAGE_FILE_NAME vglyph-${PROJECT_VERSION}-linux-${CMAKE_SYSTEM_PROCESSOR})
  # The .deb uses the Debian naming (vglyph_<version>_<arch>.deb) and lets
  # dpkg-shlibdeps derive the FFmpeg runtime dependencies from the binary.
  set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
  set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
  set(CPACK_DEBIAN_PACKAGE_SECTION graphics)
endif()
include(CPack)
