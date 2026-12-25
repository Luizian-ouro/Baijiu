/* The notifications for sleep studies do not exist */
#ifndef KMDF_COMPAT_MXWNF_H
#define KMDF_COMPAT_MXWNF_H


#define WNF_PO_DRIPS_DEVICE_CONSTRAINTS_REGISTERED {0}

typedef struct _MxWnfSubscriptionContext *PMxWnfSubscriptionContext;

typedef
NTSTATUS
MxWnfCallbackType(
    _In_ PMxWnfSubscriptionContext SubscriptionContext,
    _In_ PVOID CallbackContext
    );

class MxWnf {

public:

    static
    NTSTATUS
    MxSubscribeWnfStateChange(
        _Out_ PMxWnfSubscriptionContext *SubscriptionContext,
        _In_ PWNF_STATE_NAME StateName,
        _In_ MxWnfCallbackType *Callback,
        _In_ PVOID CallbackContext,
        _In_ PVOID Tag
        )
    {
        *SubscriptionContext = NULL;
        return STATUS_NOT_SUPPORTED;
    }

    static
    NTSTATUS
    MxQueryWnfStateData(
        _In_ PMxWnfSubscriptionContext SubscriptionContext,
        _Out_ PVOID Buffer,
        _Inout_ PULONG BufferSize
        )
    {
        return STATUS_NOT_SUPPORTED;
    }

    static
    VOID
    MxUnsubscribeWnfStateChange(
        _Inout_ PMxWnfSubscriptionContext *SubscriptionContext
        )
    {
        *SubscriptionContext = NULL;
    }
};

#endif
