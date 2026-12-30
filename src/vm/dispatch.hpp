#pragma once

// Keep normal builds and optimized sanitizer builds on the same VM path.
// Unoptimized sanitizer builds can use tens of KiB per interpreter frame.
#if defined(__clang__)
#define ROCKJS_DISPATCH_INSTRUMENTED (__has_feature(address_sanitizer) || __has_feature(undefined_behavior_sanitizer))
#elif defined(__SANITIZE_ADDRESS__)
#define ROCKJS_DISPATCH_INSTRUMENTED 1
#else
#define ROCKJS_DISPATCH_INSTRUMENTED 0
#endif

#if ROCKJS_DISPATCH_INSTRUMENTED && !defined(__OPTIMIZE__) && (!defined(_MSC_VER) || defined(_DEBUG))
#define ROCKJS_SPLIT_DISPATCH 1
#else
#define ROCKJS_SPLIT_DISPATCH 0
#endif
#undef ROCKJS_DISPATCH_INSTRUMENTED
