/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    device_common.h

Abstract:

    This file contains common types for device objects that are used in 
    all three components (Wudfx, Wudfhost, WudfRd).
    
Author:



Revision History:



--*/

#pragma once

typedef struct _STACK_DEVICE_CAPABILITIES {
    //
    // The capabilities as garnered from IRP_MN_QUERY_CAPABILITIES.
    //
    DEVICE_CAPABILITIES DeviceCaps;

    //
    // The lowest-power D-state that a device can be in and still generate
    // a wake signal, indexed by system state.  (PowerSystemUnspecified is
    // an unused slot in this array.)
    //
    DEVICE_WAKE_DEPTH DeepestWakeableDstate[PowerSystemHibernate+1];
} STACK_DEVICE_CAPABILITIES, *PSTACK_DEVICE_CAPABILITIES;

//
// The names of the two enumerations have a fixed relation, see fxpkgpnp.cpp
//
__inline
DEVICE_POWER_STATE
MapWakeDepthToDstate(
    __in DEVICE_WAKE_DEPTH WakeDepth
    )
{
    switch (WakeDepth) {
    case DeviceWakeDepthD0:
        return PowerDeviceD0;
    case DeviceWakeDepthD1:
        return PowerDeviceD1;
    case DeviceWakeDepthD2:
        return PowerDeviceD2;
    case DeviceWakeDepthD3hot:
    case DeviceWakeDepthD3cold:
        return PowerDeviceD3;
    default:
        return PowerDeviceUnspecified;
    }
}
