#pragma once
#include <windows.h>

static inline int dm_win_native_arm64(void) {
    // IsWow64Process2 describes the emulation environment, not the instruction set we built.
#if (defined(_M_ARM64) || defined(__aarch64__)) && !defined(_M_ARM64EC) && !defined(__arm64ec__)
    USHORT process, native;
    return IsWow64Process2(GetCurrentProcess(), &process, &native) &&
           process == IMAGE_FILE_MACHINE_UNKNOWN && native == IMAGE_FILE_MACHINE_ARM64;
#else
    return 0;
#endif
}
