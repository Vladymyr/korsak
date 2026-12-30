# Korsak test suite (plain C11, CTest labels: "unit" and "integration")

if(WIN32)
    add_subdirectory(windows)
    return()
endif()

function(korsak_configure_test_target target lib_target)
    set_target_properties(${target} PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED YES
        C_EXTENSIONS NO)
    target_compile_definitions(${target} PRIVATE _POSIX_C_SOURCE=200809L)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    target_link_libraries(${target} PRIVATE
        ${lib_target}
        korsak_sanitizer_flags
        Threads::Threads)
endfunction()

function(korsak_add_unit_test name src lib_target)
    add_executable(${name} ${src})
    korsak_configure_test_target(${name} ${lib_target})
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES
        LABELS "unit"
        TIMEOUT 30
        ENVIRONMENT "DBUS_SYSTEM_BUS_ADDRESS=unix:path=/nonexistent")
endfunction()

function(korsak_add_integration_test name src)
    add_executable(${name} ${src})
    korsak_configure_test_target(${name} korsak_static)
    target_link_libraries(${name} PRIVATE PkgConfig::KORSAK_SYSTEMD)
    add_test(NAME ${name}
        COMMAND "${PROJECT_SOURCE_DIR}/scripts/run_with_mock_logind.sh" $<TARGET_FILE:${name}>)
    set_tests_properties(${name} PROPERTIES
        LABELS "integration"
        ENVIRONMENT "KORSAK_MOCK_COMMAND_TIMEOUT=25s"
        TIMEOUT 55)
endfunction()

# Unit tests (no system bus)
if(TARGET korsak_shared)
    # Link the installed target names to check that they exist here too.
    korsak_add_unit_test(test_unit_shared test_unit_lifecycle.c korsak::korsak_shared)
endif()
if(TARGET korsak_static)
    korsak_add_unit_test(test_unit_lifecycle test_unit_lifecycle.c korsak::korsak_static)
    # A host exporting its own symbols must keep its static Korsak copy private.
    target_link_options(test_unit_lifecycle PRIVATE -rdynamic)
    add_test(NAME test_static_visibility COMMAND "${CMAKE_NM}" -D --defined-only
        $<TARGET_FILE:test_unit_lifecycle>)
    set_tests_properties(test_static_visibility PROPERTIES
        LABELS unit FAIL_REGULAR_EXPRESSION " korsak_")
    target_compile_definitions(test_unit_lifecycle PRIVATE KORSAK_WRAP_WAIT)
    target_link_options(test_unit_lifecycle PRIVATE LINKER:--wrap=pthread_cond_wait)
    korsak_add_unit_test(test_unit_power test_unit_power.c korsak_static)
    korsak_add_unit_test(test_unit_memory    test_unit_memory.c    korsak_static)
    target_link_options(test_unit_memory PRIVATE LINKER:--wrap=madvise LINKER:--wrap=mmap)
    korsak_add_unit_test(test_unit_zeroize   test_unit_zeroize.c   korsak_static)

    # Keep the observer opaque to the library optimizer even under -O3 -flto.
    target_compile_options(test_unit_zeroize PRIVATE -fno-lto)
    target_link_options(test_unit_zeroize PRIVATE LINKER:--wrap=munmap)

    # Integration tests (private dbus-daemon + python-dbusmock logind)
    korsak_add_integration_test(test_integration_lifecycle      test_integration_lifecycle.c)
    target_link_options(test_integration_lifecycle PRIVATE
        LINKER:--wrap=close LINKER:--wrap=eventfd LINKER:--wrap=clock_gettime)
    korsak_add_integration_test(test_integration_owner_restart  test_integration_owner_restart.c)
    add_test(NAME test_integration_owner_awake COMMAND "${PROJECT_SOURCE_DIR}/scripts/run_with_mock_logind.sh" $<TARGET_FILE:test_integration_owner_restart>)
    set_tests_properties(test_integration_owner_awake PROPERTIES LABELS integration TIMEOUT 55
        ENVIRONMENT "KORSAK_RESTART_AWAKE=1;KORSAK_MOCK_COMMAND_TIMEOUT=25s")
    korsak_add_integration_test(test_integration_mock_killed    test_integration_mock_killed.c)
    korsak_add_integration_test(test_integration_bus_disconnect test_integration_bus_disconnect.c)
    target_link_options(test_integration_bus_disconnect PRIVATE LINKER:--wrap=sd_bus_call_method
        LINKER:--wrap=sd_bus_add_match_async LINKER:--wrap=sd_bus_get_property_trivial)
    korsak_add_integration_test(test_integration_clock          test_integration_clock.c)
    target_link_options(test_integration_clock PRIVATE LINKER:--wrap=clock_gettime
        LINKER:--wrap=sd_bus_get_property_trivial)
    korsak_add_integration_test(test_integration_notify         test_integration_notify.c)
    target_link_options(test_integration_notify PRIVATE LINKER:--wrap=close LINKER:--wrap=clock_gettime
        LINKER:--wrap=sd_bus_message_has_signature LINKER:--wrap=sd_bus_process
        LINKER:--wrap=pthread_cond_wait LINKER:--wrap=pthread_mutex_lock
        LINKER:--wrap=sd_bus_get_property_trivial)
endif()
if(TARGET korsak_shared)
    find_program(KORSAK_READELF NAMES readelf llvm-readelf)
    if(NOT KORSAK_READELF)
        message(FATAL_ERROR "Shared library tests require readelf")
    endif()
    add_test(NAME test_shared_binding COMMAND "${KORSAK_READELF}" -d $<TARGET_FILE:korsak_shared>)
    set_tests_properties(test_shared_binding PROPERTIES
        LABELS "unit"
        PASS_REGULAR_EXPRESSION "FLAGS_1[^\n]*NOW[^\n]*NODELETE|FLAGS_1[^\n]*NODELETE[^\n]*NOW")
    # nm sorts by name, so an internal korsak_ symbol breaks the sequence.
    set(korsak_api alloc capabilities free init last_sanitize notify shutdown strerror)
    string(REPLACE ";" "\n[^\n]* T korsak_" korsak_api "${korsak_api}")
    add_test(NAME test_shared_exports COMMAND "${CMAKE_NM}" -D --defined-only
        $<TARGET_FILE:korsak_shared>)
    set_tests_properties(test_shared_exports PROPERTIES
        LABELS unit PASS_REGULAR_EXPRESSION " T korsak_${korsak_api}\n"
        FAIL_REGULAR_EXPRESSION " korsak_[^\n]*\n[^\n]* korsak_alloc\n|korsak_strerror\n[^\n]* korsak_")
endif()
