#ifndef __STUB_DEBUG_H
#define __STUB_DEBUG_H
#define ALWAYS 0
#define CRITICAL 0
#define INFO 1
int stub_dprintf(int level, const char *fmt, ...);
#define dprintf(level, ...) stub_dprintf(level, __VA_ARGS__)
#endif
