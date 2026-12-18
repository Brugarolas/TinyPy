#pragma once

#if defined(__aarch64__) || defined(_M_ARM64)
#define TINYPY_XXH_ARM64 1
#else
#define TINYPY_XXH_ARM64 0
#endif

/* MSVC builds NEON/scalar; GCC 8+ and recent Clang also provide SVE. */
#ifndef __has_include
#define __has_include(x) 0
#endif
#if TINYPY_XXH_ARM64 && (defined(__clang__) || (defined(__GNUC__) && __GNUC__ >= 8)) \
    && __has_include(<arm_sve.h>)
#define TINYPY_XXH_ARM64_SVE 1
#else
#define TINYPY_XXH_ARM64_SVE 0
#endif
