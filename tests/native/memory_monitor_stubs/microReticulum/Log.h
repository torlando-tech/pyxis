#pragma once
void fake_log(const char* level, const char* format, ...);
#define WARNING(message) fake_log("WARNING", "%s", message)
#define WARNINGF(...) fake_log("WARNING", __VA_ARGS__)
#define ERROR(message) fake_log("ERROR", "%s", message)
#define NOTICE(message) fake_log("NOTICE", "%s", message)
#define NOTICEF(...) fake_log("NOTICE", __VA_ARGS__)
#define VERBOSEF(...) fake_log("VERBOSE", __VA_ARGS__)
