cmake_minimum_required(VERSION 3.13)

set(HL_VERSION_MAJOR 1)
set(HL_VERSION_MINOR 16)
set(HL_VERSION_PATCH 0)
set(HL_VERSION ${HL_VERSION_MAJOR}.${HL_VERSION_MINOR}.${HL_VERSION_PATCH})

cmake_policy(SET CMP0042 NEW)

if(WIN32)
    set(CMAKE_SYSTEM_VERSION 10.0)
endif()
project(hashlink)

include(GNUInstallDirs)
include(FindPkgConfig)
include(CTest)

set(WITH_VM_DEFAULT ON)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm|aarch64" AND (NOT CMAKE_OSX_ARCHITECTURES MATCHES "x86_64"))
    set(WITH_VM_DEFAULT OFF)
endif()

option(WITH_VM "Whether to build the Hashlink virtual machine" ${WITH_VM_DEFAULT})
option(BUILD_SHARED_LIBS "Build using shared libraries" ON)
if(BUILD_SHARED_LIBS)
    # ensure third-party static libs are built with PIC
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()
if(ANDROID)
    set(_DOWNLOAD_DEPENDENCIES ON)
else()
    set(_DOWNLOAD_DEPENDENCIES OFF)
endif()
option(DOWNLOAD_DEPENDENCIES "Download & build third-party dependencies" ${_DOWNLOAD_DEPENDENCIES})

if(MSVC)
    if (CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
        set (CMAKE_INSTALL_PREFIX "C:/HaxeToolkit/hashlink" CACHE PATH "default install path" FORCE)
    endif()
endif()
option(FLAT_INSTALL_TREE "Flat install tree" ${MSVC})
if(FLAT_INSTALL_TREE)
    set(CMAKE_INSTALL_BINDIR .)
    set(CMAKE_INSTALL_LIBDIR .)
endif()
# force Unicode over Multi-byte
if(MSVC)
    add_definitions(-DUNICODE -D_UNICODE)
    add_compile_options(/permissive-)
endif()

if (MINGW)
    add_compile_options(-municode)
    add_link_options(-municode)
endif()


list(APPEND CMAKE_MODULE_PATH
    ${CMAKE_CURRENT_SOURCE_DIR}/other/cmake
)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# put output in "bin"

set(OUTPUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/bin)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${OUTPUT_DIR})
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${OUTPUT_DIR})
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${OUTPUT_DIR})

# avoid the extra "Debug", "Release" directories
foreach( OUTPUTCONFIG ${CMAKE_CONFIGURATION_TYPES} )
    string( TOUPPER ${OUTPUTCONFIG} OUTPUTCONFIG )
    set( CMAKE_RUNTIME_OUTPUT_DIRECTORY_${OUTPUTCONFIG} ${OUTPUT_DIR} )
    set( CMAKE_LIBRARY_OUTPUT_DIRECTORY_${OUTPUTCONFIG} ${OUTPUT_DIR} )
    set( CMAKE_ARCHIVE_OUTPUT_DIRECTORY_${OUTPUTCONFIG} ${OUTPUT_DIR} )
endforeach()

file(GLOB pcre_srcs
    include/pcre/pcre2_auto_possess.c
    include/pcre/pcre2_chartables.c
    include/pcre/pcre2_compile.c
    include/pcre/pcre2_config.c
    include/pcre/pcre2_context.c
    include/pcre/pcre2_convert.c
    include/pcre/pcre2_dfa_match.c
    include/pcre/pcre2_error.c
    include/pcre/pcre2_extuni.c
    include/pcre/pcre2_find_bracket.c
    include/pcre/pcre2_jit_compile.c
    include/pcre/pcre2_maketables.c
    include/pcre/pcre2_match_data.c
    include/pcre/pcre2_match.c
    include/pcre/pcre2_newline.c
    include/pcre/pcre2_ord2utf.c
    include/pcre/pcre2_pattern_info.c
    include/pcre/pcre2_script_run.c
    include/pcre/pcre2_serialize.c
    include/pcre/pcre2_string_utils.c
    include/pcre/pcre2_study.c
    include/pcre/pcre2_substitute.c
    include/pcre/pcre2_substring.c
    include/pcre/pcre2_tables.c
    include/pcre/pcre2_ucd.c
    include/pcre/pcre2_valid_utf.c
    include/pcre/pcre2_xclass.c
)

file(GLOB std_srcs
    src/std/array.c
    src/std/buffer.c
    src/std/bytes.c
    src/std/cast.c
    src/std/date.c
    src/std/debug.c
    src/std/error.c
    src/std/file.c
    src/std/fun.c
    src/std/maps.c
    src/std/math.c
    src/std/obj.c
    src/std/random.c
    src/std/regexp.c
    src/std/socket.c
    src/std/string.c
    src/std/sys.c
    src/std/track.c
    src/std/types.c
    src/std/ucs2.c
    src/std/thread.c
    src/std/process.c
)

if(CMAKE_SYSTEM_NAME MATCHES "Darwin")
    list(APPEND std_srcs
        include/mdbg/mdbg.c
        include/mdbg/mach_excServer.c
        include/mdbg/mach_excUser.c
    )
endif()

if(ANDROID)
    list(APPEND std_srcs
        src/std/sys_android.c
    )
endif()

if(IOS_PLATFORM)
    list(APPEND std_srcs
        src/std/sys_ios.m
    )
endif()

add_library(libhl
    ${pcre_srcs}
    src/gc.c
    ${std_srcs}
)

target_include_directories(libhl
    PUBLIC src
    PRIVATE include include/pcre
)

# C11 / C++11 are required for features such as unicode strings
target_compile_features(libhl PUBLIC cxx_std_11 c_std_11)

set(public_headers
    src/hl.h
    src/hlc.h
)

set_target_properties(libhl
    PROPERTIES
    PUBLIC_HEADER "${public_headers}"
)

if(MSVC)
    set_target_properties(libhl
        PROPERTIES
        OUTPUT_NAME libhl
    )
else()
    set_target_properties(libhl
        PROPERTIES
        OUTPUT_NAME hl
    )
endif()

set_target_properties(libhl
    PROPERTIES
    VERSION ${HL_VERSION}
    SOVERSION ${HL_VERSION_MAJOR}
    COMPILE_DEFINITIONS "_USRDLL;LIBHL_EXPORTS;HAVE_CONFIG_H;PCRE2_CODE_UNIT_WIDTH=16"
)

if (WITH_VM)
    find_package(Python COMPONENTS Interpreter Development REQUIRED)

    set(HLMOD_EMBEDDED_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/hlmod_embedded.h)
    add_custom_command(
        OUTPUT ${HLMOD_EMBEDDED_HEADER}
        COMMAND Python::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/python/embed.py
            ${HLMOD_EMBEDDED_HEADER}
            --module hlmod_mod_sorter_source ${CMAKE_CURRENT_SOURCE_DIR}/python/mod_sorter.py
            --module hlmod_stub_renderer_source ${CMAKE_CURRENT_SOURCE_DIR}/python/stub_renderer.py
            --hash-file ${CMAKE_CURRENT_SOURCE_DIR}/src/hlmod_codegen.c
        DEPENDS python/embed.py python/mod_sorter.py python/stub_renderer.py src/hlmod_codegen.c
        VERBATIM
    )

    if(MSVC)
        # windows.h's structs (GUID, CONTEXT, ...) rely on MS-specific
        # anonymous struct/union extensions that CMAKE_C_STANDARD 11's
        # resulting /std:c11 disables in strict ISO C mode (unlike C++, where
        # anonymous unions are standard - directx.cpp/dx12.cpp are unaffected).
        # Ninja/Makefiles only honor C_STANDARD at the target level, not per
        # source file (that's an IDE-generator-only feature), so this file
        # gets its own object library with a relaxed standard instead of a
        # source-file property override. Confirmed via a standalone cl.exe
        # repro: removing -std:c11 alone (keeping /permissive-) compiles
        # cleanly.
        add_library(native_hook_obj OBJECT src/native_hook.c)
        set_target_properties(native_hook_obj PROPERTIES C_STANDARD 90 C_STANDARD_REQUIRED OFF)
        set(NATIVE_HOOK_SOURCE $<TARGET_OBJECTS:native_hook_obj>)
    else()
        set(NATIVE_HOOK_SOURCE src/native_hook.c)
    endif()

    add_executable(hl
        src/code.c
        src/jit.c
        src/main.c
        src/module.c
        src/debugger.c
        src/profile.c
        src/hlmod.c
        src/hlmod_ptr.c
        src/hlmod_cast.c
        src/hlmod_fields.c
        src/hlmod_jit_hook.c
        src/hlmod_api.c
        src/hlmod_codegen.c
        src/hlmod_crash.c
        src/hlmod_uncaught.c
        src/cJSON.c
        src/sha256.c
        ${HLMOD_EMBEDDED_HEADER}
        src/hlmod_python.c
        ${NATIVE_HOOK_SOURCE}
        src/platform.c
        src/bytecode_loader.c
        src/game_profiles.c
        src/hook_registry.c
        src/mod_loader.c
        src/console_proxy.c
        src/py_module.c
        src/hlmod_repl.c
    )

    if(MSVC)
        target_link_libraries(native_hook_obj PRIVATE libhl Python::Python)
        target_include_directories(native_hook_obj PRIVATE ${Python_INCLUDE_DIRS} ${CMAKE_CURRENT_BINARY_DIR}/generated)
    endif()

    if(MINGW)
        # CMake's Windows-GNU platform rules unconditionally pass
        # `-Wl,--out-implib,lib<target>.dll.a` for every linked binary, not
        # just DLLs. `libhl`'s OUTPUT_NAME is "hl" (matching Linux's
        # `libhl.so` convention - see set_target_properties(libhl ...)
        # above), so its import library is `libhl.dll.a`; the `hl`
        # executable target's own auto-generated import library would use
        # the SAME name purely from sharing the target name "hl", and the
        # link command reads the real `libhl.dll.a` as an input while
        # simultaneously being told to overwrite it as output - a self
        # collision that fails with an unexplained "final link failed".
        # Give the executable's unwanted import library a distinct name;
        # nothing links against hl.exe as a library. MSVC needs no
        # equivalent fix: OUTPUT_NAME "libhl" there already differs from
        # the executable target name "hl".
        set_target_properties(hl PROPERTIES ARCHIVE_OUTPUT_NAME "hl_exe")
    endif()


    if(APPLE)
        set_target_properties(hl PROPERTIES
            INSTALL_RPATH "@executable_path;@executable_path/../${CMAKE_INSTALL_LIBDIR}"
        )
    elseif (UNIX)
        set_target_properties(hl PROPERTIES
            INSTALL_RPATH "$ORIGIN;$ORIGIN/../${CMAKE_INSTALL_LIBDIR}"
        )
    endif()
          
    target_link_libraries(hl libhl Python::Python)  
    target_include_directories(hl PRIVATE ${Python_INCLUDE_DIRS} ${CMAKE_CURRENT_BINARY_DIR}/generated)
    
    if (WIN32)
        target_link_libraries(hl user32 shell32 dbghelp)
    endif()
endif()

if(WIN32)
    target_link_libraries(libhl ws2_32 user32)
else()
    target_link_libraries(libhl m dl)

    if(ANDROID)
        target_link_libraries(libhl log)
    else()
        target_link_libraries(libhl pthread)
    endif()
endif()


#####################
# Packaging

set(CPACK_OUTPUT_FILE_PREFIX ${OUTPUT_DIR})

set(CPACK_PACKAGE_VENDOR "N3rdL0rd/Haxe Foundation")
set(CPACK_PACKAGE_VERSION_MAJOR ${HL_VERSION_MAJOR})
set(CPACK_PACKAGE_VERSION_MINOR ${HL_VERSION_MINOR})
set(CPACK_PACKAGE_VERSION_PATCH ${HL_VERSION_PATCH})

if(WIN32)
    set(CPACK_GENERATOR "ZIP")
else()
    set(CPACK_GENERATOR "TGZ")
endif()

set(CPACK_RESOURCE_FILE_README "${CMAKE_CURRENT_SOURCE_DIR}/README.md")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")

set(HDLL_DESTINATION
    ${CMAKE_INSTALL_LIBDIR}
)

set(INSTALL_TARGETS libhl)
if (WITH_VM)
    list(APPEND INSTALL_TARGETS hl)
endif()

install(
    TARGETS
        ${INSTALL_TARGETS}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)
install(
    FILES src/hlc_main.c
    TYPE INCLUDE
)

# uninstall target
# https://gitlab.kitware.com/cmake/community/wikis/FAQ#can-i-do-make-uninstall-with-cmake
if(NOT TARGET uninstall)
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/other/cmake/cmake_uninstall.cmake.in"
        "${CMAKE_CURRENT_BINARY_DIR}/cmake_uninstall.cmake"
        IMMEDIATE @ONLY)

    add_custom_target(uninstall
        COMMAND ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_BINARY_DIR}/cmake_uninstall.cmake)
endif()


if(
    NOT DEFINED ENV{APPVEYOR_REPO_TAG_NAME}
    AND
    DEFINED ENV{APPVEYOR_REPO_COMMIT}
)
    string(SUBSTRING $ENV{APPVEYOR_REPO_COMMIT} 0 7 short_commit)
endif()

if(NOT DEFINED ENV{TRAVIS_TAG} AND DEFINED ENV{TRAVIS_COMMIT})
    string(SUBSTRING $ENV{TRAVIS_COMMIT} 0 7 short_commit)
endif()

if(DEFINED short_commit)
    set(CPACK_PACKAGE_VERSION "${HL_VERSION}+${short_commit}+hlmod")
endif()


include(CPack)

add_subdirectory(libs)
