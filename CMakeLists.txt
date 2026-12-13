cmake_minimum_required(VERSION 3.28)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" CLIPPI_VERSION LIMIT_COUNT 1)
project(Clippi VERSION "${CLIPPI_VERSION}" LANGUAGES NONE)
if(NOT CMAKE_HOST_SYSTEM_NAME MATCHES "^(Windows|Darwin|Linux)$" OR
   NOT CMAKE_SYSTEM_NAME MATCHES "^(Windows|Darwin|Linux)$")
  message(FATAL_ERROR "Clippi supports only Windows, macOS, and Linux (host: ${CMAKE_HOST_SYSTEM_NAME}, target: ${CMAKE_SYSTEM_NAME}).")
endif()
enable_language(C CXX)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS VERSION)

option(CLIPPI_BUILD_CLI "Build the CLI and its networking dependencies" ON)
option(CLIPPI_BUILD_TESTS "Build the offline-by-default test runner" OFF)
option(CLIPPI_BUILD_EXAMPLES "Build the offline core example" OFF)
option(CLIPPI_WERROR "Treat Clippi compiler warnings as errors" ON)
option(CLIPPI_STATIC_LINUX "Statically link Linux executables against musl and static OpenSSL" OFF)
set(CLIPPI_SANITIZE "none" CACHE STRING "Sanitizer mode: none, address, thread")
set_property(CACHE CLIPPI_SANITIZE PROPERTY STRINGS none address thread)
if(NOT CLIPPI_SANITIZE MATCHES "^(none|address|thread)$")
  message(FATAL_ERROR "CLIPPI_SANITIZE must be none, address, or thread (got: ${CLIPPI_SANITIZE})")
endif()
if(MSVC AND CLIPPI_SANITIZE STREQUAL "thread")
  message(FATAL_ERROR "CLIPPI_SANITIZE=thread is not supported on MSVC")
endif()
if(CLIPPI_STATIC_LINUX)
  if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "CLIPPI_STATIC_LINUX is only supported on Linux")
  endif()
  if(NOT CLIPPI_SANITIZE STREQUAL "none")
    message(FATAL_ERROR "CLIPPI_STATIC_LINUX cannot be combined with sanitizers")
  endif()
  set(OPENSSL_USE_STATIC_LIBS ON CACHE BOOL "" FORCE)
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:DebugDLL>")
if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build configuration" FORCE)
endif()
foreach(kind RUNTIME ARCHIVE LIBRARY)
  # Keep paths identical for single- and multi-configuration generators.
  set(CMAKE_${kind}_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/$<0:>")
endforeach()

if(MSVC)
  string(REGEX REPLACE " /W[0-4]| /GR| /EH[a-z-]+" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
else()
  # C++ objects use only the C runtime; do not add a C++ runtime at link time.
  list(REMOVE_ITEM CMAKE_CXX_IMPLICIT_LINK_LIBRARIES stdc++ c++ c++abi)
endif()

function(clippi_target target)
  if(MSVC)
    target_compile_options(${target} PRIVATE
      "$<$<COMPILE_LANGUAGE:CXX>:/GR-;/EHs-c-;/W4;/permissive-;/Zc:__cplusplus;/utf-8;/sdl;/we4062;/we4150;/we4700;/we4715;/w44296>")
    if(CLIPPI_WERROR)
      target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/WX>")
    endif()
    if(CLIPPI_SANITIZE STREQUAL "address")
      target_compile_options(${target} PRIVATE /fsanitize=address /Zi)
      target_link_options(${target} PRIVATE /DEBUG /STACK:8388608)
    else()
      target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/guard:cf>")
      target_link_options(${target} PRIVATE /GUARD:CF)
    endif()
    target_compile_definitions(${target} PRIVATE
      _HAS_EXCEPTIONS=0 NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
  else()
    target_compile_options(${target} PRIVATE
      -fno-exceptions -fno-rtti -fno-threadsafe-statics -nostdinc++
      -Wall -Wextra -Wundef -Wshadow -Wformat=2 -Wnull-dereference -Wimplicit-fallthrough
      -ftrivial-auto-var-init=zero -fstack-protector-strong)
    if(CLIPPI_WERROR)
      target_compile_options(${target} PRIVATE -Werror)
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      target_link_options(${target} PRIVATE -Wl,-z,relro,-z,now -Wl,-z,noexecstack)
      if(CLIPPI_STATIC_LINUX)
        get_target_property(target_type ${target} TYPE)
        if(target_type STREQUAL "EXECUTABLE")
          target_link_options(${target} PRIVATE -static)
        endif()
      endif()
    endif()
    if(CLIPPI_SANITIZE STREQUAL "address")
      target_compile_options(${target} PRIVATE
        -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
      target_link_options(${target} PRIVATE -fsanitize=address,undefined)
    elseif(CLIPPI_SANITIZE STREQUAL "thread")
      target_compile_options(${target} PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
      target_link_options(${target} PRIVATE -fsanitize=thread)
    endif()
    set_target_properties(${target} PROPERTIES LINKER_LANGUAGE C)
  endif()
endfunction()

# Resolves a pinned dependency's URL, preferring a verified offline archive.
function(clippi_pinned_url out name url hash archive)
  if(archive)
    if(NOT EXISTS "${archive}")
      message(FATAL_ERROR "${name} archive does not exist: ${archive}")
    endif()
    # FetchContent does not recheck an archive once its sources are populated.
    file(SHA256 "${archive}" actual)
    if(NOT actual STREQUAL hash)
      message(FATAL_ERROR "${name} archive SHA256 mismatch: ${archive}")
    endif()
    set(url "${archive}")
  endif()
  set(${out} "${url}" PARENT_SCOPE)
endfunction()

add_library(clippi_core STATIC
  src/base/arena.cpp
  src/base/config_file.cpp
  src/base/file_io.cpp
  src/base/process_file_lock.cpp
  src/base/sysinfo.cpp
  src/json/json.cpp
  src/json/schema.cpp
  src/tools/fs.cpp
  src/tools/glob.cpp
  src/crypto/random.cpp
  src/crypto/sha256.cpp
  src/session/id.cpp
  src/session/entry.cpp
  src/session/metadata.cpp
  src/session/reducer.cpp
  src/session/memory_repository.cpp
  src/session/jsonl_repository.cpp
  src/llm/retry.cpp
  src/llm/sse.cpp
  src/llm/catalog.cpp
  src/llm/wire/wire.cpp
  src/llm/wire/responses.cpp
  src/llm/wire/completions.cpp
  src/llm/wire/anthropic.cpp
  src/llm/wire/gemini.cpp
  src/agent/harness.cpp
  src/agent/driver.cpp
  src/agent/hook_chain.cpp
  src/agent/primitives.cpp
  src/agent/permissions.cpp
  src/agent/event_json.cpp
  src/prompts/prompts.cpp)
clippi_target(clippi_core)
include(cmake/prompts.cmake)
clippi_embed_prompts(clippi_core)
set_target_properties(clippi_core PROPERTIES DEBUG_POSTFIX d)
target_include_directories(clippi_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(WIN32)
  target_sources(clippi_core PRIVATE src/base/thread_win.cpp)
  target_link_libraries(clippi_core PUBLIC psapi bcrypt)
else()
  find_package(Threads REQUIRED)
  target_sources(clippi_core PRIVATE src/base/thread_posix.cpp)
  target_link_libraries(clippi_core PUBLIC Threads::Threads m)
endif()

if(CLIPPI_BUILD_CLI)
  include(cmake/curl.cmake)
  add_library(clippi_cli OBJECT
    src/net/http_curl.cpp
    src/term/term.cpp
    src/term/keys.cpp
    src/term/cell.cpp
    src/term/screen.cpp
    src/term/sanitize.cpp
    src/ui/lineedit.cpp
    src/ui/ui.cpp
    src/ui/layout.cpp
    src/ui/canvas.cpp
    src/ui/event.cpp
    src/ui/widgets.cpp
    src/tui/markdown.cpp
    src/tui/modal.cpp
    src/tui/perf.cpp
    src/tui/selection.cpp
    src/tui/session.cpp
    src/tui/status.cpp
    src/tui/stream_reveal.cpp
    src/tui/theme.cpp
    src/tui/linemodel.cpp
    src/tui/toolview.cpp
    src/tui/tui.cpp
    src/llm/client.cpp
    src/auth/secrets.cpp
    src/auth/store.cpp
    src/auth/resolve.cpp
    src/auth/openai_codex_oauth.cpp
    src/tools/exec.cpp
    src/tools/tool_select.cpp
    src/tools/truncate.cpp
    src/tools/ask_user.cpp
    src/tools/persistent_shell.cpp
    src/tools/shell.cpp
    src/app/atif.cpp
    src/app/auth_flow.cpp
    src/app/cli.cpp
    src/app/update.cpp
    src/app/command.cpp
    src/app/commands.cpp
    src/app/config_paths.cpp
    src/app/dream.cpp
    src/app/event_pump.cpp
    src/app/extensions.cpp
    src/app/freehand_context.cpp
    src/app/frontmatter.cpp
    src/app/hook_config.cpp
    src/app/hook_extension.cpp
    src/app/hook_gate.cpp
    src/app/hook_runner.cpp
    src/app/memory.cpp
    src/app/memory_commands.cpp
    src/app/plain_select.cpp
    src/app/permission_reviewer.cpp
    src/app/project_trust.cpp
    src/app/prompt_context.cpp
    src/app/prompt_templates.cpp
    src/app/runtime.cpp
    src/app/session_switch.cpp
    src/app/settings.cpp
    src/app/skills.cpp
    src/app/tui_bridge.cpp
    src/app/wiki.cpp)
  clippi_target(clippi_cli)
  target_compile_definitions(clippi_cli PUBLIC CLIPPI_VERSION="${PROJECT_VERSION}")
  target_link_libraries(clippi_cli PUBLIC clippi_core CURL::libcurl)
  if(WIN32)
    target_sources(clippi_cli PRIVATE src/term/term_win.cpp)
    target_link_libraries(clippi_cli PUBLIC ws2_32 crypt32 advapi32 user32 shell32)
    if(MSVC)
      target_link_libraries(clippi_cli INTERFACE delayimp)
      target_link_options(clippi_cli INTERFACE
        /DELAYLOAD:SHELL32.dll
        /DELAYLOAD:USER32.dll
        /DELAYLOAD:CRYPT32.dll
        /DELAYLOAD:WS2_32.dll
        /DELAYLOAD:bcrypt.dll
        /DELAYLOAD:ADVAPI32.dll)
    endif()
  else()
    target_sources(clippi_cli PRIVATE src/term/term_posix.cpp)
  endif()
  add_executable(clippi src/app/main.cpp)
  clippi_target(clippi)
  target_link_libraries(clippi PRIVATE clippi_cli)
  if(WIN32)
    configure_file(src/app/clippi.rc.in generated/clippi.rc @ONLY)
    set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/generated/clippi.rc" PROPERTIES
      OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/app/clippi.ico")
    target_sources(clippi PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated/clippi.rc")
  endif()
  install(TARGETS clippi RUNTIME DESTINATION bin COMPONENT runtime)
  install(FILES "${curl_SOURCE_DIR}/COPYING"
    DESTINATION share/clippi/licenses/curl COMPONENT runtime)
  if(CLIPPI_STATIC_LINUX)
    set(CLIPPI_LINUX_TLS_DESC "statically linked OpenSSL and the host certificate store")
  else()
    set(CLIPPI_LINUX_TLS_DESC "system OpenSSL and the host certificate store")
  endif()
  configure_file("cmake/DISTRIBUTION-${CMAKE_SYSTEM_NAME}.txt.in" generated/DISTRIBUTION.txt @ONLY)
  install(FILES "${CMAKE_CURRENT_BINARY_DIR}/generated/DISTRIBUTION.txt"
    DESTINATION share/clippi COMPONENT runtime)
endif()

if(CLIPPI_BUILD_TESTS)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS tests/suites.txt)
  file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/tests/suites.txt" suites REGEX "^[^#]")
  set(test_sources tests/test_main.cpp tests/benchmark_agent.cpp)
  set(registration "")
  foreach(row IN LISTS suites)
    string(REPLACE "|" ";" fields "${row}")
    list(LENGTH fields count)
    if(NOT count EQUAL 6)
      message(FATAL_ERROR "Invalid test suite row: ${row}")
    endif()
    list(GET fields 0 group)
    if(NOT group MATCHES "^(core|cli)$")
      message(FATAL_ERROR "Invalid test suite group: ${group}")
    endif()
    if(group STREQUAL "cli" AND NOT CLIPPI_BUILD_CLI)
      continue()
    endif()
    list(GET fields 1 name)
    list(GET fields 2 function)
    list(GET fields 3 source)
    list(GET fields 4 tag)
    list(GET fields 5 description)
    string(REPLACE "\\" "\\\\" description "${description}")
    string(REPLACE "\"" "\\\"" description "${description}")
    string(APPEND registration
      "CLIPPI_TEST_SUITE(\"${name}\", ${function}, ${tag}, \"${description}\")\n")
    list(APPEND test_sources "tests/${source}.cpp")
  endforeach()
  list(REMOVE_DUPLICATES test_sources)
  file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/test_suites.inc"
    CONTENT "${registration}")
  add_executable(clippi_tests ${test_sources})
  clippi_target(clippi_tests)
  target_include_directories(clippi_tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
  if(CLIPPI_BUILD_CLI)
    target_link_libraries(clippi_tests PRIVATE clippi_cli)
  else()
    target_link_libraries(clippi_tests PRIVATE clippi_core)
  endif()
  configure_file(tests/test_platform.cmake generated/test_platform.cmake @ONLY)
endif()

if(CLIPPI_BUILD_EXAMPLES)
  add_executable(clippi_core_example examples/core/main.cpp)
  clippi_target(clippi_core_example)
  target_link_libraries(clippi_core_example PRIVATE clippi_core)
  set_target_properties(clippi_core_example PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/examples/core/$<0:>")
endif()

install(TARGETS clippi_core ARCHIVE DESTINATION lib COMPONENT sdk)
install(DIRECTORY src/base src/json src/crypto src/session src/agent
  DESTINATION include/clippi COMPONENT sdk FILES_MATCHING PATTERN "*.h")
install(FILES src/llm/types.h src/llm/retry.h src/llm/sse.h src/llm/catalog.h
  DESTINATION include/clippi/llm COMPONENT sdk)
install(FILES src/llm/wire/wire.h
  DESTINATION include/clippi/llm/wire COMPONENT sdk)
install(FILES src/tools/fs.h src/tools/glob.h DESTINATION include/clippi/tools COMPONENT sdk)
if(WIN32)
  set(linking "Link lib/$<TARGET_FILE_NAME:clippi_core>, psapi.lib and bcrypt.lib.\nCompile with /std:c++latest for MSVC's C++23 support.\nUse /MT for Release, RelWithDebInfo and MinSizeRel; /MDd for Debug.")
else()
  set(linking "Link lib/$<TARGET_FILE_NAME:clippi_core> with -pthread -lm.\nCompile C++23 sources with c++ -std=c++23, then link objects and the archive with cc.")
endif()
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/LINKING-$<CONFIG>.txt" CONTENT
  "Clippi core SDK ($<CONFIG>, ${CMAKE_SYSTEM_NAME})\nUse include/clippi as your include directory and a matching C++23 toolchain.\n${linking}\nNo C++ standard library or networking libraries are required by the SDK.\nAll text ownership follows the arena API.\n")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/LINKING-$<CONFIG>.txt" DESTINATION . COMPONENT sdk)

set(notice_components sdk)
if(CLIPPI_BUILD_CLI)
  list(APPEND notice_components runtime)
endif()
foreach(component IN LISTS notice_components)
  install(FILES LICENSE DESTINATION share/clippi/licenses/clippi COMPONENT ${component})
  install(FILES THIRD_PARTY_NOTICES.md DESTINATION share/clippi COMPONENT ${component})
endforeach()
