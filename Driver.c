#include <ntddk.h>
#include <wdmsec.h>
#include <wdf.h>
#include <bthdef.h>
#include <bthxddi.h>

#define FILE_DEVICE_VBTH 0x8000
#define IOCTL_VBTH_BRIDGE_READ  CTL_CODE(FILE_DEVICE_VBTH, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_VBTH_BRIDGE_WRITE CTL_CODE(FILE_DEVICE_VBTH, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)

// Size of the HCI header ([DataLen:4][Type:1]) in front of Data
#define HCI_HDR_SIZE ((size_t)FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data))

//
// Per-PnP-device context. Only the PnP device's own callbacks touch this.
//
typedef struct _DEVICE_CONTEXT {
    WDFQUEUE     BthReadQueue;   // parked IOCTL_BTHX_READ_HCI requests from BthPort
    BTHX_VERSION Version;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetDeviceContext)

//
// Driver-wide state shared between the PnP device and the control device.
// The control device lives for the whole driver lifetime, the PnP device can
// come and go, so neither side may keep raw pointers into the other.
// Everything here is protected by Lock and cleared by the owners' cleanup callbacks.
//
static struct {
    WDFSPINLOCK Lock;
    WDFDEVICE   MainDevice;       // NULL when no PnP device is present
    WDFQUEUE    BthReadQueue;     // owned by MainDevice
    WDFQUEUE    BridgeReadQueue;  // owned by the control device
} g_Vbth;

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD VirtualBthEvtDeviceAdd;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL VirtualBthEvtIoDeviceControl;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL BridgeEvtIoDeviceControl;
EVT_WDF_OBJECT_CONTEXT_CLEANUP MainDeviceCleanup;
EVT_WDF_OBJECT_CONTEXT_CLEANUP BthQueueCleanup;
EVT_WDF_OBJECT_CONTEXT_CLEANUP BridgeQueueCleanup;

VOID MainDeviceCleanup(WDFOBJECT Object)
{
    WdfSpinLockAcquire(g_Vbth.Lock);
    if (g_Vbth.MainDevice == (WDFDEVICE)Object) {
        g_Vbth.MainDevice = NULL;
    }
    WdfSpinLockRelease(g_Vbth.Lock);
}

VOID BthQueueCleanup(WDFOBJECT Object)
{
    WdfSpinLockAcquire(g_Vbth.Lock);
    if (g_Vbth.BthReadQueue == (WDFQUEUE)Object) {
        g_Vbth.BthReadQueue = NULL;
    }
    WdfSpinLockRelease(g_Vbth.Lock);
}

VOID BridgeQueueCleanup(WDFOBJECT Object)
{
    WdfSpinLockAcquire(g_Vbth.Lock);
    if (g_Vbth.BridgeReadQueue == (WDFQUEUE)Object) {
        g_Vbth.BridgeReadQueue = NULL;
    }
    WdfSpinLockRelease(g_Vbth.Lock);
}

//
// Completes one parked READ request (BthPort's or the bridge's) with a packet.
// Returns STATUS_DEVICE_NOT_READY when nobody is waiting for data right now.
//
static NTSTATUS DeliverPacket(BOOLEAN ToBth, UCHAR PacketType, PUCHAR Payload, ULONG PayloadLen)
{
    WDFREQUEST readReq = NULL;
    NTSTATUS status;
    PBTHX_HCI_READ_WRITE_CONTEXT outCtx = NULL;
    size_t needed = HCI_HDR_SIZE + (size_t)PayloadLen;

    WdfSpinLockAcquire(g_Vbth.Lock);
    {
        WDFQUEUE q = ToBth ? g_Vbth.BthReadQueue : g_Vbth.BridgeReadQueue;
        if (q == NULL) {
            status = STATUS_DEVICE_NOT_CONNECTED;
        } else {
            status = WdfIoQueueRetrieveNextRequest(q, &readReq);
        }
    }
    WdfSpinLockRelease(g_Vbth.Lock);

    if (!NT_SUCCESS(status)) {
        return (status == STATUS_NO_MORE_ENTRIES) ? STATUS_DEVICE_NOT_READY : status;
    }

    status = WdfRequestRetrieveOutputBuffer(readReq, needed, (PVOID*)&outCtx, NULL);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(readReq, status);
        return status;
    }

    outCtx->DataLen = PayloadLen;
    outCtx->Type = PacketType;
    RtlCopyMemory(outCtx->Data, Payload, PayloadLen);
    WdfRequestCompleteWithInformation(readReq, STATUS_SUCCESS, needed);
    return STATUS_SUCCESS;
}

//
// IOCTLs coming from BthPort on the PnP device
//
VOID VirtualBthEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
) {
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PDEVICE_CONTEXT devCtx = GetDeviceContext(device);
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t bytesReturned = 0;

    switch (IoControlCode) {
        case IOCTL_BTHX_GET_VERSION: {
            PBTHX_VERSION verOut = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(BTHX_VERSION), (PVOID*)&verOut, NULL);
            if (NT_SUCCESS(status)) {
                verOut->Version = BTHX_DDI_VERSION_1;
                bytesReturned = sizeof(BTHX_VERSION);
            }
            break;
        }

        case IOCTL_BTHX_SET_VERSION: {
            PBTHX_VERSION verIn = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(BTHX_VERSION), (PVOID*)&verIn, NULL);
            if (NT_SUCCESS(status)) {
                devCtx->Version = *verIn;
                status = STATUS_SUCCESS;
            }
            break;
        }

        case IOCTL_BTHX_QUERY_CAPABILITIES: {
            PBTHX_CAPABILITIES caps = NULL;
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(BTHX_CAPABILITIES), (PVOID*)&caps, NULL);
            if (NT_SUCCESS(status)) {
                RtlZeroMemory(caps, sizeof(BTHX_CAPABILITIES));
                caps->MaxAclTransferInSize = 1024;
                // BthPort refuses to start unless the transport advertises
                // HCI-bypass SCO support and at least one SCO channel.
                caps->ScoSupport           = ScoSupportHCIBypass;
                caps->MaxScoChannels       = 1;
                caps->IsDeviceIdleCapable  = FALSE;
                bytesReturned = sizeof(BTHX_CAPABILITIES);
            }
            break;
        }

        case IOCTL_BTHX_WRITE_HCI: {
            // BthPort -> phone: hand the packet to the bridge's pending READ
            PBTHX_HCI_READ_WRITE_CONTEXT inCtx = NULL;
            size_t inSize = 0;
            status = WdfRequestRetrieveInputBuffer(Request, HCI_HDR_SIZE, (PVOID*)&inCtx, &inSize);
            if (NT_SUCCESS(status)) {
                if (inCtx->DataLen > inSize - HCI_HDR_SIZE) {
                    status = STATUS_BUFFER_TOO_SMALL;
                } else {
                    status = DeliverPacket(FALSE, inCtx->Type, inCtx->Data, inCtx->DataLen);
                    if (NT_SUCCESS(status)) {
                        bytesReturned = HCI_HDR_SIZE + inCtx->DataLen;
                    }
                }
            }
            break;
        }

        case IOCTL_BTHX_READ_HCI: {
            // BthPort wants the next packet from the phone: park the request
            status = WdfRequestForwardToIoQueue(Request, devCtx->BthReadQueue);
            if (NT_SUCCESS(status)) {
                return;
            }
            break;
        }

        default:
            status = STATUS_INVALID_DEVICE_REQUEST;
            break;
    }

    WdfRequestCompleteWithInformation(Request, status, bytesReturned);
}

//
// IOCTLs coming from the user-mode bridge on the control device
//
VOID BridgeEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
) {
    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(InputBufferLength);

    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;

    if (IoControlCode == IOCTL_VBTH_BRIDGE_READ) {
        // Park the request until BthPort sends something for the phone
        if (OutputBufferLength < HCI_HDR_SIZE) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            WDFQUEUE q;
            WdfSpinLockAcquire(g_Vbth.Lock);
            q = g_Vbth.BridgeReadQueue;
            WdfSpinLockRelease(g_Vbth.Lock);

            if (q == NULL) {
                status = STATUS_DEVICE_NOT_CONNECTED;
            } else {
                status = WdfRequestForwardToIoQueue(Request, q);
                if (NT_SUCCESS(status)) {
                    return;
                }
            }
        }
    } else if (IoControlCode == IOCTL_VBTH_BRIDGE_WRITE) {
        // Phone -> BthPort: complete one of BthPort's pending READs
        PBTHX_HCI_READ_WRITE_CONTEXT inCtx = NULL;
        size_t inSize = 0;
        status = WdfRequestRetrieveInputBuffer(Request, HCI_HDR_SIZE, (PVOID*)&inCtx, &inSize);
        if (NT_SUCCESS(status)) {
            if (inCtx->DataLen > inSize - HCI_HDR_SIZE) {
                status = STATUS_BUFFER_TOO_SMALL;
            } else {
                status = DeliverPacket(TRUE, inCtx->Type, inCtx->Data, inCtx->DataLen);
            }
        }
    }

    WdfRequestComplete(Request, status);
}

//
// Control device: created once in DriverEntry, lives as long as the driver.
//
static NTSTATUS CreateControlDevice(WDFDRIVER Driver)
{
    NTSTATUS status;
    PWDFDEVICE_INIT ctrlInit;
    WDFDEVICE ctrlDevice = NULL;
    WDF_IO_QUEUE_CONFIG queueCfg;
    WDF_OBJECT_ATTRIBUTES qattrs;
    WDFQUEUE bridgeQueue;
    UNICODE_STRING ntDevName = RTL_CONSTANT_STRING(L"\\Device\\VirtualBthBridge");
    UNICODE_STRING dosSymLink = RTL_CONSTANT_STRING(L"\\DosDevices\\VirtualBthBridge");

    ctrlInit = WdfControlDeviceInitAllocate(Driver, &SDDL_DEVOBJ_SYS_ALL_ADM_ALL);
    if (ctrlInit == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    status = WdfDeviceInitAssignName(ctrlInit, &ntDevName);
    if (!NT_SUCCESS(status)) goto fail;

    status = WdfDeviceCreate(&ctrlInit, WDF_NO_OBJECT_ATTRIBUTES, &ctrlDevice);
    if (!NT_SUCCESS(status)) goto fail;

    status = WdfDeviceCreateSymbolicLink(ctrlDevice, &dosSymLink);
    if (!NT_SUCCESS(status)) goto fail;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueCfg, WdfIoQueueDispatchParallel);
    // Control devices have no PnP/power lifecycle, so their queues must not
    // wait for a D0 transition before accepting forwarded requests.
    queueCfg.PowerManaged = WdfFalse;
    queueCfg.EvtIoDeviceControl = BridgeEvtIoDeviceControl;
    status = WdfIoQueueCreate(ctrlDevice, &queueCfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(status)) goto fail;

    WDF_IO_QUEUE_CONFIG_INIT(&queueCfg, WdfIoQueueDispatchManual);
    queueCfg.PowerManaged = WdfFalse;
    WDF_OBJECT_ATTRIBUTES_INIT(&qattrs);
    qattrs.EvtCleanupCallback = BridgeQueueCleanup;
    status = WdfIoQueueCreate(ctrlDevice, &queueCfg, &qattrs, &bridgeQueue);
    if (!NT_SUCCESS(status)) goto fail;

    WdfSpinLockAcquire(g_Vbth.Lock);
    g_Vbth.BridgeReadQueue = bridgeQueue;
    WdfSpinLockRelease(g_Vbth.Lock);

    WdfControlFinishInitializing(ctrlDevice);
    return STATUS_SUCCESS;

fail:
    if (ctrlInit != NULL) {
        WdfDeviceInitFree(ctrlInit);
    }
    if (ctrlDevice != NULL) {
        WdfObjectDelete(ctrlDevice);
    }
    return status;
}

//
// PnP device (the virtual Bluetooth controller BthPort talks to)
//
NTSTATUS VirtualBthEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    NTSTATUS status;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES qattrs;
    WDF_IO_QUEUE_CONFIG queueCfg;
    WDFDEVICE device;
    PDEVICE_CONTEXT devCtx;
    BOOLEAN alreadyPresent;

    UNREFERENCED_PARAMETER(Driver);

    // Only one virtual controller: a second instance would fight over the bridge queues
    WdfSpinLockAcquire(g_Vbth.Lock);
    alreadyPresent = (g_Vbth.MainDevice != NULL);
    WdfSpinLockRelease(g_Vbth.Lock);
    if (alreadyPresent) {
        return STATUS_DEVICE_ALREADY_ATTACHED;
    }

    WdfDeviceInitSetDeviceType(DeviceInit, FILE_DEVICE_BLUETOOTH);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, DEVICE_CONTEXT);
    attrs.EvtCleanupCallback = MainDeviceCleanup;

    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) return status;

    devCtx = GetDeviceContext(device);

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueCfg, WdfIoQueueDispatchParallel);
    queueCfg.EvtIoDeviceControl = VirtualBthEvtIoDeviceControl;
    status = WdfIoQueueCreate(device, &queueCfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(status)) return status;

    WDF_IO_QUEUE_CONFIG_INIT(&queueCfg, WdfIoQueueDispatchManual);
    WDF_OBJECT_ATTRIBUTES_INIT(&qattrs);
    qattrs.EvtCleanupCallback = BthQueueCleanup;
    status = WdfIoQueueCreate(device, &queueCfg, &qattrs, &devCtx->BthReadQueue);
    if (!NT_SUCCESS(status)) return status;

    WdfSpinLockAcquire(g_Vbth.Lock);
    g_Vbth.MainDevice = device;
    g_Vbth.BthReadQueue = devCtx->BthReadQueue;
    WdfSpinLockRelease(g_Vbth.Lock);

    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    WDFDRIVER driver;
    NTSTATUS status;

    WDF_DRIVER_CONFIG_INIT(&config, VirtualBthEvtDeviceAdd);
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, &driver);
    if (!NT_SUCCESS(status)) return status;

    status = WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &g_Vbth.Lock);
    if (!NT_SUCCESS(status)) return status;

    return CreateControlDevice(driver);
}
