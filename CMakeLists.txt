cmake_minimum_required(VERSION 3.16)
project(korsak VERSION 1.1.3 LANGUAGES C)

include(CheckSymbolExists)
include(CMakePushCheckState)
include(GNUInstallDirs)
if(NOT WIN32 AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "Korsak supports Linux and Windows")
endif()
set(korsak_top OFF)
if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    set(korsak_top ON)
endif()
option(KORSAK_INSTALL "Install Korsak" ${korsak_top})
option(KORSAK_BUILD_TESTS "Build Korsak tests" ${korsak_top})
option(KORSAK_BUILD_EXAMPLES "Build Korsak examples" ${korsak_top})
set(KORSAK_SANITIZER "" CACHE STRING "Sanitizer: empty, address, or thread")
set_property(CACHE KORSAK_SANITIZER PROPERTY STRINGS "" address thread)

add_library(korsak_sanitizer_flags INTERFACE)
if(WIN32 AND NOT KORSAK_SANITIZER STREQUAL "")
    message(FATAL_ERROR "Korsak's sanitizer build options require Linux")
endif()
if(KORSAK_SANITIZER STREQUAL "address")
    set(korsak_sanitizers address,undefined)
elseif(KORSAK_SANITIZER STREQUAL "thread")
    set(korsak_sanitizers thread)
elseif(NOT KORSAK_SANITIZER STREQUAL "")
    message(FATAL_ERROR "Unsupported KORSAK_SANITIZER: ${KORSAK_SANITIZER}")
endif()
if(korsak_sanitizers)
    target_compile_options(korsak_sanitizer_flags INTERFACE
        -fsanitize=${korsak_sanitizers} -fno-omit-frame-pointer)
    target_link_options(korsak_sanitizer_flags INTERFACE -fsanitize=${korsak_sanitizers})
    if(CMAKE_C_COMPILER_ID MATCHES "Clang")
        # Clang otherwise leaves sanitizer symbols undefined in shared libraries.
        execute_process(COMMAND "${CMAKE_C_COMPILER}" -print-runtime-dir
            OUTPUT_VARIABLE korsak_clang_runtime_dir OUTPUT_STRIP_TRAILING_WHITESPACE
            RESULT_VARIABLE runtime_status)
        if(NOT runtime_status EQUAL 0 OR NOT IS_DIRECTORY "${korsak_clang_runtime_dir}")
            message(FATAL_ERROR "Cannot locate the Clang sanitizer runtime")
        endif()
        list(APPEND CMAKE_BUILD_RPATH "${korsak_clang_runtime_dir}")
        target_link_options(korsak_sanitizer_flags INTERFACE -shared-libsan
            "LINKER:-rpath,${korsak_clang_runtime_dir}")
    endif()
endif()

function(korsak_configure_c_target target)
    set_target_properties(${target} PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED YES
        C_EXTENSIONS NO)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    endif()
    if(WIN32)
        target_compile_definitions(${target} PRIVATE _WIN32_WINNT=0x0A00 WIN32_LEAN_AND_MEAN)
    endif()
    if(MINGW AND CMAKE_C_COMPILER_ID STREQUAL "GNU")
        # GCC's Windows TLS uses libgcc and, with the posix compiler, winpthreads.
        target_link_options(${target} PRIVATE -static)
    endif()
endfunction()

if(WIN32)
    set(korsak_sources src/core.c src/memory_windows.c src/power_windows.c)
    add_library(korsak_shared SHARED ${korsak_sources})
    add_library(korsak_static STATIC ${korsak_sources})
    korsak_configure_c_target(korsak_shared)
    korsak_configure_c_target(korsak_static)
    target_compile_definitions(korsak_shared PUBLIC KORSAK_SHARED PRIVATE KORSAK_BUILDING)
    set(korsak_dependencies powrprof)
    if(MSVC)
        # -lkorsak selects the static korsak.lib, not korsak_import.lib.
        set(korsak_pc_libs_extra " -lpowrprof")
    else()
        set(korsak_pc_libs_private "-lpowrprof")
    endif()
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(SYSTEMD REQUIRED IMPORTED_TARGET libsystemd>=246)
    find_package(Threads REQUIRED)
    set(korsak_dependencies Threads::Threads PkgConfig::SYSTEMD)
    set(korsak_pc_requires_private "libsystemd >= 246")
    set(korsak_pc_libs_private "-pthread")

    cmake_push_check_state(RESET)
    set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
    check_symbol_exists(explicit_bzero "string.h" KORSAK_HAVE_EXPLICIT_BZERO)
    cmake_pop_check_state()

    set(korsak_sources src/core.c src/memory_posix.c src/power_logind.c)
    add_library(korsak_shared SHARED ${korsak_sources})
    add_library(korsak_static STATIC ${korsak_sources})
    target_compile_definitions(korsak_static PRIVATE KORSAK_BUILDING_STATIC)
    foreach(target korsak_shared korsak_static)
        korsak_configure_c_target(${target})
        set_target_properties(${target} PROPERTIES
            C_VISIBILITY_PRESET hidden POSITION_INDEPENDENT_CODE ON)
        target_compile_definitions(${target} PRIVATE _GNU_SOURCE)
        if(KORSAK_HAVE_EXPLICIT_BZERO)
            target_compile_definitions(${target} PRIVATE KORSAK_HAVE_EXPLICIT_BZERO)
        endif()
    endforeach()
    target_link_options(korsak_shared PRIVATE LINKER:-z,nodelete LINKER:-z,now LINKER:-z,relro LINKER:--no-undefined)
    # The soname changes only with the major version, which an ABI break bumps.
    set_target_properties(korsak_shared PROPERTIES
        VERSION ${PROJECT_VERSION} SOVERSION ${PROJECT_VERSION_MAJOR})
endif()

add_library(korsak::korsak ALIAS korsak_static)
foreach(target korsak_shared korsak_static)
    set_target_properties(${target} PROPERTIES OUTPUT_NAME korsak)
    target_include_directories(${target} PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
    target_link_libraries(${target} PRIVATE ${korsak_dependencies} korsak_sanitizer_flags)
endforeach()
if(WIN32)
    set_target_properties(korsak_shared PROPERTIES PREFIX "")
    if(MSVC)
        # Both the static and import libraries use .lib on MSVC.
        set_target_properties(korsak_shared PROPERTIES ARCHIVE_OUTPUT_NAME korsak_import)
        # Both targets are named korsak. In one output directory MSBuild's Lib
        # step copies the static library's compiler PDB over $(OutDir)korsak.pdb,
        # the DLL's linker PDB, even when COMPILE_PDB_NAME differs, and the next
        # incremental DLL link fails with LNK1209. Build the static library in
        # its own directory. Installed names do not change.
        set_target_properties(korsak_static PROPERTIES
            ARCHIVE_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/static")
    endif()
endif()

if(KORSAK_INSTALL AND korsak_sanitizers)
    install(CODE "message(FATAL_ERROR \"Cannot install a sanitizer build\")")
elseif(KORSAK_INSTALL)
install(TARGETS korsak_shared korsak_static
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(FILES include/korsak.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
# MIT requires the notice to accompany copies, including installed binaries.
install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DOCDIR})

if(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
    set(korsak_pc_prefix "${CMAKE_INSTALL_PREFIX}")
    set(korsak_pc_libdir "${CMAKE_INSTALL_LIBDIR}")
else()
    file(RELATIVE_PATH korsak_pc_to_prefix "${CMAKE_INSTALL_FULL_LIBDIR}/pkgconfig"
        "${CMAKE_INSTALL_PREFIX}")
    set(korsak_pc_prefix "\${pcfiledir}/${korsak_pc_to_prefix}")
    set(korsak_pc_libdir "\${prefix}/${CMAKE_INSTALL_LIBDIR}")
endif()
if(IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}")
    set(korsak_pc_includedir "${CMAKE_INSTALL_INCLUDEDIR}")
else()
    set(korsak_pc_includedir "\${prefix}/${CMAKE_INSTALL_INCLUDEDIR}")
endif()
configure_file(cmake/korsak.pc.in korsak.pc @ONLY)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/korsak.pc"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)

endif()

if(KORSAK_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    enable_testing()
    add_subdirectory(tests)
endif()
if(KORSAK_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()
