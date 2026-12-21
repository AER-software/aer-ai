cmake_minimum_required(VERSION 3.20)
set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "")
project(aer_ai VERSION 0.1.0 LANGUAGES C)
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
option(AA_WERROR "Warnings are errors" ON)
option(AA_SANITIZE "ASan+UBSan" OFF)
option(AA_TSAN "ThreadSanitizer" OFF)

add_library(aa_flags INTERFACE)
target_compile_options(aa_flags INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wvla
  -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes -Wno-sign-conversion
  # bounded snprintf truncation is the intended idiom; paths check the return value explicitly
  $<$<C_COMPILER_ID:GNU>:-Wno-format-truncation>
  $<$<BOOL:${AA_WERROR}>:-Werror>)
target_compile_definitions(aa_flags INTERFACE _DARWIN_C_SOURCE _DEFAULT_SOURCE _GNU_SOURCE
  AA_VERSION="${PROJECT_VERSION}")
if(AA_SANITIZE)
  target_compile_options(aa_flags INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
  target_link_options(aa_flags INTERFACE -fsanitize=address,undefined)
endif()
if(AA_TSAN)
  target_compile_options(aa_flags INTERFACE -fsanitize=thread)
  target_link_options(aa_flags INTERFACE -fsanitize=thread)
endif()
if(CMAKE_BUILD_TYPE MATCHES "Release|MinSizeRel")
  target_compile_options(aa_flags INTERFACE -fstack-protector-strong)
  if(APPLE)
    target_link_options(aa_flags INTERFACE -Wl,-dead_strip)
  else()
    target_compile_options(aa_flags INTERFACE -ffunction-sections -fdata-sections -D_FORTIFY_SOURCE=3)
    target_link_options(aa_flags INTERFACE -Wl,--gc-sections -Wl,-z,relro,-z,now)
  endif()
endif()

file(GLOB AA_CORE_SRC CONFIGURE_DEPENDS
  src/core/*.c src/store/*.c src/sched/*.c src/policy/*.c src/agents/*.c src/host/*.c
  src/api/*.c src/mcp/*.c src/git/*.c src/platform/*.c src/remote/*.c src/integrations/*.c src/notes/*.c)
add_library(aa_core STATIC ${AA_CORE_SRC})
target_include_directories(aa_core PUBLIC include src)
target_link_libraries(aa_core PUBLIC aa_flags)
if(NOT APPLE)
  find_package(Threads REQUIRED)
  find_library(AA_CRYPTO crypto)
  target_link_libraries(aa_core PUBLIC Threads::Threads m util ${AA_CRYPTO})
else()
  target_link_libraries(aa_core PUBLIC m)
endif()

add_executable(aer-ai src/cli/main.c)
target_link_libraries(aer-ai PRIVATE aa_core)
add_library(aa_ui STATIC src/ui/ui.c)
target_link_libraries(aa_ui PUBLIC aa_core)

# Linux desktop app (Wayland). Built when the Wayland, xkbcommon, FreeType and fontconfig dev files exist.
if(UNIX AND NOT APPLE)
  find_package(PkgConfig)
  if(PKG_CONFIG_FOUND)
    pkg_check_modules(AA_WL IMPORTED_TARGET wayland-client wayland-cursor xkbcommon freetype2 fontconfig zlib)
    pkg_get_variable(AA_WLPROTO wayland-protocols pkgdatadir)
    find_program(AA_WLSCANNER wayland-scanner)
  endif()
  if(AA_WL_FOUND AND AA_WLPROTO AND AA_WLSCANNER)
    set(xdgxml ${AA_WLPROTO}/stable/xdg-shell/xdg-shell.xml)
    set(xdggen ${CMAKE_BINARY_DIR}/gen)
    add_custom_command(OUTPUT ${xdggen}/xdg-shell-client-protocol.h ${xdggen}/xdg-shell-protocol.c
      COMMAND ${CMAKE_COMMAND} -E make_directory ${xdggen}
      COMMAND ${AA_WLSCANNER} client-header ${xdgxml} ${xdggen}/xdg-shell-client-protocol.h
      COMMAND ${AA_WLSCANNER} private-code ${xdgxml} ${xdggen}/xdg-shell-protocol.c
      DEPENDS ${xdgxml})
    add_library(aa_sw STATIC src/platform/linux/sw_canvas.c)
    target_link_libraries(aa_sw PUBLIC aa_ui PkgConfig::AA_WL m)
    add_executable(aer-ai-app src/platform/linux/app_wayland.c ${xdggen}/xdg-shell-protocol.c)
    set_source_files_properties(${xdggen}/xdg-shell-protocol.c PROPERTIES COMPILE_OPTIONS "-Wno-missing-variable-declarations;-Wno-pedantic")
    target_include_directories(aer-ai-app PRIVATE ${xdggen})
    target_link_libraries(aer-ai-app PRIVATE aa_sw Threads::Threads)
  else()
    message(STATUS "aer-ai-app (Wayland): dev packages not found, skipped")
  endif()
endif()

if(APPLE AND CMAKE_C_COMPILER_ID MATCHES "Clang")
  # Apple framework headers need clang blocks; gcc builds check the portable core only.
  # macOS app in C: AppKit via the Objective-C runtime, CoreGraphics/CoreText drawing.
  add_executable(aer-ai-app MACOSX_BUNDLE src/platform/apple/app_mac.c src/platform/apple/cg_canvas.c)
  target_link_libraries(aer-ai-app PRIVATE aa_ui "-framework AppKit" "-framework CoreText" "-framework CoreGraphics" "-framework ImageIO" objc)
  set_target_properties(aer-ai-app PROPERTIES OUTPUT_NAME "aer-ai-app"
    MACOSX_BUNDLE_INFO_PLIST ${PROJECT_SOURCE_DIR}/packaging/macos/Info.plist.in
    MACOSX_BUNDLE_BUNDLE_NAME "aer ai" MACOSX_BUNDLE_GUI_IDENTIFIER "dev.aer.ai" MACOSX_BUNDLE_BUNDLE_VERSION "0.1.0")
  # the bundle ships the host binary next to the app binary (the SDK autostarts it from there)
  add_custom_command(TARGET aer-ai-app POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:aer-ai> $<TARGET_FILE_DIR:aer-ai-app>/aer-ai)
  add_dependencies(aer-ai-app aer-ai)
endif()

add_executable(aer-ai-fake-agent tools/fake_agent.c)
target_link_libraries(aer-ai-fake-agent PRIVATE aa_core)

enable_testing()
file(GLOB AA_TESTS CONFIGURE_DEPENDS tests/test_*.c)
foreach(t ${AA_TESTS})
  get_filename_component(n ${t} NAME_WE)
  add_executable(${n} ${t})
  target_link_libraries(${n} PRIVATE aa_ui)
  add_test(NAME ${n} COMMAND ${n})
  set_tests_properties(${n} PROPERTIES ENVIRONMENT
    "AA_FAKE_AGENT=$<TARGET_FILE:aer-ai-fake-agent>;AA_CLI=$<TARGET_FILE:aer-ai>;AA_SRC=${PROJECT_SOURCE_DIR}")
endforeach()
if(APPLE AND TARGET test_qr) # independent decode of our QR output by the system's detector
  target_compile_definitions(test_qr PRIVATE AA_QR_DECODE_COREIMAGE)
  target_link_libraries(test_qr PRIVATE "-framework CoreImage" "-framework CoreGraphics" "-framework Foundation" objc)
endif()

file(GLOB AA_VERIFY CONFIGURE_DEPENDS verify/*.c)
foreach(v ${AA_VERIFY})
  get_filename_component(n ${v} NAME_WE)
  add_executable(${n} ${v})
  target_link_libraries(${n} PRIVATE aa_core)
endforeach()
file(GLOB AA_BENCH CONFIGURE_DEPENDS bench/*.c)
foreach(b ${AA_BENCH})
  get_filename_component(n ${b} NAME_WE)
  add_executable(${n} ${b})
  target_link_libraries(${n} PRIVATE aa_core)
endforeach()

include(GNUInstallDirs)
install(TARGETS aer-ai RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES include/aer_ai/aer_ai.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/aer_ai)
