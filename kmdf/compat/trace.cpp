/*
 * The trace messages of the framework
 */

extern "C" {

#include "kmdftrace.h"

ULONG KmdfTraceLevel = TRACE_LEVEL_ERROR;

/*
 * The formats are for Microsoft's trace preprocessor: "%!NAME!" is a value of
 * the type NAME, which is a status or an enumeration.
 */
VOID KmdfTraceMessage(const char *Function, const char *Format, ...)
{
    char format[512], message[512];
    const char *p = Format;
    ULONG len = 0;
    va_list args;

    while (*p && len < sizeof(format) - 8)
    {
        const char *end;

        if (p[0] == '%' && p[1] == '%')
        {
            format[len++] = *p++;
            format[len++] = *p++;
        }
        else if (p[0] == '%' && p[1] == '!' && (end = strchr(p + 2, '!')))
        {
            const char *spec = strncmp(p + 2, "STATUS!", 7) ? "%d" : "%08x";

            while (*spec) format[len++] = *spec++;
            p = end + 1;
        }
        else format[len++] = *p++;
    }
    format[len] = 0;

    va_start(args, Format);
    len = _vsnprintf(message, sizeof(message) - 1, format, args);
    va_end(args);
    if (len >= sizeof(message)) len = sizeof(message) - 1;
    message[len] = 0;

    DbgPrint("Wdf01000: %s: %s\n", Function, message);
}

}
