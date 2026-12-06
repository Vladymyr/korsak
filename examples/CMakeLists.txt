# Examples link the static library like an application would. CTest runs each
# one and checks its output, so the code shown to users keeps working.
add_executable(korsak_example_session_lock session_lock.c)
korsak_configure_c_target(korsak_example_session_lock)
set_target_properties(korsak_example_session_lock PROPERTIES OUTPUT_NAME session_lock)
target_link_libraries(korsak_example_session_lock PRIVATE korsak::korsak korsak_sanitizer_flags)
if(NOT WIN32)
    target_compile_definitions(korsak_example_session_lock PRIVATE _POSIX_C_SOURCE=200809L)
    target_link_libraries(korsak_example_session_lock PRIVATE Threads::Threads)
endif()

if(KORSAK_BUILD_TESTS)
    add_test(NAME example_session_lock COMMAND korsak_example_session_lock)
    set_tests_properties(example_session_lock PROPERTIES
        LABELS unit
        TIMEOUT 30
        PASS_REGULAR_EXPRESSION "Session locked with wipe confirmed")
    if(NOT WIN32)
        # Like the unit tests, run without a system bus.
        set_tests_properties(example_session_lock PROPERTIES
            ENVIRONMENT "DBUS_SYSTEM_BUS_ADDRESS=unix:path=/nonexistent")
    endif()
endif()
