if(TARGET korsak_static)
    add_executable(test_unit_windows test_unit_windows.c)
    korsak_configure_c_target(test_unit_windows)
    target_link_libraries(test_unit_windows PRIVATE korsak_static)
    if(MINGW AND CMAKE_SIZEOF_VOID_P EQUAL 8)
        # Inspect the bytes immediately before Windows releases the mapping.
        target_compile_definitions(test_unit_windows PRIVATE KORSAK_WRAP_VIRTUAL_FREE)
        target_compile_options(test_unit_windows PRIVATE -fno-lto)
        target_link_options(test_unit_windows PRIVATE LINKER:--wrap=__imp_VirtualFree)
    endif()
endif()
if(TARGET korsak_shared)
    add_executable(test_unit_windows_shared test_unit_windows.c)
    korsak_configure_c_target(test_unit_windows_shared)
    target_link_libraries(test_unit_windows_shared PRIVATE korsak_shared)
    # The Windows loader searches the executable directory for korsak.dll.
    set_target_properties(test_unit_windows_shared PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
endif()
foreach(target test_unit_windows test_unit_windows_shared)
    if(NOT TARGET ${target})
        continue()
    endif()
    add_test(NAME ${target} COMMAND ${target})
    set_tests_properties(${target} PROPERTIES LABELS unit TIMEOUT 30)
endforeach()

if(TARGET korsak_static AND MINGW AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    add_executable(test_power_windows test_power_windows.c)
    korsak_configure_c_target(test_power_windows)
    target_link_libraries(test_power_windows PRIVATE korsak_static)
    target_compile_options(test_power_windows PRIVATE -fno-lto)
    target_link_options(test_power_windows PRIVATE
        LINKER:--wrap=PowerRegisterSuspendResumeNotification
        LINKER:--wrap=PowerUnregisterSuspendResumeNotification
        LINKER:--wrap=__imp_PowerRegisterSuspendResumeNotification
        LINKER:--wrap=__imp_PowerUnregisterSuspendResumeNotification
        LINKER:--wrap=__imp_VirtualLock LINKER:--wrap=__imp_GetModuleHandleExA
        LINKER:--wrap=__imp_GetTickCount64
        LINKER:--wrap=__imp_QueryUnbiasedInterruptTime)
    add_test(NAME test_power_windows COMMAND test_power_windows)
    set_tests_properties(test_power_windows PROPERTIES LABELS unit TIMEOUT 30)
endif()

add_executable(korsak_winprobe korsak_winprobe.c)
korsak_configure_c_target(korsak_winprobe)
target_link_libraries(korsak_winprobe PRIVATE korsak::korsak bcrypt)

if(CMAKE_CROSSCOMPILING_EMULATOR AND TARGET korsak_shared)
    get_property(korsak_windows_tests DIRECTORY PROPERTY TESTS)
    set_tests_properties(${korsak_windows_tests} PROPERTIES
        ENVIRONMENT "WINEDEBUG=-all;WINEPATH=$<TARGET_FILE_DIR:korsak_shared>")
endif()
