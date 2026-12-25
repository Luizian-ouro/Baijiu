/* There is no telemetry: nothing is collected and nothing is sent */
#ifndef KMDF_COMPAT_TRACELOGGINGPROVIDER_H
#define KMDF_COMPAT_TRACELOGGINGPROVIDER_H

typedef struct _TRACELOGGING_PROVIDER *TraceLoggingHProvider;

#define TRACELOGGING_DECLARE_PROVIDER(name)      extern TraceLoggingHProvider name
#define TRACELOGGING_DEFINE_PROVIDER(name, ...)  TraceLoggingHProvider name
#define TraceLoggingRegister(provider)           STATUS_SUCCESS
#define TraceLoggingUnregister(provider)         ((void)0)
#define TraceLoggingProviderEnabled(...)         FALSE
#define TraceLoggingWrite(...)                   ((void)0)

#endif
