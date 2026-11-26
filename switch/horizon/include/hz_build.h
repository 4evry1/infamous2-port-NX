#pragma once
#ifdef HZ_RENDERER_PGO
#define HZ_VERSION HZ_PGO_VERSION
#define HZ_PGO_VERSION "hz-0.120-pgo"
#elif defined(HZ_RENDERER_PROFILE_USE)
#define HZ_PROFILE_USE_VERSION "hz-0.135"
#define HZ_VERSION HZ_PROFILE_USE_VERSION
#else
#define HZ_VERSION "hz-0.119"
#endif
