# CMake toolchain for Nintendo Switch (devkitA64 + libnx + switch portlibs).
#
# Use from a Windows host without the MSYS2-only dkp CMake wrapper:
#   cmake -B build-switch -G Ninja ^
#         -DCMAKE_TOOLCHAIN_FILE=cmake/switch-toolchain.cmake ^
#         -DCMAKE_BUILD_TYPE=Release
#
# DEVKITPRO may be set in the environment (C:/devkitPro or /opt/devkitpro);
# it defaults to the usual Windows install path.

cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED ENV{DEVKITPRO})
    set(DEVKITPRO "C:/devkitPro")
else()
    file(TO_CMAKE_PATH "$ENV{DEVKITPRO}" DEVKITPRO)
endif()
set(ENV{DEVKITPRO} "${DEVKITPRO}")
set(PORTLIBS "${DEVKITPRO}/portlibs/switch")
set(LIBNX "${DEVKITPRO}/libnx")

set(CMAKE_SYSTEM_NAME Generic)
set(ES_SWITCH ON CACHE BOOL "Nintendo Switch target" FORCE)
set(CMAKE_SYSTEM_VERSION 1)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(CMAKE_C_COMPILER   "${DEVKITPRO}/devkitA64/bin/aarch64-none-elf-gcc.exe")
set(CMAKE_CXX_COMPILER "${DEVKITPRO}/devkitA64/bin/aarch64-none-elf-g++.exe")
set(CMAKE_AR           "${DEVKITPRO}/devkitA64/bin/aarch64-none-elf-gcc-ar.exe")
set(CMAKE_RANLIB       "${DEVKITPRO}/devkitA64/bin/aarch64-none-elf-gcc-ranlib.exe")
set(CMAKE_STRIP        "${DEVKITPRO}/devkitA64/bin/aarch64-none-elf-strip.exe")
set(CMAKE_OBJCOPY      "${DEVKITPRO}/devkitA64/bin/aarch64-none-elf-objcopy.exe")
set(CMAKE_NM           "${DEVKITPRO}/devkitA64/bin/aarch64-none-elf-nm.exe")

# The console is aarch64, so the build machine is not the target.
set(CMAKE_CROSSCOMPILING TRUE)
set(CMAKE_FIND_ROOT_PATH "${DEVKITPRO}/devkitA64/aarch64-none-elf" "${LIBNX}" "${PORTLIBS}" "${DEVKITPRO}/tools")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
list(APPEND CMAKE_PREFIX_PATH "${PORTLIBS}" "${LIBNX}")
set(SDL2_DIR "${PORTLIBS}/lib/cmake/SDL2" CACHE PATH "" FORCE)

set(CMAKE_C_FLAGS_INIT "-march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE -D__SWITCH__")
set(CMAKE_C_FLAGS_RELEASE_INIT "-O2 -DNDEBUG")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-specs=${LIBNX}/switch.specs -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE -L${LIBNX}/lib -L${PORTLIBS}/lib")
set(CMAKE_EXE_LINKER_FLAGS_RELEASE_INIT "-s")

set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")

# CMake's FindThreads cannot run test programs for this target; the port uses
# the pthread implementation in devkitA64 newlib directly.
set(THREADS_PREFER_PTHREAD_FLAG ON)
set(CMAKE_HAVE_LIBC_PTHREAD 1)
set(CMAKE_HAVE_PTHREAD_H 1)
set(CMAKE_THREAD_LIBS_INIT "-lpthread")
set(CMAKE_USE_WIN32_THREADS_INIT 0)
set(CMAKE_USE_PTHREADS_INIT 1)

# pkg-config: the switch shim is a bash script; call the host pkg-config with
# the portlibs .pc directory instead (FFmpeg/SDL2 live there).
find_program(ES_HOST_PKG_CONFIG NAMES pkg-config HINTS
             "C:/msys64/usr/bin" "C:/devkitPro/msys2/usr/bin" "${DEVKITPRO}/msys2/usr/bin")
if(ES_HOST_PKG_CONFIG)
    set(PKG_CONFIG_EXECUTABLE "${ES_HOST_PKG_CONFIG}" CACHE FILEPATH "" FORCE)
endif()
set(ENV{PKG_CONFIG_LIBDIR} "${PORTLIBS}/lib/pkgconfig")
set(ENV{PKG_CONFIG_PATH} "")
set(ENV{PKG_CONFIG_SYSROOT_DIR} "")
