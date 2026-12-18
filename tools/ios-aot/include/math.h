// Freestanding declarations for the iOS compiler. LLVM emits native ARM64 operations.
#define sqrtf __builtin_sqrtf
#define sqrt __builtin_sqrt
#define fabs __builtin_fabs
#define fabsf __builtin_fabsf
#define isnan __builtin_isnan
#define isinf __builtin_isinf
#define isfinite __builtin_isfinite
#define copysign __builtin_copysign
#define copysignf __builtin_copysignf
