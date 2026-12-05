#pragma once

// MSVC does not understand GCC/Clang __attribute__ syntax.
#if defined(_MSC_VER) && !defined(__clang__)
#define PS2_GS_FORCE_INLINE __forceinline
#define PS2_GS_FLATTEN // no function-level equivalent in MSVC
#else
#define PS2_GS_FORCE_INLINE __attribute__((always_inline)) inline
#define PS2_GS_FLATTEN __attribute__((flatten))
#endif
