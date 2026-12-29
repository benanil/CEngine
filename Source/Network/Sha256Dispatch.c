// padding and CPU dispatch over Extern/SHA-Intrinsics (public domain, Jeffrey Walton).
// which of the hardware files is built is decided the same way in CMakeLists.txt
#include "Include/Sha256.h"

#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_stdinc.h>

#if !defined(__EMSCRIPTEN__) && (defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__))
    #define SHA256_X86
    #ifdef _MSC_VER
        #include <intrin.h>
    #else
        #include <cpuid.h>
    #endif
#elif defined(__aarch64__) && !defined(_MSC_VER)
    #define SHA256_ARM
    #ifdef __linux__ // android too
        #include <sys/auxv.h>
        #include <asm/hwcap.h>
    #endif
#endif

// state, whole 64 byte blocks, their size in bytes
void sha256_process(u32 state[8], const u8 data[], u32 length);
#ifdef SHA256_X86
void sha256_process_x86(u32 state[8], const u8 data[], u32 length);
#endif
#ifdef SHA256_ARM
void sha256_process_arm(u32 state[8], const u8 data[], u32 length);
#endif

// CMake adds no hardware file on apple, the compiler knows which CPU each pass is for. arm64 there needs no flags
#if defined(__APPLE__) && defined(SHA256_X86)
    #include <x86intrin.h>
    #pragma clang attribute push(__attribute__((target("sha,sse4.1"))), apply_to = function)
    #include "Extern/SHA-Intrinsics/sha256-x86.c"
    #pragma clang attribute pop
#elif defined(__APPLE__) && defined(SHA256_ARM)
    #include "Extern/SHA-Intrinsics/sha256-arm.c"
#endif

static bool DetectSha(void)
{
#if defined(SHA256_X86)
    u32 leaf7 = 0u; // ebx of cpuid leaf 7, bit 29: SHA
    #ifdef _MSC_VER
    int info[4];
    __cpuid(info, 0);
    if (info[0] >= 7) { __cpuidex(info, 7, 0); leaf7 = (u32)info[1]; }
    #else
    u32 a, b = 0u, c, d;
    if (__get_cpuid_count(7, 0, &a, &b, &c, &d)) leaf7 = b;
    #endif
    return ((leaf7 >> 29) & 1u) && SDL_HasSSE41();
#elif defined(SHA256_ARM) && defined(__linux__)
    return (getauxval(AT_HWCAP) & HWCAP_SHA2) != 0;
#elif defined(SHA256_ARM) && defined(__APPLE__)
    return true; // every 64 bit apple CPU has it
#else
    return false;
#endif
}

bool Sha256_Hardware(void)
{
    static int hardware = -1;
    if (hardware < 0) hardware = DetectSha();
    return hardware != 0;
}

static void Process(u32 state[8], const u8* data, u32 size)
{
#if defined(SHA256_X86)
    if (Sha256_Hardware()) { sha256_process_x86(state, data, size); return; }
#elif defined(SHA256_ARM)
    if (Sha256_Hardware()) { sha256_process_arm(state, data, size); return; }
#endif
    sha256_process(state, data, size);
}

void Sha256(const void* data, u32 size, u8 out[32])
{
    u32 state[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    u32 whole = size & ~63u, rest = size - whole;
    if (whole) Process(state, (const u8*)data, whole);

    // the rest, a 1 bit, zeros and the length in bits: one block or two
    u8 tail[128] = { 0 };
    u32 tailSize = rest + 9u <= 64u ? 64u : 128u;
    if (rest) SDL_memcpy(tail, (const u8*)data + whole, rest);
    tail[rest] = 0x80u;
    for (u32 i = 0; i < 8u; i++) tail[tailSize - 1u - i] = (u8)(((u64)size * 8u) >> (8u * i));
    Process(state, tail, tailSize);

    for (u32 i = 0; i < 32u; i++) out[i] = (u8)(state[i / 4u] >> (24u - 8u * (i % 4u)));
}
