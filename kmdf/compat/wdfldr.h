/*
 * The interface of WDFLDR.SYS, the loader of the driver framework
 *
 * The structures that drivers and the framework hand to the loader are in the
 * framework's own fxldr.h, which includes this file.
 */
#ifndef KMDF_COMPAT_WDFLDR_H
#define KMDF_COMPAT_WDFLDR_H

#ifdef __cplusplus
extern "C" {
#endif

typedef ULONG WDF_MAJOR_VERSION;
typedef ULONG WDF_MINOR_VERSION;
typedef ULONG WDF_BUILD_NUMBER;

typedef PVOID WDF_COMPONENT_GLOBALS, *PWDF_COMPONENT_GLOBALS;

typedef struct _WDF_INTERFACE_HEADER {
    const GUID *InterfaceType;
    ULONG       InterfaceSize;
} WDF_INTERFACE_HEADER, *PWDF_INTERFACE_HEADER;

typedef NTSTATUS (*PWDF_LDR_DIAGNOSTICS_VALUE_BY_NAME_AS_ULONG)(PUNICODE_STRING ValueName, PULONG Value);

NTSTATUS NTAPI WdfLdrDiagnosticsValueByNameAsULONG(PUNICODE_STRING ValueName, PULONG Value);

/* class extensions */

typedef struct _WDF_CLASS_VERSION {
    WDF_MAJOR_VERSION Major;
    WDF_MINOR_VERSION Minor;
    WDF_BUILD_NUMBER  Build;
} WDF_CLASS_VERSION, *PWDF_CLASS_VERSION;

typedef struct _WDF_CLASS_BIND_INFO    WDF_CLASS_BIND_INFO, *PWDF_CLASS_BIND_INFO;
typedef struct _WDF_CLASS_LIBRARY_INFO WDF_CLASS_LIBRARY_INFO, *PWDF_CLASS_LIBRARY_INFO;

typedef PVOID (NTAPI *PFN_WDF_CLASS_EXPORT)(VOID);

typedef NTSTATUS (NTAPI *PFN_WDF_VERSION_BIND_CLASS)(struct _WDF_BIND_INFO *BindInfo,
                                                     PWDF_COMPONENT_GLOBALS Globals,
                                                     PWDF_CLASS_BIND_INFO ClassBindInfo);
typedef VOID (NTAPI *PFN_WDF_VERSION_UNBIND_CLASS)(struct _WDF_BIND_INFO *BindInfo,
                                                   PWDF_COMPONENT_GLOBALS Globals,
                                                   PWDF_CLASS_BIND_INFO ClassBindInfo);

typedef NTSTATUS (NTAPI *PFN_WDF_CLIENT_BIND_CLASS)(PFN_WDF_VERSION_BIND_CLASS BindFunction,
                                                    struct _WDF_BIND_INFO *BindInfo,
                                                    PWDF_COMPONENT_GLOBALS Globals,
                                                    PWDF_CLASS_BIND_INFO ClassBindInfo);
typedef VOID (NTAPI *PFN_WDF_CLIENT_UNBIND_CLASS)(PFN_WDF_VERSION_UNBIND_CLASS UnbindFunction,
                                                  struct _WDF_BIND_INFO *BindInfo,
                                                  PWDF_COMPONENT_GLOBALS Globals,
                                                  PWDF_CLASS_BIND_INFO ClassBindInfo);

typedef NTSTATUS (NTAPI *PFN_WDF_CLASS_LIBRARY_INITIALIZE)(VOID);
typedef VOID     (NTAPI *PFN_WDF_CLASS_LIBRARY_DEINITIALIZE)(VOID);
typedef NTSTATUS (NTAPI *PFN_WDF_CLASS_LIBRARY_BIND_CLIENT)(PWDF_CLASS_BIND_INFO ClassBindInfo,
                                                            PWDF_COMPONENT_GLOBALS Globals);
typedef VOID     (NTAPI *PFN_WDF_CLASS_LIBRARY_UNBIND_CLIENT)(PWDF_CLASS_BIND_INFO ClassBindInfo,
                                                              PWDF_COMPONENT_GLOBALS Globals);

struct _WDF_CLASS_BIND_INFO {
    ULONG                       Size;
    PWSTR                       ClassName;
    WDF_CLASS_VERSION           Version;
    PFN_WDF_CLASS_EXPORT       *FunctionTable;
    ULONG                       FunctionTableCount;
    PVOID                       ClassBindInfo;
    PFN_WDF_CLIENT_BIND_CLASS   ClientBindClass;
    PFN_WDF_CLIENT_UNBIND_CLASS ClientUnbindClass;
    PVOID                       ClassModule;
};

/* the second version, since 1.25; what it adds is not known */
typedef struct _WDF_CLASS_BIND_INFO2 {
    WDF_CLASS_BIND_INFO V1;
    PVOID               Reserved[5];
} WDF_CLASS_BIND_INFO2, *PWDF_CLASS_BIND_INFO2;

struct _WDF_CLASS_LIBRARY_INFO {
    ULONG                               Size;
    WDF_CLASS_VERSION                   Version;
    PFN_WDF_CLASS_LIBRARY_INITIALIZE    ClassLibraryInitialize;
    PFN_WDF_CLASS_LIBRARY_DEINITIALIZE  ClassLibraryDeinitialize;
    PFN_WDF_CLASS_LIBRARY_BIND_CLIENT   ClassLibraryBindClient;
    PFN_WDF_CLASS_LIBRARY_UNBIND_CLIENT ClassLibraryUnbindClient;
};

typedef struct _WDF_CLASS_EXTENSION_DESCRIPTOR {
    const struct _WDF_CLASS_EXTENSION_DESCRIPTOR *Next;
    ULONG                                         Size;
    PVOID                                         Bind;
    PVOID                                         Unbind;
} WDF_CLASS_EXTENSION_DESCRIPTOR, *PWDF_CLASS_EXTENSION_DESCRIPTOR;

#ifdef __cplusplus
}
#endif

#endif
