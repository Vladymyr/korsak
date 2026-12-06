set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

if(NOT DEFINED CMAKE_C_COMPILER)
    set(CMAKE_C_COMPILER x86_64-w64-mingw32-gcc)
endif()
if(NOT DEFINED CMAKE_RC_COMPILER)
    set(CMAKE_RC_COMPILER x86_64-w64-mingw32-windres)
endif()

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# Let `ctest` run the Windows test executables on a Linux build host via Wine.
# korsak.dll is placed on WINEPATH by tests/windows/CMakeLists.txt.
if(NOT DEFINED CMAKE_CROSSCOMPILING_EMULATOR)
    find_program(KORSAK_WINE NAMES wine wine64)
    if(KORSAK_WINE)
        set(CMAKE_CROSSCOMPILING_EMULATOR "${KORSAK_WINE}")
    endif()
endif()
