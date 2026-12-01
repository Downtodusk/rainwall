// The sokol_gfx implementation, compiled once. Backend per platform.
#if defined(_WIN32)
#define SOKOL_D3D11
#elif defined(__APPLE__)
#define SOKOL_METAL
#else
#define SOKOL_GLCORE
#endif
#define SOKOL_IMPL
#include "sokol_gfx.h"
#include "sokol_log.h"
