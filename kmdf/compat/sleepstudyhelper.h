/* Sleep studies do not exist, and the functions for them are never called */
#ifndef KMDF_COMPAT_SLEEPSTUDYHELPER_H
#define KMDF_COMPAT_SLEEPSTUDYHELPER_H

#include "mxwnf.h"

typedef PVOID SS_LIBRARY;
typedef PVOID SS_COMPONENT;

#define SLEEPSTUDY_POOL_TAG      'SstW'
#define FRIENDLY_NAME_MAX_LENGTH 256

#define SSH_PDO 0
#define SSH_FDO 0

#define SleepstudyHelper_Initialize(library, tag)       STATUS_NOT_SUPPORTED
#define SleepstudyHelper_Uninitialize(library)          ((void)0)
#define SleepstudyHelper_GenerateGuid(type, id, guid)   RtlZeroMemory(guid, sizeof(GUID))
#define SleepstudyHelper_GetPdoFriendlyName(pdo, name)  STATUS_NOT_SUPPORTED
#define SleepstudyHelper_RegisterComponentEx(library, parent, guid, name, component) STATUS_NOT_SUPPORTED
#define SleepstudyHelper_UnregisterComponent(component) ((void)0)
#define SleepstudyHelper_AcquireComponentLock(component, irql) (*(irql) = PASSIVE_LEVEL)
#define SleepstudyHelper_ReleaseComponentLock(component, irql) ((void)(irql))
#define SleepstudyHelper_ComponentActive(component)       ((void)0)
#define SleepstudyHelper_ComponentActiveLocked(component) ((void)0)
#define SleepstudyHelper_ComponentInactive(component)     ((void)0)
#define SleepstudyHelper_ResetComponentsStartTime(library) ((void)0)

#endif
