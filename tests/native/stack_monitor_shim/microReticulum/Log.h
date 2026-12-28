#pragma once

void stack_test_log(const char* kind, const char* format, ...);

#define NOTICE(...) stack_test_log("notice", __VA_ARGS__)
#define NOTICEF(...) stack_test_log("notice", __VA_ARGS__)
#define WARNING(...) stack_test_log("warning", __VA_ARGS__)
#define WARNINGF(...) stack_test_log("warning", __VA_ARGS__)
#define VERBOSEF(...) stack_test_log("verbose", __VA_ARGS__)
#define ERROR(...) stack_test_log("error", __VA_ARGS__)
