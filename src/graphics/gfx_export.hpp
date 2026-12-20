#pragma once

#if defined(_WIN32)
#define ARTLET_GFX_API
#else
#define ARTLET_GFX_API __attribute__((visibility("default")))
#endif
