#pragma once

#include <cstdio>

#ifndef TRACE
#define TRACE(...)        ((void)0)
#endif
#ifndef DEBUG
#define DEBUG(...)        ((void)0)
#endif
#ifndef INFO
#define INFO(...)         ((void)0)
#endif
#ifndef WARN
#define WARN(...)         ((void)0)
#endif
#ifndef WARNING
#define WARNING(...)      ((void)0)
#endif
#ifndef ERROR
#define ERROR(...)        ((void)0)
#endif

namespace RNS {
constexpr int LOG_DEBUG = 4;
inline int loglevel() { return 0; }
}  // namespace RNS
