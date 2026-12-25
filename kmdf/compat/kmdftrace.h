/*
 * The trace messages of the framework
 *
 * Microsoft's build preprocesses the sources for them. Here they are printed
 * as debug messages, see trace.cpp.
 */
#ifndef KMDF_COMPAT_KMDFTRACE_H
#define KMDF_COMPAT_KMDFTRACE_H

#include <evntrace.h>

#ifdef __cplusplus
extern "C" {
#endif

/* messages up to this level are printed */
extern ULONG KmdfTraceLevel;

VOID KmdfTraceMessage(const char *Function, const char *Format, ...);

#define DoTraceLevelMessage(globals, level, flags, ...) \
    do { \
        if ((ULONG)(level) <= KmdfTraceLevel) KmdfTraceMessage(__FUNCTION__, __VA_ARGS__); \
    } while (0)

#ifdef __cplusplus
}
#endif

#endif
