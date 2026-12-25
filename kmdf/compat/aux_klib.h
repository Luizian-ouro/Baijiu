/* The library that drivers link for information about modules and bug checks */
#ifndef KMDF_COMPAT_AUX_KLIB_H
#define KMDF_COMPAT_AUX_KLIB_H

#ifdef __cplusplus
extern "C" {
#endif

#define AUX_KLIB_MODULE_PATH_LEN 256

typedef struct _AUX_MODULE_BASIC_INFO {
    PVOID ImageBase;
} AUX_MODULE_BASIC_INFO, *PAUX_MODULE_BASIC_INFO;

typedef struct _AUX_MODULE_EXTENDED_INFO {
    AUX_MODULE_BASIC_INFO BasicInfo;
    ULONG                 ImageSize;
    USHORT                FileNameOffset;
    UCHAR                 FullPathName[AUX_KLIB_MODULE_PATH_LEN];
} AUX_MODULE_EXTENDED_INFO, *PAUX_MODULE_EXTENDED_INFO;

typedef struct _KBUGCHECK_DATA {
    ULONG     BugCheckDataSize;
    ULONG     BugCheckCode;
    ULONG_PTR Parameter1;
    ULONG_PTR Parameter2;
    ULONG_PTR Parameter3;
    ULONG_PTR Parameter4;
} KBUGCHECK_DATA, *PKBUGCHECK_DATA;

/* only used for crash dumps, which do not exist here */
#define AuxKlibInitialize()                               STATUS_NOT_SUPPORTED
#define AuxKlibQueryModuleInformation(size, each, info)   STATUS_NOT_SUPPORTED
#define AuxKlibGetBugCheckData(data)                      STATUS_NOT_SUPPORTED

#ifdef __cplusplus
}
#endif

#endif
